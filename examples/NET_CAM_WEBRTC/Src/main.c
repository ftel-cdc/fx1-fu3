/**
 * @file    main.c
 * @brief   NET_CAM_WEBRTC: live camera to MediaMTX over WebRTC (WHIP), FX1 FPGA camera image Profile 1, FreeRTOS.
 * @details IMX274 -> FOX D-PHY/CSI-2 -> FOX ISP CH0 (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART, I420 cropped to
 *          1920x1072 by the ISP, examples/NET_CAM_STREAM/Src/cam_isp.c) -> frame buffers in DDR4 -> SISLAB H.264
 *          (neon_video, completion interrupt, I P I P) -> h264enc_split (WA1 repair, in place) -> cam_whip (Annex-B
 *          access unit in SYSRAM) -> neon_webrtc (libpeer RTP RFC 6184 built in the AES DMA window, SRTP
 *          AEAD_AES_128_GCM on the AES-GCM engine, payload moved in place by its DMA from PDI profile1_crypto_1712,
 *          DTLS 1.2 + ICE) -> raw UDP / lwIP -> FTEL MAC -> MediaMTX (WHIP, CONFIG_CAM_WEBRTC_WHIP_URL), where a
 *          browser watches http://<mediamtx>:8889/<path>.
 *          Start-up: camera owner (sensor, receiver, ISP takeover, IQ, 3A), static IPv4, encoder (reference area
 *          cleared at the background priority, about 1.6 s), WHIP offer/answer, ICE + DTLS-SRTP; then frames.
 *          Tasks (priority): cam_enc (5: newest ISP frame -> encoder, sleeps on the encoder interrupt PLIC
 *          FX1_FPGA_IRQ_H264, split, job -> cam_whip), cam_isp (4: ISP owner poll on the ISP interrupt), tcpip (3:
 *          lwIP + Ethernet interrupt), webrtc (3: libpeer loop, ICE consent, SRTCP in), cam_whip (2: access unit
 *          -> RTP/SRTP/UDP), cam_3a (2: AEC/AWB worker), main (2: start-up, console, one status line per second,
 *          stop on a UART key or after CONFIG_CAM_WEBRTC_SECONDS). Time base: the FU3 timer tick (1 kHz). The
 *          application returns to the resident firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): reference frames 0x80000000, NAL areas 0x81000000 (two of 8 MiB),
 *          frame buffers 0x90000000 (4 MiB each), MAC rings 0xA0000000, AES DMA window 0xA1000000 (RTP packet, GCM
 *          staging), image 0xB0000000 (target FX1_FPGA_CAM_DDR).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "cam_log.h"
#include "cam_whip.h"
#include "fx1_fw.h"
#include "h264enc_split.h"
#include "neon_freertos_fx1.h"
#include "neon_net.h"
#include "neon_tls_hw.h"
#include "video/neon_video.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "lwip/ip4_addr.h"
#include "lwip/tcpip.h"
#include <stddef.h>
#include <string.h>

#if !defined(FX1_FPGA_PROFILE_CAMERA)
#error "NET_CAM_WEBRTC runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM_DDR or FX1_FPGA_CAM_SYSRAM)"
#endif
#if !defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
#error "NET_CAM_WEBRTC encodes the ISP's 1920x1072 crop (CONFIG_CAM_STREAM_ISP_CROP_1072)"
#endif
#if !defined(CONFIG_NEON_MDF_TLS_HW_AES_GCM)
#error "NET_CAM_WEBRTC protects SRTP on the AES-GCM engine (CONFIG_NEON_MDF_TLS_HW_AES_GCM)"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_NAME "NET_CAM_WEBRTC"
/* cam_enc above cam_isp: a 3A run holds the ISP owner lock for about 100 ms and inherits cam_isp's priority when
 * cam_isp waits for it; the encoder's completion must still start the next frame at once. */
#define STREAM_PRIO_ENC 5U
#define STREAM_PRIO_ISP 4U
#define STREAM_PRIO_WORK 2U           /* cam_whip, cam_3a, main: round robin below tcpip and webrtc */
#define STREAM_MAIN_STACK_WORDS 4096U /* cam_open(): IQ profile and 3A package set-up */
#define STREAM_ENC_STACK_WORDS 2048U
#define STREAM_NAL_AREAS 2U
#define STREAM_NAL_AREA_BYTES (FX1_FPGA_H264_NAL_SIZE / STREAM_NAL_AREAS)
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_CONSOLE_MS 20U
#define STREAM_FRAME_WAIT_MS 200U
#define STREAM_ENC_GO_POLL_MS 10U
/** No new camera frame for this long while streaming: the sensor/CSI stream stalled (MediaMTX drops a WHIP session
 *  without media after webrtcTrackGatherTimeout, 2 s by default). */
#define STREAM_CAMERA_STALL_MS 5000U
#define STREAM_FAIL_BASE 0x20U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_TX_COALESCE_FRAMES 32U
#define STREAM_TX_COALESCE_US 1000U
#define STREAM_PS_MAX 64U
#define STREAM_STEP_TIMEOUT_MS 10000U
#define STREAM_IRQ_PRIORITY 2U
/** Encoder STAT register: reading it acknowledges the completion interrupt (SISLAB HW spec 4.4). */
#define STREAM_H264_STAT_OFF 0x04U
/** Run-time statistics clock: fx1_mtime() >> 7 (FreeRTOSConfig.h). */
#define STREAM_RUNTIME_SHIFT 7U
#define STREAM_TASKS 8U

_Static_assert(CAM_OUT_HEIGHT % 16U == 0U, "the encoder reads whole macroblock rows");
_Static_assert(STREAM_NAL_AREAS <= CAM_WHIP_QUEUE_MAX, "one queued job per NAL area");

