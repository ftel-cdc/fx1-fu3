/**
 * @file    main.c
 * @brief   NET_CAM_H264: live camera to one H.264 RTP/UDP stream on the FX1 FPGA camera image Profile 1, FreeRTOS.
 * @details IMX274 -> FOX CSI-2 -> FOX ISP CH0 (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART, I420 cropped to
 *          1920x1072 by the ISP: whole 16-row macroblocks, examples/NET_CAM_STREAM/Src/cam_isp.c) -> frame
 *          buffers in DDR4 -> SISLAB encoder through neon_video -> RTP RFC 6184 on CONFIG_CAM_STREAM_H264_PORT.
 *          The encoder's output is split into NAL units in place (h264enc_split, WA1 repair) and sent without a
 *          copy; SPS/PPS go again before every IDR. The raw I420 stream is the separate example NET_CAM_STREAM.
 *          Tasks (priority): cam_enc (5: newest frame -> encoder, sleeps on the encoder interrupt, PLIC
 *          FX1_FPGA_IRQ_H264, while it works; access unit -> cam_tx), cam_isp (4, ISP interrupt + 50 ms
 *          backstop), tcpip (3, lwIP + Ethernet interrupt), cam_tx (2: packets to the MAC, NAL area back to cam_enc
 *          when its last ticket retired), cam_3a (2: AEC/AWB worker, runs while the encoder works), main (2:
 *          start-up, console, one status line per second, stop on a UART key or after
 *          CONFIG_CAM_STREAM_SECONDS). Time base: the FU3 timer tick (1 kHz). The application returns to the
 *          resident firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): reference frames 0x80000000, NAL areas 0x81000000 (two of
 *          8 MiB), frame buffers 0x90000000 (4 MiB each), MAC rings and RTP headers 0xA0000000.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "cam_log.h"
#include "cam_tx.h"
#include "fx1_fw.h"
#include "h264enc_split.h"
#include "neon_freertos_fx1.h"
#include "neon_net.h"
#include "video/neon_video.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "lwip/ip4_addr.h"
#include "lwip/tcpip.h"
#include <stddef.h>
#include <string.h>

#if !defined(FX1_FPGA_PROFILE_CAMERA)
#error "NET_CAM_H264 runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)"
#endif
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
#error "NET_CAM_H264 runs on FreeRTOS (CONFIG_NEON_MDF_NET_NO_SYS=n)"
#endif
#if !defined(CONFIG_CAM_STREAM_ISP_CROP_1072)
#error "NET_CAM_H264 encodes the ISP's 1920x1072 crop (CONFIG_CAM_STREAM_ISP_CROP_1072)"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_NAME "NET_CAM_H264"
/* cam_enc above cam_isp: a 3A run holds the ISP owner lock for about 100 ms and inherits cam_isp's priority when
 * cam_isp waits for it; the encoder's completion must still start the next frame at once. */
#define STREAM_PRIO_ENC 5U
#define STREAM_PRIO_ISP 4U
#define STREAM_PRIO_WORK 2U           /* cam_tx, cam_3a, main: round robin below the tcpip thread */
#define STREAM_MAIN_STACK_WORDS 4096U /* cam_open(): IQ profile and 3A package set-up */
#define STREAM_ENC_STACK_WORDS 2048U
#define STREAM_NAL_AREAS 2U
#define STREAM_NAL_AREA_BYTES (FX1_FPGA_H264_NAL_SIZE / STREAM_NAL_AREAS)
#define STREAM_ARP_WAIT_MS 3000U
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_CONSOLE_MS 20U
#define STREAM_FRAME_WAIT_MS 200U
#define STREAM_FAIL_BASE 0x10U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_TX_COALESCE_FRAMES 128U
#define STREAM_TX_COALESCE_US 2000U
#define STREAM_PS_MAX NEON_RTP_STREAM_COPY_MAX_BYTES
#define STREAM_UNITS_MAX (H264ENC_SPLIT_MAX_UNITS + 2U)
#define STREAM_STEP_TIMEOUT_MS 10000U
#define STREAM_IRQ_PRIORITY 2U
/** Encoder STAT register: reading it acknowledges the completion interrupt (SISLAB HW spec 4.4). */
#define STREAM_H264_STAT_OFF 0x04U
/** Run-time statistics clock: fx1_mtime() >> 7 (FreeRTOSConfig.h). */
#define STREAM_RUNTIME_SHIFT 7U
#define STREAM_TASKS 7U