/* Exit codes (FX1 APP EXIT (code << 16) | 3333). */
enum {
    STREAM_FAIL_RTOS = STREAM_FAIL_BASE,
    STREAM_FAIL_CAMERA,  /* 0x21 camera start-up (sensor, receiver, ISP takeover, IQ, 3A) */
    STREAM_FAIL_NETWORK, /* 0x22 Ethernet / static IPv4 */
    STREAM_FAIL_WHIP,    /* 0x23 WHIP offer/answer (HTTP status in the log) */
    STREAM_FAIL_CONNECT, /* 0x24 ICE + DTLS-SRTP not connected in time */
    STREAM_FAIL_ENCODER, /* 0x25 H.264 encoder start or cam_enc task */
    STREAM_FAIL_ISP,     /* 0x26 ISP fault while streaming */
    STREAM_FAIL_ENCODE,  /* 0x27 encoder errors */
    STREAM_FAIL_NAL,     /* 0x28 NAL area never came back from cam_whip */
    STREAM_FAIL_PEER,    /* 0x29 peer connection lost */
    STREAM_FAIL_VERDICT, /* 0x2A no frame sent, AES-GCM engine not used or engine errors */
    STREAM_FAIL_STALL    /* 0x2B no camera frame for STREAM_CAMERA_STALL_MS (sensor/CSI stream stalled) */
};

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t captured;
    uint32_t encoded;
    uint32_t encode_errors;
    uint32_t submit_errors;
    uint32_t no_frame;
    uint32_t idr;
    uint32_t ps_resent;
    uint64_t encode_ticks;
    uint64_t encode_cycles;      /**< encoder PERF_CYCLES (active), frames with valid counters */
    uint64_t encode_wait_cycles; /**< encoder PERF_MEM_WAIT (AXI wait) */
    uint32_t perf_frames;
    uint64_t split_ticks;    /**< NAL split and unit list */
    uint64_t nal_wait_ticks; /**< waiting for a NAL area (cam_whip has not copied it yet) */
    uint64_t frame_wait_ticks;
    uint32_t h264_bytes;
} stream_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_video_enc_handle_t encoder;
static h264enc_split_t splitter;
static stream_counters_t counters;
static SemaphoreHandle_t nal_free; /* counting: NAL areas neither with the encoder nor with cam_whip */
static volatile uint32_t nal_busy; /* bit per NAL area (critical sections) */
static TaskHandle_t enc_task;
static volatile bool enc_run;
static volatile bool enc_go;
static volatile bool enc_ready;
static volatile bool enc_alive;
static volatile int enc_result;
static volatile uint32_t h264_irqs;
static volatile uint32_t h264_stat; /* STAT read by the interrupt handler (diagnostics) */
static bool use_irq;

static uint8_t sps[STREAM_PS_MAX];
static uint8_t pps[STREAM_PS_MAX];
static uint32_t sps_bytes;
static uint32_t pps_bytes;

/** Tasks of the CPU report, in STAT field order. */
static const char *const task_names[STREAM_TASKS] = {"cam_isp", "cam_enc",  "cam_3a", "tcpip",
                                                     "webrtc",  "cam_whip", "main",   "IDLE"};
static const char *const cpu_fields[STREAM_TASKS] = {"cpu_isp",    "cpu_enc",  "cpu_3a",   "cpu_tcpip",
                                                     "cpu_webrtc", "cpu_whip", "cpu_main", "cpu_idle"};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void stream_main_task(void *argument);
static int stream_run(void);
static int stream_connect(void);
static int stream_verdict(int result);
static void stream_log(const char *text);
static void stream_log_value(const char *text, uint32_t value);
static int stream_parse_ip(const char *text, uint8_t out[4]);
static uint32_t stream_clock_90k(void);
static neon_status_t stream_net_up(void);
static void stream_done(uint32_t tag);
static BaseType_t stream_h264_irq(void *user);
static int stream_irq_arm(void *context);
static int stream_irq_wait(void *context, uint32_t timeout_us);
static void stream_encoder_yield(void *context, uint32_t delay_us);
static neon_status_t stream_open_encoder(void);
static neon_status_t stream_start_sequence(void);
static int stream_take_area(uint32_t *area);
static void stream_give_area(uint32_t area);
static int stream_encode(uint32_t slot, uint32_t base, uint32_t timestamp, uint32_t area);
static void stream_keep_ps(const h264enc_split_unit_t *unit, uint8_t *store, uint32_t *bytes);
static void stream_enc_task(void *argument);
static void stream_report(uint32_t seconds);
static void stream_stacks(void);
#if defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
static void stream_synthetic_fill(uint32_t base);
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief FreeRTOS: start the scheduler with the example's main task.
 * @return Only when the scheduler could not start (the monitor prints FX1 APP EXIT).
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(stream_main_task, "main", STREAM_MAIN_STACK_WORDS, NULL, STREAM_PRIO_WORK, NULL) != pdPASS) {
        return (int)STREAM_FAIL_RTOS;
    }
    vTaskStartScheduler();
    return (int)STREAM_FAIL_RTOS;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/** @brief The whole run, then the verdict back to the monitor (0: clean stop). */
static void stream_main_task(void *argument) {
    (void)argument;
    cam_log_open();
    const int result = stream_run();
    cam_log_close();
    fx1_exit(result);
}

static int stream_run(void) {
    stream_log("start, " FX1_PLATFORM_NAME ", FreeRTOS");
    stream_log("camera -> FOX ISP (IQ profile + AEC/AWB) CH0 I420 1920x1072 -> H.264 -> WebRTC (WHIP, SRTP "
               "AES-128-GCM engine) -> " CONFIG_CAM_WEBRTC_WHIP_URL "; 'q' on the UART stops");
    stream_log_value("H.264 QP", CONFIG_CAM_WEBRTC_QP);
    cam_log_flush();
    nal_free = xSemaphoreCreateCounting(STREAM_NAL_AREAS, STREAM_NAL_AREAS);
    if (nal_free == NULL) {
        return (int)STREAM_FAIL_RTOS;
    }
    cam_stats_t cam;
#if defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
    const uint64_t fill_start = fx1_mtime();
    stream_synthetic_fill(FX1_FPGA_FRAME_BUF_BASE);
    stream_log_value("BENCHMARK: no camera, synthetic frame (I only), texture shift",
                     CONFIG_CAM_WEBRTC_SYNTHETIC_SHIFT);
    stream_log_value("synthetic frame written in ms", (uint32_t)((fx1_mtime() - fill_start) / (FX1_MTIME_HZ / 1000U)));
#else
    const cam_config_t cam_config = {STREAM_PRIO_ISP, STREAM_PRIO_WORK};
    const cam_status_t opened = cam_open(&cam_config);
    cam_get_stats(&cam);
    stream_log_value("ISP version", cam.version);
    if (opened != CAM_OK) {
        stream_log(cam_status_name(opened));
        stream_log_value("ISP fault", cam.fault);
        cam_log_flush();
        cam_dump();
        cam_close();
        return (int)STREAM_FAIL_CAMERA;
    }
    stream_log("ISP owned: IQ profile loaded, AEC/AWB running");
#endif
    cam_log_flush();
    if (neon_net_init(&net, NEON_NET0) != NEON_OK || stream_net_up() != NEON_OK) {
        stream_log("network did not come up");
        cam_close();
        return (int)STREAM_FAIL_NETWORK;
    }
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    stream_log_value("network up " CONFIG_CAM_WEBRTC_STATIC_IP ", link Mbps", info.speed_mbps);

    /* The encoder task clears its reference area (about 1.6 s) while the WHIP session comes up, then waits. */
    enc_run = true;
    enc_go = false;
    enc_ready = false;
    enc_alive = true;
    enc_result = 0;
    if (xTaskCreate(stream_enc_task, "cam_enc", STREAM_ENC_STACK_WORDS, NULL, STREAM_PRIO_ENC, &enc_task) != pdPASS) {
        enc_alive = false;
        stream_log("cam_enc task did not start");
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_ENCODER;
    }
    neon_tls_hw_reset_stats();
    int result = stream_connect();
    while (result == 0 && enc_alive && !enc_ready) {
        vTaskDelay(cam_log_drain() ? 1U : pdMS_TO_TICKS(STREAM_CONSOLE_MS));
    }
    if (result == 0 && !enc_alive) {
        result = enc_result != 0 ? enc_result : (int)STREAM_FAIL_ENCODER;
    }
    enc_go = result == 0;

    /* Console: drain the log ring, watch the key, the ISP, the encoder and the peer, one status line per second.
     * Only 'q' stops (fx1_fpga_uart.py sends it): another tool opening the shared UART must not end the stream. */
    const TickType_t started = xTaskGetTickCount();
    TickType_t last_report = started;
    TickType_t last_frame = started;
    uint32_t last_captured = counters.captured;
    uint32_t seconds = 0U;
    while (result == 0) {
        vTaskDelay(cam_log_drain() ? 1U : pdMS_TO_TICKS(STREAM_CONSOLE_MS));
        const int key = fx1_getc();
        if (key == 'q' || key == 'Q') {
            break;
        }
        cam_get_stats(&cam);
        if (cam.fault != 0U) {
            stream_log_value("ISP fault", cam.fault);
            result = (int)STREAM_FAIL_ISP;
            break;
        }
        if (!enc_alive) {
            result = enc_result != 0 ? enc_result : (int)STREAM_FAIL_ENCODE;
            break;
        }
        cam_whip_stats_t whip;
        cam_whip_get_stats(&whip);
        if (whip.webrtc.state != NEON_WEBRTC_STATE_CONNECTED) {
            stream_log_value("peer connection lost, state", (uint32_t)whip.webrtc.state);
            result = (int)STREAM_FAIL_PEER;
            break;
        }
        const TickType_t now = xTaskGetTickCount();
        if (counters.captured != last_captured) {
            last_captured = counters.captured;
            last_frame = now;
        } else if (now - last_frame >= pdMS_TO_TICKS(STREAM_CAMERA_STALL_MS)) {
            stream_log_value("no camera frame for 5 s (sensor/CSI stream stalled), csi_frames", cam.csi_frames);
            stream_log_value("ISP outputs since the start", cam.frames);
            result = (int)STREAM_FAIL_STALL;
            break;
        }
        if (now - last_report >= pdMS_TO_TICKS(STREAM_REPORT_MS)) {
            last_report = now;
            seconds = (uint32_t)((now - started) / pdMS_TO_TICKS(1000U));
            stream_report(seconds);
#if CONFIG_CAM_WEBRTC_SECONDS != 0
            if (seconds >= (uint32_t)CONFIG_CAM_WEBRTC_SECONDS) {
                break;
            }
#endif
        }
    }
    stream_log(result == 0 ? "stopping" : "stopping on an error");
    if (enc_alive) {
        stream_report(seconds); /* every task still runs: their handles are valid */
        stream_stacks();
    }
    cam_log_flush();
    enc_run = false;
    xTaskNotifyGive(enc_task);
    while (enc_alive) {
        vTaskDelay(1);
    }
    cam_whip_close(STREAM_DRAIN_MS);
#if !defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
    if (result != 0 && result != (int)STREAM_FAIL_WHIP && result != (int)STREAM_FAIL_CONNECT) {
        cam_dump();
    }
    cam_close();
#endif
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    result = stream_verdict(result);
    stream_log_value("SUMMARY exit", (uint32_t)result);
    return result;
}