_Static_assert(STREAM_UNITS_MAX <= NEON_RTP_H264_UNITS_MAX, "NAL units of one access unit");
_Static_assert(CAM_OUT_HEIGHT % 16U == 0U, "the encoder reads whole macroblock rows");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t captured;
    uint32_t encoded;
    uint32_t encode_errors;
    uint32_t send_errors;
    uint32_t no_frame;
    uint32_t h264_units;
    uint32_t idr;
    uint32_t ps_resent;
    uint64_t encode_ticks;
    uint64_t encode_cycles;      /**< encoder PERF_CYCLES (active), frames with valid counters */
    uint64_t encode_wait_cycles; /**< encoder PERF_MEM_WAIT (AXI wait) */
    uint32_t perf_frames;
    uint64_t split_ticks;    /**< NAL split and unit list */
    uint64_t nal_wait_ticks; /**< waiting for a NAL area (the MAC still reads it) */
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
static SemaphoreHandle_t nal_free; /* counting: NAL areas not with the encoder or the MAC */
static volatile uint32_t nal_busy; /* bit per NAL area (critical sections) */
static TaskHandle_t enc_task;
static volatile bool enc_run;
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
static const char *const task_names[STREAM_TASKS] = {"cam_isp", "cam_enc", "cam_3a", "tcpip", "cam_tx", "main", "IDLE"};
static const char *const cpu_fields[STREAM_TASKS] = {"cpu_isp", "cpu_enc",  "cpu_3a",  "cpu_tcpip",
                                                     "cpu_tx",  "cpu_main", "cpu_idle"};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void stream_main_task(void *argument);