/* WHIP offer/answer, then ICE + DTLS-SRTP, draining the console meanwhile. 0 or an exit code. */
static int stream_connect(void) {
    cam_whip_config_t config;
    memset(&config, 0, sizeof(config));
    config.whip_url = CONFIG_CAM_WEBRTC_WHIP_URL;
    config.bearer_token = CONFIG_CAM_WEBRTC_WHIP_TOKEN;
    config.video_fps = CONFIG_CAM_WEBRTC_FPS;
    config.priority = STREAM_PRIO_WORK;
#if defined(CONFIG_CAM_WEBRTC_RAW_UDP)
    config.net = net; /* SRTP/STUN/DTLS datagrams straight to the MAC driver, lwIP for the rest */
#endif
    config.done = stream_done;
    cam_log_flush();
    const uint64_t t0 = fx1_mtime();
    const neon_status_t status = cam_whip_open(&config);
    cam_whip_stats_t whip;
    cam_whip_get_stats(&whip);
    stream_log_value("WHIP POST status", whip.webrtc.http_status);
    if (status != NEON_OK) {
        stream_log_value("WHIP start failed", (uint32_t)status);
        return (int)STREAM_FAIL_WHIP;
    }
    stream_log_value("WHIP offer/answer ms", (uint32_t)((fx1_mtime() - t0) / (FX1_MTIME_HZ / 1000U)));
    const TickType_t start = xTaskGetTickCount();
    neon_status_t connected = NEON_TIMEOUT;
    while (connected == NEON_TIMEOUT &&
           (xTaskGetTickCount() - start) < pdMS_TO_TICKS(CONFIG_CAM_WEBRTC_CONNECT_TIMEOUT_MS)) {
        connected = cam_whip_wait_connected(STREAM_CONSOLE_MS);
        (void)cam_log_drain();
    }
    cam_whip_get_stats(&whip);
    if (connected != NEON_OK) {
        stream_log_value("ICE/DTLS-SRTP not connected, state", (uint32_t)whip.webrtc.state);
        return (int)STREAM_FAIL_CONNECT;
    }
    stream_log_value("CONNECTED (ICE + DTLS-SRTP AEAD_AES_128_GCM) after ms", whip.webrtc.connect_ms);
    return 0;
}

/* Clean stop: PASS needs frames sent, SRTP on the AES-GCM engine and no engine error. */
static int stream_verdict(int result) {
    cam_whip_stats_t whip;
    neon_tls_hw_stats_t hw;
    cam_whip_get_stats(&whip);
    neon_tls_hw_get_stats(&hw);
    stream_log_value("SUMMARY frames encoded", counters.encoded);
    stream_log_value("SUMMARY frames sent", whip.webrtc.frames_sent);
    stream_log_value("SUMMARY KiB sent", whip.webrtc.bytes_sent / 1024U);
    stream_log_value("SUMMARY SRTP packets", whip.webrtc.srtp_packets);
    stream_log_value("SUMMARY SRTCP received", whip.webrtc.rtcp_packets);
    stream_log_value("SUMMARY SRTCP authentication failures", whip.webrtc.srtp_auth_failures);
    stream_log_value("SUMMARY keyframe requests", whip.webrtc.keyframe_requests);
    stream_log_value("SUMMARY IDR pictures", counters.idr);
    stream_log_value("SUMMARY AES-GCM engine encryptions", hw.gcm_encrypt_hw);
    stream_log_value("SUMMARY AES-GCM engine decryptions", hw.gcm_decrypt_hw);
    stream_log_value("SUMMARY software GCM calls", hw.gcm_sw);
    stream_log_value("SUMMARY AES-GCM DMA in place (packet in the DMA window)", hw.gcm_dma_in_place);
    stream_log_value("SUMMARY AES-GCM DMA through the staging buffer", hw.gcm_dma_staged);
    stream_log_value("SUMMARY AES-GCM by the CPU (DMA path, short payload)", hw.gcm_dma_bypassed);
    stream_log_value("SUMMARY engine errors", hw.hw_errors);
    if (result == 0 && (whip.webrtc.frames_sent == 0U || hw.gcm_encrypt_hw == 0U || hw.hw_errors != 0U)) {
        result = (int)STREAM_FAIL_VERDICT;
    }
    stream_log(result == 0 ? STREAM_NAME " PASS" : STREAM_NAME " FAIL");
    return result;
}

static void stream_log(const char *text) {
    cam_log_line(STREAM_NAME, text);
}

static void stream_log_value(const char *text, uint32_t value) {
    cam_log_value(STREAM_NAME, text, value);
}

static int stream_parse_ip(const char *text, uint8_t out[4]) {
    ip4_addr_t address;
    if (ip4addr_aton(text, &address) == 0) {
        return 0;
    }
    out[0] = ip4_addr1(&address);
    out[1] = ip4_addr2(&address);
    out[2] = ip4_addr3(&address);
    out[3] = ip4_addr4(&address);
    return 1;
}

/* RTP media clock (90 kHz) from the CPU time base: the capture time of a frame. */
static uint32_t stream_clock_90k(void) {
    const uint64_t now = fx1_mtime();
    return (uint32_t)((now / FX1_MTIME_HZ) * STREAM_RTP_CLOCK_HZ +
                      (now % FX1_MTIME_HZ) * STREAM_RTP_CLOCK_HZ / FX1_MTIME_HZ);
}

/* Static IPv4. neon_net starts the tcpip thread. */
static neon_status_t stream_net_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-cam-webrtc", sizeof("fx1-cam-webrtc"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    /* One TX_DONE interrupt per STREAM_TX_COALESCE_FRAMES frames (or STREAM_TX_COALESCE_US after the last one)
     * instead of one per RTP packet. */
    config.eth.tx_coalesce_frames = STREAM_TX_COALESCE_FRAMES;
    config.eth.tx_coalesce_us = STREAM_TX_COALESCE_US;
    if (!stream_parse_ip(CONFIG_CAM_WEBRTC_STATIC_IP, config.ipv4_address) ||
        !stream_parse_ip(CONFIG_CAM_WEBRTC_STATIC_NETMASK, config.ipv4_netmask) ||
        !stream_parse_ip(CONFIG_CAM_WEBRTC_STATIC_GATEWAY, config.ipv4_gateway)) {
        return NEON_INVALID_PARAM;
    }
    neon_status_t status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status == NEON_OK) {
        status = neon_net_wait_ready(net, STREAM_STEP_TIMEOUT_MS);
    }
    if (status != NEON_OK) {
        stream_log_value("neon_net start/ready status", (uint32_t)status);
    }
    return status;
}

/* cam_whip copied the access unit out of its NAL area (or dropped it): the area may be encoded into again. */
static void stream_done(uint32_t tag) {
    stream_give_area(tag);
}

/* PLIC FX1_FPGA_IRQ_H264: reading STAT acknowledges the encoder (its level line falls before the PLIC
 * completion); the status bits stay for the driver, which reads STAT again. */
static BaseType_t stream_h264_irq(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    h264_stat = fx1_read32(FX1_FPGA_H264_BASE + STREAM_H264_STAT_OFF);
    ++h264_irqs;
    if (enc_task != NULL) {
        vTaskNotifyGiveFromISR(enc_task, &woken);
    }
    return woken;
}

/* Nothing to arm: the source stays enabled in the PLIC and a stale wake-up only costs one more STAT read. */
static int stream_irq_arm(void *context) {
    (void)context;
    return 0;
}

static int stream_irq_wait(void *context, uint32_t timeout_us) {
    (void)context;
    TickType_t ticks = pdMS_TO_TICKS((timeout_us + 999U) / 1000U);
    if (ticks == 0U) {
        ticks = 1U;
    }
    return ulTaskNotifyTake(pdTRUE, ticks) != 0U ? 1 : 0;
}

/* Polled fallback (no interrupt registered): sleep a tick between register polls. */
static void stream_encoder_yield(void *context, uint32_t delay_us) {
    (void)context;
    const TickType_t ticks = pdMS_TO_TICKS(delay_us / 1000U);
    vTaskDelay(ticks != 0U ? ticks : 1U);
}

/* SISLAB H.264 through neon_video: 1920x1072 coded (no crop), I P I P (WebRTC receivers expect no B pictures),
 * raw output split in place (no callback). */
static neon_status_t stream_open_encoder(void) {
    neon_video_enc_config_t config;
    neon_video_enc_get_default_config(&config);
    config.width = CAM_WIDTH;
    config.height = CAM_OUT_HEIGHT;
    config.crop_bottom = 0U;
    config.frame_rate_fps = CONFIG_CAM_WEBRTC_FPS;
    config.qp = CONFIG_CAM_WEBRTC_QP;
#if defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
    config.gop_m = 1U; /* a still frame: I pictures keep the load at the size of a camera picture */
    config.gop_n = 1U;
#else
    config.gop_m = CONFIG_CAM_WEBRTC_GOP_M;
    config.gop_n = CONFIG_CAM_WEBRTC_GOP_M == 1 ? 1U : 2U;
#endif
    config.sequence_frames = NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES;
    config.reference_addr = FX1_FPGA_H264_REF_BASE;
    config.reference_size_bytes = FX1_FPGA_H264_REF_SIZE;
    config.hold_buffer = NULL;
    if (use_irq) {
        config.irq_arm = stream_irq_arm;
        config.irq_wait = stream_irq_wait;
    }
    config.yield_callback = stream_encoder_yield;
    neon_status_t status = neon_video_enc_init(&encoder, NEON_VIDEO_ENC0);
    if (status == NEON_OK) {
        status = neon_video_enc_set_config(&encoder, &config);
    }
    if (status == NEON_OK) {
        status = stream_start_sequence();
    }
    if (status != NEON_OK) {
        stream_log_value("neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
    }
    h264enc_split_reset(&splitter);
    return status;
}

/* neon_video_enc_start() clears the reference area with the CPU (1920x1072: about 1.6 s on this image): at the
 * background priority, so that the ISP owner and the WebRTC session keep running meanwhile. */
static neon_status_t stream_start_sequence(void) {
    vTaskPrioritySet(NULL, STREAM_PRIO_WORK);
    const neon_status_t status = neon_video_enc_start(&encoder);
    vTaskPrioritySet(NULL, STREAM_PRIO_ENC);
    return status;
}

/* A NAL area neither with the encoder nor with cam_whip (a dropped job returns its area out of order, so the free
 * one is looked up). */
static int stream_take_area(uint32_t *area) {
    if (xSemaphoreTake(nal_free, pdMS_TO_TICKS(STREAM_STEP_TIMEOUT_MS)) != pdPASS) {
        return 0;
    }
    taskENTER_CRITICAL();
    uint32_t found = 0U;
    while (found < STREAM_NAL_AREAS && (nal_busy & (1U << found)) != 0U) {
        ++found;
    }
    nal_busy |= 1U << found;
    taskEXIT_CRITICAL();
    *area = found;
    return found < STREAM_NAL_AREAS;
}

static void stream_give_area(uint32_t area) {
    if (area >= STREAM_NAL_AREAS) {
        return;
    }
    taskENTER_CRITICAL();
    nal_busy &= ~(1U << area);
    taskEXIT_CRITICAL();
    (void)xSemaphoreGive(nal_free);
}

/* "cam_enc": opens the encoder, waits for the connection (enc_go), then one frame at a time, at most
 * CONFIG_CAM_WEBRTC_FPS: NAL area, newest ISP frame, encode, split, access unit to cam_whip. */
static void stream_enc_task(void *argument) {
    (void)argument;
    use_irq = NEON_FX1_IRQ_Register(FX1_FPGA_IRQ_H264, STREAM_IRQ_PRIORITY, stream_h264_irq, NULL) == pdPASS;
    if (stream_open_encoder() != NEON_OK) {
        stream_log("H.264 encoder did not start");
        enc_result = (int)STREAM_FAIL_ENCODER;
        enc_run = false;
    }
    enc_ready = true;
    while (enc_run && !enc_go) {
        vTaskDelay(pdMS_TO_TICKS(STREAM_ENC_GO_POLL_MS));
    }
    const TickType_t period = pdMS_TO_TICKS(1000U / (uint32_t)CONFIG_CAM_WEBRTC_FPS);
    TickType_t next = xTaskGetTickCount();
    while (enc_run) {
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(next - now) > 0) {
            vTaskDelay(next - now);
        }
        next += period;
        if ((int32_t)(xTaskGetTickCount() - next) > 0) {
            next = xTaskGetTickCount(); /* behind the rate: no catch-up burst */
        }
        uint32_t area = 0U;
        uint64_t t0 = fx1_mtime();
        if (!stream_take_area(&area)) {
            stream_log("NAL area still with cam_whip (sender stalled)");
            enc_result = (int)STREAM_FAIL_NAL;
            break;
        }
        counters.nal_wait_ticks += fx1_mtime() - t0;
        uint32_t slot = 0U;
        uint32_t base = 0U;
        t0 = fx1_mtime();
#if defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
        slot = CAM_NO_SLOT; /* cam_release() ignores it */
        base = FX1_FPGA_FRAME_BUF_BASE;
        const int got = 1;
#else
        const int got = cam_wait_frame(STREAM_FRAME_WAIT_MS, &slot, &base);
#endif
        counters.frame_wait_ticks += fx1_mtime() - t0;
        if (!got) {
            ++counters.no_frame;
            stream_give_area(area);
            continue;
        }
        ++counters.captured;
        if (stream_encode(slot, base, stream_clock_90k(), area) != 0) {
            enc_result = (int)STREAM_FAIL_ENCODE;
            break;
        }
    }
    (void)neon_video_enc_stop(&encoder);
    (void)neon_video_enc_deinit(&encoder);
    if (use_irq) {
        (void)NEON_FX1_IRQ_Unregister(FX1_FPGA_IRQ_H264, stream_h264_irq, NULL);
    }
    enc_alive = false;
    vTaskDelete(NULL);
}