static int stream_run(void);
static void stream_log(const char *text);
static void stream_log_value(const char *text, uint32_t value);
static int stream_parse_ip(const char *text, uint8_t out[4]);
static uint32_t stream_clock_90k(void);
static neon_status_t stream_net_up(void);
static neon_status_t stream_tx_open(void);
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
        return (int)STREAM_FAIL_BASE;
    }
    vTaskStartScheduler();
    return (int)STREAM_FAIL_BASE;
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
    stream_log("camera -> FOX ISP (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART) CH0 I420 1920x1072 -> H.264 RTP "
               "to " CONFIG_CAM_STREAM_DEST_IP "; any UART key stops");
    stream_log_value("H.264 port", CONFIG_CAM_STREAM_H264_PORT);
    cam_log_flush();
    nal_free = xSemaphoreCreateCounting(STREAM_NAL_AREAS, STREAM_NAL_AREAS);
    if (nal_free == NULL) {
        return (int)STREAM_FAIL_BASE;
    }
    const cam_config_t cam_config = {STREAM_PRIO_ISP, STREAM_PRIO_WORK};
    const cam_status_t opened = cam_open(&cam_config);
    cam_stats_t cam;
    cam_get_stats(&cam);
    stream_log_value("ISP version", cam.version);
    if (opened != CAM_OK) {
        stream_log(cam_status_name(opened));
        stream_log_value("ISP fault", cam.fault);
        cam_log_flush();
        cam_dump();
        cam_close();
        return (int)STREAM_FAIL_BASE + 1;
    }
    stream_log("ISP owned: IQ profile loaded, AEC/AWB running");
    cam_log_flush();
    if (neon_net_init(&net, NEON_NET0) != NEON_OK || stream_net_up() != NEON_OK) {
        stream_log("network did not come up");
        cam_close();
        return (int)STREAM_FAIL_BASE + 2;
    }
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    stream_log_value("link Mbps", info.speed_mbps);
    if (stream_tx_open() != NEON_OK) {
        stream_log("RTP stream did not open");
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 3;
    }
    cam_tx_stats_t tx_stats;
    cam_tx_get_stats(&tx_stats);
    stream_log(tx_stats.routed != 0U ? "receiver MAC resolved (ARP)"
                                     : "receiver MAC unknown yet: frames are dropped until ARP answers");
    enc_run = true;
    enc_alive = true;
    enc_result = 0;
    if (xTaskCreate(stream_enc_task, "cam_enc", STREAM_ENC_STACK_WORDS, NULL, STREAM_PRIO_ENC, &enc_task) != pdPASS) {
        enc_alive = false;
        stream_log("cam_enc task did not start");
        cam_tx_close(0U);
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 4;
    }

    /* Console: drain the log ring, watch the key, the ISP and the encoder, one status line per second. */
    const TickType_t started = xTaskGetTickCount();
    TickType_t last_report = started;
    uint32_t seconds = 0U;
    int result = 0;
    for (;;) {
        vTaskDelay(cam_log_drain() ? 1U : pdMS_TO_TICKS(STREAM_CONSOLE_MS));
        if (fx1_getc() >= 0) {
            break;
        }
        cam_get_stats(&cam);
        if (cam.fault != 0U) {
            stream_log_value("ISP fault", cam.fault);
            result = (int)STREAM_FAIL_BASE + 5;
            break;
        }
        if (!enc_alive) {
            result = enc_result != 0 ? enc_result : (int)STREAM_FAIL_BASE + 6;
            break;
        }
        const TickType_t now = xTaskGetTickCount();
        if (now - last_report >= pdMS_TO_TICKS(STREAM_REPORT_MS)) {
            last_report = now;
            seconds = (uint32_t)((now - started) / pdMS_TO_TICKS(1000U));
            stream_report(seconds);
#if CONFIG_CAM_STREAM_SECONDS != 0
            if (seconds >= (uint32_t)CONFIG_CAM_STREAM_SECONDS) {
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
    cam_tx_close(STREAM_DRAIN_MS);
    if (result != 0) {
        cam_dump();
    }
    cam_close();
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    stream_log_value("SUMMARY frames encoded", counters.encoded);
    stream_log_value("SUMMARY exit", (uint32_t)result);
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

/* RTP media clock (90 kHz) from the CPU time base. */
static uint32_t stream_clock_90k(void) {
    const uint64_t now = fx1_mtime();
    return (uint32_t)((now / FX1_MTIME_HZ) * STREAM_RTP_CLOCK_HZ +
                      (now % FX1_MTIME_HZ) * STREAM_RTP_CLOCK_HZ / FX1_MTIME_HZ);
}

/* Static IPv4 (the lab VLAN has no DHCP server for the board). neon_net starts the tcpip thread. */
static neon_status_t stream_net_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-cam", sizeof("fx1-cam"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    /* One TX_DONE interrupt per STREAM_TX_COALESCE_FRAMES frames (or STREAM_TX_COALESCE_US after the last one):
     * the RTP task reclaims the ring itself, the interrupt only wakes the tcpip thread. */
    config.eth.tx_coalesce_frames = STREAM_TX_COALESCE_FRAMES;
    config.eth.tx_coalesce_us = STREAM_TX_COALESCE_US;
    if (!stream_parse_ip(CONFIG_CAM_STREAM_STATIC_IP, config.ipv4_address) ||
        !stream_parse_ip(CONFIG_CAM_STREAM_STATIC_NETMASK, config.ipv4_netmask) ||
        !stream_parse_ip(CONFIG_CAM_STREAM_STATIC_GATEWAY, config.ipv4_gateway)) {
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

/* The session towards CONFIG_CAM_STREAM_DEST_IP and its task; two access units may wait behind the running one. */
static neon_status_t stream_tx_open(void) {
    cam_tx_config_t config;
    memset(&config, 0, sizeof(config));
    (void)neon_rtp_stream_get_default_config(&config.rtp);
    if (!stream_parse_ip(CONFIG_CAM_STREAM_DEST_IP, config.rtp.destination_ip)) {
        return NEON_INVALID_PARAM;
    }
    config.rtp.destination_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.rtp.source_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.rtp.ssrc = 0x46583148UL; /* "FX1H" */
    config.rtp.max_rate_kbps = 0U;  /* as fast as the ring drains */
    config.priority = STREAM_PRIO_WORK;
    config.queue_jobs = STREAM_NAL_AREAS;
    config.done = stream_done;
    return cam_tx_open(net, &config, STREAM_ARP_WAIT_MS);
}

/* cam_tx: the MAC has read the access unit (or dropped it): its NAL area may be encoded into again. */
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

/* SISLAB H.264 through neon_video: 1920x1072 coded (no crop), raw output split in place (no callback). */
static neon_status_t stream_open_encoder(void) {
    neon_video_enc_config_t config;
    neon_video_enc_get_default_config(&config);
    config.width = CAM_WIDTH;
    config.height = CAM_OUT_HEIGHT;
    config.crop_bottom = 0U;
    config.frame_rate_fps = CONFIG_CAM_STREAM_FPS;
    config.qp = CONFIG_CAM_STREAM_QP;
    config.gop_m = CONFIG_CAM_STREAM_GOP_M;
    config.gop_n = CONFIG_CAM_STREAM_GOP_M == 1 ? 1U : 2U;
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
 * background priority, so that the ISP owner keeps polling meanwhile. */
static neon_status_t stream_start_sequence(void) {
    vTaskPrioritySet(NULL, STREAM_PRIO_WORK);
    const neon_status_t status = neon_video_enc_start(&encoder);
    vTaskPrioritySet(NULL, STREAM_PRIO_ENC);
    return status;
}

/* A NAL area neither with the encoder nor with the MAC (areas come back in job order, but a failed job returns
 * its own area at once, so the free one is looked up). */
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

/* "cam_enc": one frame at a time, at most CONFIG_CAM_STREAM_FPS: NAL area, newest ISP frame, encode, split,
 * access unit to cam_tx. */
static void stream_enc_task(void *argument) {
    (void)argument;
    use_irq = NEON_FX1_IRQ_Register(FX1_FPGA_IRQ_H264, STREAM_IRQ_PRIORITY, stream_h264_irq, NULL) == pdPASS;
    if (stream_open_encoder() != NEON_OK) {
        stream_log("H.264 encoder did not start");
        enc_result = (int)STREAM_FAIL_BASE + 4;
        enc_run = false;
    }
    const TickType_t period = pdMS_TO_TICKS(1000U / (uint32_t)CONFIG_CAM_STREAM_FPS);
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
            stream_log("NAL area still with the MAC (TX stalled)");
            enc_result = (int)STREAM_FAIL_BASE + 7;
            break;
        }
        counters.nal_wait_ticks += fx1_mtime() - t0;
        uint32_t slot = 0U;
        uint32_t base = 0U;
        t0 = fx1_mtime();
        const int got = cam_wait_frame(STREAM_FRAME_WAIT_MS, &slot, &base);
        counters.frame_wait_ticks += fx1_mtime() - t0;
        if (!got) {
            ++counters.no_frame;
            stream_give_area(area);
            continue;
        }
        ++counters.captured;
        if (stream_encode(slot, base, stream_clock_90k(), area) != 0) {
            enc_result = (int)STREAM_FAIL_BASE + 6;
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
    cam_tx_job_t job;
    memset(&job, 0, sizeof(job));
    job.kind = CAM_TX_H264;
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
            job.units[count].data = sps; /* small: copied into the packet header */
            job.units[count++].size_bytes = sps_bytes;
            job.units[count].data = pps;
            job.units[count++].size_bytes = pps_bytes;
            has_ps = 1U;
            ++counters.ps_resent;
        }
        if (parts[i].type == 5U) {
            ++counters.idr;
        }
        neon_rtp_nal_t *unit = &job.units[count++];
        memcpy(unit->prefix, parts[i].prefix, parts[i].prefix_len);
        unit->prefix_bytes = parts[i].prefix_len;
        unit->data = (const uint8_t *)(uintptr_t)parts[i].addr;
        unit->size_bytes = parts[i].len;
    }
    job.unit_count = count;
    counters.split_ticks += fx1_mtime() - split_start;
    if (count == 0U || cam_tx_submit(&job, STREAM_STEP_TIMEOUT_MS) != NEON_OK) {
        ++counters.send_errors;
        stream_give_area(area);
        return 0;
    }
    counters.h264_units += count;
    return 0;
}

/* Keep an SPS/PPS to send again before later IDR pictures (small enough to travel in a packet header). */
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

/* One line per report: rates over the real time since the previous line, stage timings, CPU per task, trouble
 * counters, ISP and 3A. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static cam_tx_stats_t previous_tx;
    static cam_stats_t previous_cam;
    static uint64_t previous_time;
    static uint32_t previous_eth_irqs;
    static uint32_t previous_irqs;
    static TaskHandle_t tasks[STREAM_TASKS];
    static uint32_t previous_run[STREAM_TASKS];
    cam_tx_stats_t tx_stats;
    neon_eth_stats_t eth_stats;
    cam_stats_t cam;
    cam_tx_get_stats(&tx_stats);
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
    const uint32_t perf = current.perf_frames - previous.perf_frames;
    const uint64_t cycles = current.encode_cycles - previous.encode_cycles;
    const uint32_t ms_ticks = FX1_MTIME_HZ / 1000U;
    cam_log_puts("[" STREAM_NAME "] STAT");
    cam_log_field("t_s", seconds);
    cam_log_field("captured", current.captured);
    cam_log_field("encoded", current.encoded);
    cam_log_field("fps_x10", encoded * 10000U / elapsed_ms);
    cam_log_field("enc_ms", stream_per_frame_ms(current.encode_ticks - previous.encode_ticks, encoded));
    cam_log_field("enc_hw_ms", perf != 0U ? (uint32_t)(cycles / perf / (FX1_FPGA_H264_CLOCK_HZ / 1000U)) : 0U);
    cam_log_field("enc_memwait_pct",
                  cycles != 0U ? (uint32_t)((current.encode_wait_cycles - previous.encode_wait_cycles) * 100U / cycles)
                               : 0U);
    cam_log_field("enc_irqs", h264_irqs - previous_irqs);
    cam_log_field("split_ms", stream_per_frame_ms(current.split_ticks - previous.split_ticks, encoded));
    cam_log_field("nal_wait_ms", stream_per_frame_ms(current.nal_wait_ticks - previous.nal_wait_ticks, encoded));
    cam_log_field("frame_wait_ms", stream_per_frame_ms(current.frame_wait_ticks - previous.frame_wait_ticks, encoded));
    cam_log_field("frame_ms", encoded != 0U ? elapsed_ms / encoded : 0U);
    cam_log_field("h264_kbps",
                  (uint32_t)((tx_stats.rtp.payload_bytes_sent - previous_tx.rtp.payload_bytes_sent) * 8U / elapsed_ms));
    cam_log_field("rtp_ms", (uint32_t)((tx_stats.pump_ticks - previous_tx.pump_ticks) / ms_ticks));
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
    cam_log_field("idr", current.idr);
    cam_log_field("pkts", tx_stats.rtp.packets_sent);
    cam_log_field("eth_irqs", eth_stats.interrupts - previous_eth_irqs);
    previous_eth_irqs = eth_stats.interrupts;
    cam_log_field("mac_tx", eth_stats.mac_tx_frames);
    cam_log_field("tx_err", eth_stats.tx_errors);
    cam_log_field("mac_rx", eth_stats.mac_rx_frames);
    cam_log_field("send_err", current.send_errors);
    cam_log_field("no_frame", current.no_frame);
    cam_log_field("unrouted", tx_stats.rtp.jobs_unrouted);
    cam_log_field("aborted", tx_stats.rtp.jobs_aborted);
    cam_log_field("stalls", tx_stats.stalls);
    cam_log_field("ring_full", tx_stats.rtp.tx_ring_full);
    cam_log_field("link_restarts", cam.link_restarts);
    cam_log_field("csi_frames", cam.csi_frames);
    cam_log_field("csi_drop", cam.csi_drops);
    cam_log_field("csi_crc", cam.csi_crc_errors);
    cam_log_field("csi_ecc", cam.csi_ecc_errors);
    cam_log_field("csi_abort", cam.csi_lane_aborts);
    cam_log_field("isp_frames", cam.frames);
    cam_log_field("isp_drop", cam.stream_drops);
    cam_log_field("isp_stream_err", cam.stream_errors);
    cam_log_field("isp_fault", cam.fault);
    cam_log_field("aec", cam.aec_results);
    cam_log_field("awb", cam.awb_results);
    cam_log_field("iq_applied", cam.profiles_applied);
    cam_log_field("luma", cam.luma);
    cam_log_field("cct", cam.cct);
    cam_log_field("exp_lines", cam.lines);
    cam_log_field("gain_q8", cam.gain_q8);
    cam_log_field("framing", cam.framing);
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
    previous_tx = tx_stats;
    previous_cam = cam;
    previous_irqs = h264_irqs;
    previous_time = now;
}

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