/* Encode a frame into `area`, give the frame back, split, queue the access unit. Returns 0 or -1. */
static int stream_encode(uint32_t slot, uint32_t base, uint32_t timestamp, uint32_t area) {
    neon_video_enc_frame_order_t order;
    if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
        /* sequence complete (or failed): a new one starts with SPS, PPS and an IDR picture */
        (void)stream_start_sequence();
        if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
            cam_release(slot);
            stream_give_area(area);
            return -1;
        }
    }
    const uint32_t nal = FX1_FPGA_H264_NAL_BASE + area * STREAM_NAL_AREA_BYTES;
    neon_video_enc_frame_info_t frame;
    const uint64_t t0 = fx1_mtime();
    const neon_status_t encoded = neon_video_enc_encode_frame(&encoder, base, nal, STREAM_NAL_AREA_BYTES, &frame);
    counters.encode_ticks += fx1_mtime() - t0;
    cam_release(slot); /* the encoder has read the frame; the bitstream is in the NAL area */
    if (encoded != NEON_OK) {
        ++counters.encode_errors;
        stream_log_value("encode failed, neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
        stream_give_area(area);
        (void)stream_start_sequence(); /* WA2 reset, new sequence */
        return counters.encode_errors > 3U ? -1 : 0;
    }
    ++counters.encoded;
    counters.h264_bytes += frame.size_bytes;
    if ((frame.flags & NEON_VIDEO_ENC_FRAME_FLAG_PERF_VALID) != 0U) {
        counters.encode_cycles += frame.cycles;
        counters.encode_wait_cycles += frame.memory_wait_cycles;
        ++counters.perf_frames;
    }
    const uint64_t split_start = fx1_mtime();

    /* Encoder chunk -> NAL units in place; SPS/PPS again before an IDR picture that lacks them. */
    const char type = frame.order.frame_type == NEON_VIDEO_FRAME_TYPE_I   ? 'I'
                      : frame.order.frame_type == NEON_VIDEO_FRAME_TYPE_B ? 'B'
                                                                          : 'P';
    h264enc_split_unit_t parts[H264ENC_SPLIT_MAX_UNITS];
    const uint32_t part_count =
        h264enc_split_chunk(&splitter, nal, frame.size_bytes, type, frame.order.encode_index == 0U, parts);
    cam_whip_job_t job;
    memset(&job, 0, sizeof(job));
    job.tag = area;
    job.timestamp = timestamp;
    uint32_t count = 0U;
    uint32_t has_ps = 0U;
    for (uint32_t i = 0U; i < part_count; ++i) {
        if (parts[i].type == 7U) {
            stream_keep_ps(&parts[i], sps, &sps_bytes);
            has_ps = 1U;
        } else if (parts[i].type == 8U) {
            stream_keep_ps(&parts[i], pps, &pps_bytes);
        }
    }
    for (uint32_t i = 0U; i < part_count; ++i) {
        if (parts[i].type == 5U && has_ps == 0U && sps_bytes != 0U && pps_bytes != 0U) {
            job.units[count].addr = (uint32_t)(uintptr_t)sps;
            job.units[count++].size_bytes = sps_bytes;
            job.units[count].addr = (uint32_t)(uintptr_t)pps;
            job.units[count++].size_bytes = pps_bytes;
            has_ps = 1U;
            ++counters.ps_resent;
        }
        if (parts[i].type == 5U) {
            ++counters.idr;
        }
        cam_whip_unit_t *unit = &job.units[count++];
        memcpy(unit->prefix, parts[i].prefix, parts[i].prefix_len);
        unit->prefix_bytes = parts[i].prefix_len;
        unit->addr = parts[i].addr;
        unit->size_bytes = parts[i].len;
    }
    job.unit_count = count;
    counters.split_ticks += fx1_mtime() - split_start;
    if (count == 0U || cam_whip_submit(&job, STREAM_STEP_TIMEOUT_MS) != NEON_OK) {
        ++counters.submit_errors;
        stream_give_area(area);
    }
    return 0;
}

/* Keep an SPS/PPS (prefix + rest, no start code) to send again before later IDR pictures. */
static void stream_keep_ps(const h264enc_split_unit_t *unit, uint8_t *store, uint32_t *bytes) {
    const uint32_t total = unit->prefix_len + unit->len;
    if (total > STREAM_PS_MAX) {
        *bytes = 0U;
        return;
    }
    memcpy(store, unit->prefix, unit->prefix_len);
    h264enc_split_read(unit->addr, store + unit->prefix_len, unit->len);
    *bytes = total;
}

/* CPU share of a task over the report interval, in tenths of a percent. */
static uint32_t stream_cpu_permille(uint32_t ticks, uint32_t total) {
    return total != 0U ? (uint32_t)((uint64_t)ticks * 1000U / total) : 0U;
}

static uint32_t stream_per_frame_ms(uint64_t ticks, uint32_t frames) {
    return frames != 0U ? (uint32_t)(ticks / (FX1_MTIME_HZ / 1000U) / frames) : 0U;
}

/* One line per report: rates over the real time since the previous line, stage timings, WebRTC and AES-GCM engine
 * counters, CPU per task, trouble counters, ISP and 3A. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static cam_whip_stats_t previous_whip;
    static cam_stats_t previous_cam;
    static neon_tls_hw_stats_t previous_hw;
    static uint64_t previous_time;
    static uint32_t previous_eth_irqs;
    static uint32_t previous_irqs;
    static TaskHandle_t tasks[STREAM_TASKS];
    static uint32_t previous_run[STREAM_TASKS];
    cam_whip_stats_t whip;
    neon_tls_hw_stats_t hw;
    neon_eth_stats_t eth_stats;
    cam_stats_t cam;
    cam_whip_get_stats(&whip);
    neon_tls_hw_get_stats(&hw);
    memset(&eth_stats, 0, sizeof(eth_stats));
    LOCK_TCPIP_CORE();
    (void)neon_eth_get_stats(neon_net_get_eth(net), &eth_stats);
    UNLOCK_TCPIP_CORE();
    cam_get_stats(&cam);
    const stream_counters_t current = counters;
    const uint64_t now = fx1_mtime();
    uint32_t elapsed_ms =
        previous_time != 0U ? (uint32_t)((now - previous_time) / (FX1_MTIME_HZ / 1000U)) : seconds * 1000U;
    if (elapsed_ms == 0U) {
        elapsed_ms = 1U;
    }
    const uint32_t encoded = current.encoded - previous.encoded;
    const uint32_t sent = whip.webrtc.frames_sent - previous_whip.webrtc.frames_sent;
    const uint32_t perf = current.perf_frames - previous.perf_frames;
    const uint64_t cycles = current.encode_cycles - previous.encode_cycles;
    cam_log_puts("[" STREAM_NAME "] STAT");
    cam_log_field("t_s", seconds);
    cam_log_field("captured", current.captured);
    cam_log_field("encoded", current.encoded);
    cam_log_field("sent", whip.webrtc.frames_sent);
    cam_log_field("fps_x10", sent * 10000U / elapsed_ms);
    cam_log_field("enc_ms", stream_per_frame_ms(current.encode_ticks - previous.encode_ticks, encoded));
    cam_log_field("enc_hw_ms", perf != 0U ? (uint32_t)(cycles / perf / (FX1_FPGA_H264_CLOCK_HZ / 1000U)) : 0U);
    cam_log_field("enc_memwait_pct",
                  cycles != 0U ? (uint32_t)((current.encode_wait_cycles - previous.encode_wait_cycles) * 100U / cycles)
                               : 0U);
    cam_log_field("enc_irqs", h264_irqs - previous_irqs);
    cam_log_field("split_ms", stream_per_frame_ms(current.split_ticks - previous.split_ticks, encoded));
    cam_log_field("nal_wait_ms", stream_per_frame_ms(current.nal_wait_ticks - previous.nal_wait_ticks, encoded));
    cam_log_field("frame_wait_ms", stream_per_frame_ms(current.frame_wait_ticks - previous.frame_wait_ticks, encoded));
    cam_log_field("copy_ms", stream_per_frame_ms(whip.copy_ticks - previous_whip.copy_ticks, sent));
    cam_log_field("send_ms", stream_per_frame_ms(whip.send_ticks - previous_whip.send_ticks, sent));
    cam_log_field("frame_ms", sent != 0U ? elapsed_ms / sent : 0U);
    cam_log_field("kbps", (whip.webrtc.bytes_sent - previous_whip.webrtc.bytes_sent) * 8U / elapsed_ms);
    cam_log_field("au_max", whip.au_max_bytes);
    cam_log_field("srtp", whip.webrtc.srtp_packets);
    const uint32_t packets = whip.webrtc.srtp_packets - previous_whip.webrtc.srtp_packets;
    const uint32_t encryptions = hw.gcm_encrypt_hw - previous_hw.gcm_encrypt_hw;
    const uint32_t datagrams = whip.webrtc.udp_sends - previous_whip.webrtc.udp_sends;
    cam_log_field("srtp_per_s", packets * 1000U / elapsed_ms);
    /* Per RTP packet (us): whole send path (wall time), AES-GCM engine call, lwIP sendto (+ MAC). */
    cam_log_field("pkt_us", packets != 0U ? (uint32_t)((whip.send_ticks - previous_whip.send_ticks) /
                                                       (FX1_MTIME_HZ / 1000000U) / packets)
                                          : 0U);
    cam_log_field("gcm_us_pkt", encryptions != 0U
                                    ? (hw.hw_cycles - previous_hw.hw_cycles) / (FX1_MTIME_HZ / 1000000U) / encryptions
                                    : 0U);
    cam_log_field("udp_us_pkt",
                  datagrams != 0U ? (whip.webrtc.udp_send_us - previous_whip.webrtc.udp_send_us) / datagrams : 0U);
    cam_log_field("udp_raw", whip.webrtc.udp_raw_sends);
    cam_log_field("udp_lwip", whip.webrtc.udp_raw_fallbacks);
    cam_log_field("srtcp_in", whip.webrtc.rtcp_packets);
    cam_log_field("srtcp_auth_fail", whip.webrtc.srtp_auth_failures);
    cam_log_field("pli", whip.webrtc.keyframe_requests);
    cam_log_field("idr", current.idr);
    cam_log_field("gcm_hw_enc", hw.gcm_encrypt_hw);
    cam_log_field("gcm_hw_dec", hw.gcm_decrypt_hw);
    cam_log_field("gcm_sw", hw.gcm_sw);
    cam_log_field("gcm_dma_inplace", hw.gcm_dma_in_place);
    cam_log_field("gcm_dma_staged", hw.gcm_dma_staged);
    cam_log_field("gcm_dma_cpu", hw.gcm_dma_bypassed);
    cam_log_field("hw_err", hw.hw_errors);
    /* CPU per task (permille of the interval) from the FreeRTOS run-time counters. */
    const uint32_t total = (uint32_t)((now - previous_time) >> STREAM_RUNTIME_SHIFT);
    for (uint32_t i = 0U; i < STREAM_TASKS; ++i) {
        if (tasks[i] == NULL) {
            tasks[i] = xTaskGetHandle(task_names[i]);
        }
        const uint32_t run = tasks[i] != NULL ? (uint32_t)ulTaskGetRunTimeCounter(tasks[i]) : 0U;
        cam_log_field(cpu_fields[i], previous_time != 0U ? stream_cpu_permille(run - previous_run[i], total) : 0U);
        previous_run[i] = run;
    }
    cam_log_field("isp_polls", cam.polls - previous_cam.polls);
    cam_log_field("isp_irqs", cam.irqs - previous_cam.irqs);
    cam_log_field("isp_ms", cam.service_ms - previous_cam.service_ms);
    cam_log_field("isp_3a_ms", cam.worker_ms - previous_cam.worker_ms);
    cam_log_field("isp_3a_runs", cam.worker_runs - previous_cam.worker_runs);
    cam_log_field("eth_irqs", eth_stats.interrupts - previous_eth_irqs);
    previous_eth_irqs = eth_stats.interrupts;
    cam_log_field("mac_tx", eth_stats.mac_tx_frames);
    cam_log_field("tx_err", eth_stats.tx_errors);
    cam_log_field("mac_rx", eth_stats.mac_rx_frames);
    cam_log_field("send_err", whip.send_errors);
    cam_log_field("submit_err", current.submit_errors);
    cam_log_field("au_too_large", whip.too_large);
    cam_log_field("webrtc_drop", whip.webrtc.frames_dropped);
    cam_log_field("no_frame", current.no_frame);
    cam_log_field("link_restarts", cam.link_restarts);
    cam_log_field("csi_frames", cam.csi_frames);
    cam_log_field("csi_drop", cam.csi_drops);
    cam_log_field("csi_crc", cam.csi_crc_errors);
    cam_log_field("csi_ecc", cam.csi_ecc_errors);
    cam_log_field("isp_frames", cam.frames);
    cam_log_field("isp_drop", cam.stream_drops);
    cam_log_field("isp_stream_err", cam.stream_errors);
    cam_log_field("isp_fault", cam.fault);
    cam_log_field("aec", cam.aec_results);
    cam_log_field("awb", cam.awb_results);
    cam_log_field("luma", cam.luma);
    cam_log_field("cct", cam.cct);
    cam_log_field("exp_lines", cam.lines);
    cam_log_field("gain_q8", cam.gain_q8);
    cam_log_field("short_lines", cam.short_lines);
    cam_log_field("isp_damaged", cam.damaged);
    cam_log_field("pump_gap_ms", cam.pump_gap_max_ms);
    cam_log_field("enc_err", current.encode_errors);
    cam_log_field("wa1_repaired", splitter.repaired);
    cam_log_field("wa1_bad", splitter.bad + splitter.odd_tail);
    cam_log_field("heap_free", (uint32_t)xPortGetFreeHeapSize());
    cam_log_field("log_drop", cam_log_dropped());
    cam_log_puts("\n");
    previous = current;
    previous_whip = whip;
    previous_cam = cam;
    previous_hw = hw;
    previous_irqs = h264_irqs;
    previous_time = now;
}

#if defined(CONFIG_CAM_WEBRTC_SYNTHETIC)
/* Benchmark frame (I420 1920x1072 in the DDR4, 32-bit stores): luma 32 + ((x >> s) ^ (y >> s)) & 0x7F, chroma
 * gradients. */
static void stream_synthetic_fill(uint32_t base) {
    const uint32_t shift = (uint32_t)CONFIG_CAM_WEBRTC_SYNTHETIC_SHIFT;
    volatile uint32_t *luma = (volatile uint32_t *)(uintptr_t)base;
    for (uint32_t row = 0U; row < CAM_OUT_HEIGHT; ++row) {
        const uint32_t ry = row >> shift;
        for (uint32_t x = 0U; x < CAM_WIDTH; x += 4U) {
            uint32_t word = 0U;
            for (uint32_t k = 0U; k < 4U; ++k) {
                word |= (32U + ((((x + k) >> shift) ^ ry) & 0x7FU)) << (8U * k);
            }
            luma[(row * CAM_WIDTH + x) / 4U] = word;
        }
    }
    const uint32_t chroma_width = CAM_WIDTH / 2U;
    volatile uint32_t *u = (volatile uint32_t *)(uintptr_t)(base + CAM_Y_BYTES);
    volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)(base + CAM_Y_BYTES + CAM_Y_BYTES / 4U);
    for (uint32_t row = 0U; row < CAM_OUT_HEIGHT / 2U; ++row) {
        const uint32_t v_level = 96U + ((row >> 3) & 0x3FU);
        for (uint32_t x = 0U; x < chroma_width; x += 4U) {
            uint32_t word = 0U;
            for (uint32_t k = 0U; k < 4U; ++k) {
                word |= (96U + (((x + k) >> 3) & 0x3FU)) << (8U * k);
            }
            u[(row * chroma_width + x) / 4U] = word;
            v[(row * chroma_width + x) / 4U] = v_level * 0x01010101UL;
        }
    }
}
#endif

/* Stack left on each task (words), printed at the end: sizes for the next build. */
static void stream_stacks(void) {
    cam_log_puts("[" STREAM_NAME "] STACK_FREE_WORDS");
    for (uint32_t i = 0U; i + 1U < STREAM_TASKS; ++i) {
        TaskHandle_t task = xTaskGetHandle(task_names[i]);
        if (task != NULL) {
            cam_log_field(task_names[i], (uint32_t)uxTaskGetStackHighWaterMark(task));
        }
    }
    cam_log_field("h264_stat", h264_stat);
    cam_log_puts("\n");
}
