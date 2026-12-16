/**
 * @file    main.c
 * @brief   NET_CAM_STREAM: live camera to one raw I420 RTP/UDP stream on the FX1 FPGA camera image Profile 1,
 *          FreeRTOS.
 * @details IMX274 -> FOX CSI-2 -> FOX ISP CH0 (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART, I420 1920x1080,
 *          cam_isp.c) -> frame buffers in DDR4 -> RTP with RFC 4175 framing on CONFIG_CAM_STREAM_RAW_PORT: the
 *          frame exactly as the ISP wrote it (Y 1920 x 1080, then U and V 960 x 540, as 1620 lines of 1920
 *          bytes), sent by the MAC from the frame buffer without a copy, rate-capped
 *          (CONFIG_CAM_STREAM_RAW_KBPS). tools/rtp/rtp_raw_rx.py --format i420 --height 1080 rebuilds it.
 *          The H.264 stream is the separate example NET_CAM_H264.
 *          Tasks (priority): cam_isp (5, ISP interrupt + 50 ms backstop), tcpip (3, lwIP + Ethernet
 *          interrupt, neon_net), cam_raw (2: newest frame to cam_tx whenever it is idle), cam_tx (2: packets to
 *          the MAC, frame buffer back to the ISP when its last ticket retired), cam_3a (2: AEC/AWB worker),
 *          main (2: start-up, console, one status line per second, stop on a UART key or after
 *          CONFIG_CAM_STREAM_SECONDS). Time base: the FU3 timer tick (1 kHz). The application returns to the
 *          resident firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): frame buffers 0x90000000 (4 MiB each), MAC rings and RTP
 *          headers 0xA0000000.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "cam_log.h"
#include "cam_tx.h"
#include "fx1_fw.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "neon_freertos_fx1.h"
#include "neon_net.h"
#include "FreeRTOS.h"
#include "task.h"
#include "lwip/ip4_addr.h"
#include "lwip/tcpip.h"
#include <stddef.h>
#include <string.h>

#if !defined(FX1_FPGA_PROFILE_CAMERA)
#error "NET_CAM_STREAM runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)"
#endif
#if defined(CONFIG_NEON_MDF_NET_NO_SYS)
#error "NET_CAM_STREAM runs on FreeRTOS (CONFIG_NEON_MDF_NET_NO_SYS=n)"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_NAME "NET_CAM_STREAM"
#define STREAM_PRIO_ISP 5U
#define STREAM_PRIO_WORK 2U           /* cam_raw, cam_tx, cam_3a, main: round robin below the tcpip thread */
#define STREAM_MAIN_STACK_WORDS 4096U /* cam_open(): IQ profile and 3A package set-up */
#define STREAM_FEED_STACK_WORDS 1024U
#define STREAM_ARP_WAIT_MS 3000U
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_CONSOLE_MS 20U
#define STREAM_FRAME_WAIT_MS 100U
#define STREAM_FAIL_BASE 0x10U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_TX_COALESCE_FRAMES 128U
#define STREAM_TX_COALESCE_US 2000U
#define STREAM_STEP_TIMEOUT_MS 10000U
/** One raw frame: the ISP's I420 planes as lines of CAM_WIDTH bytes (Y lines, then U and V at half width). */
#define STREAM_RAW_LINES (CAM_OUT_HEIGHT * 3U / 2U)
/** Run-time statistics clock: fx1_mtime() >> 7 (FreeRTOSConfig.h). */
#define STREAM_RUNTIME_SHIFT 7U
#define STREAM_TASKS 7U

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t raw_frames;
    uint32_t send_errors;
    uint32_t no_frame; /**< cam_wait_frame() timeouts */
} stream_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static stream_counters_t counters;
static volatile bool feed_run;
static volatile bool feed_alive;
/** Tasks of the CPU report, in STAT field order. */
static const char *const task_names[STREAM_TASKS] = {"cam_isp", "cam_3a", "tcpip", "cam_tx", "cam_raw", "main", "IDLE"};
static const char *const cpu_fields[STREAM_TASKS] = {"cpu_isp",  "cpu_3a",   "cpu_tcpip", "cpu_tx",
                                                     "cpu_feed", "cpu_main", "cpu_idle"};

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
static void stream_feed_task(void *argument);
static void stream_report(uint32_t seconds);
static void stream_bench(void);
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
    stream_log("camera -> FOX ISP (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART) CH0 I420 1920x1080 -> raw I420 RTP "
               "to " CONFIG_CAM_STREAM_DEST_IP "; any UART key stops");
    stream_log_value("raw port", CONFIG_CAM_STREAM_RAW_PORT);
    stream_log_value("raw ceiling kbit/s", CONFIG_CAM_STREAM_RAW_KBPS);
    stream_bench();
    cam_log_flush();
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
    feed_run = true;
    feed_alive = true;
    if (xTaskCreate(stream_feed_task, "cam_raw", STREAM_FEED_STACK_WORDS, NULL, STREAM_PRIO_WORK, NULL) != pdPASS) {
        feed_alive = false;
        stream_log("cam_raw task did not start");
        cam_tx_close(0U);
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 4;
    }

    /* Console: drain the log ring, watch the key and the ISP, one status line per second. */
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
    stream_report(seconds); /* every task still runs: their handles are valid */
    stream_stacks();
    cam_log_flush();
    feed_run = false;
    while (feed_alive) {
        vTaskDelay(1);
    }
    cam_tx_close(STREAM_DRAIN_MS);
    if (result != 0) {
        cam_dump();
    }
    cam_close();
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    stream_log_value("SUMMARY raw frames sent", counters.raw_frames);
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

/* The session towards CONFIG_CAM_STREAM_DEST_IP and its task. */
static neon_status_t stream_tx_open(void) {
    cam_tx_config_t config;
    memset(&config, 0, sizeof(config));
    (void)neon_rtp_stream_get_default_config(&config.rtp);
    if (!stream_parse_ip(CONFIG_CAM_STREAM_DEST_IP, config.rtp.destination_ip)) {
        return NEON_INVALID_PARAM;
    }
    config.rtp.destination_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.rtp.source_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.rtp.ssrc = 0x46583149UL; /* "FX1I" */
    config.rtp.max_rate_kbps = CONFIG_CAM_STREAM_RAW_KBPS;
    config.priority = STREAM_PRIO_WORK;
    config.queue_jobs = 1U;
    config.done = stream_done;
    return cam_tx_open(net, &config, STREAM_ARP_WAIT_MS);
}

/* cam_tx: the MAC has read the frame (or dropped it): the buffer goes back to the ISP. */
static void stream_done(uint32_t tag) {
    cam_release(tag);
}

/* "cam_raw": whenever cam_tx is idle, the newest ISP frame onto the wire (and CONFIG_CAM_STREAM_RAW_INTERVAL_MS).
 * At most two frames are with the network: one being sent, one waiting for its last ticket. */
static void stream_feed_task(void *argument) {
    (void)argument;
#if CONFIG_CAM_STREAM_RAW_INTERVAL_MS != 0
    TickType_t last = 0U;
#endif
    while (feed_run) {
        if (!cam_tx_wait_idle(STREAM_FRAME_WAIT_MS)) {
            continue;
        }
#if CONFIG_CAM_STREAM_RAW_INTERVAL_MS != 0
        const TickType_t since = xTaskGetTickCount() - last;
        if (counters.raw_frames != 0U && since < pdMS_TO_TICKS(CONFIG_CAM_STREAM_RAW_INTERVAL_MS)) {
            vTaskDelay(pdMS_TO_TICKS(CONFIG_CAM_STREAM_RAW_INTERVAL_MS) - since);
            continue;
        }
#endif
        uint32_t slot = 0U;
        uint32_t base = 0U;
        if (!cam_wait_frame(STREAM_FRAME_WAIT_MS, &slot, &base)) {
            ++counters.no_frame;
            continue;
        }
        cam_tx_job_t job;
        memset(&job, 0, sizeof(job));
        job.kind = CAM_TX_RAW;
        job.tag = slot;
        job.timestamp = stream_clock_90k();
        job.raw =
            (neon_rtp_raw_frame_t){(const uint8_t *)(uintptr_t)base, CAM_WIDTH, STREAM_RAW_LINES, CAM_WIDTH, 1U, 1U};
        if (cam_tx_submit(&job, 0U) != NEON_OK) {
            ++counters.send_errors;
            cam_release(slot);
            continue;
        }
#if CONFIG_CAM_STREAM_RAW_INTERVAL_MS != 0
        last = xTaskGetTickCount();
#endif
        ++counters.raw_frames;
    }
    feed_alive = false;
    vTaskDelete(NULL);
}

/* CPU share of a task over the report interval, in tenths of a percent. */
static uint32_t stream_cpu_permille(uint32_t ticks, uint32_t total) {
    return total != 0U ? (uint32_t)((uint64_t)ticks * 1000U / total) : 0U;
}

/* One line per report: rates over the real time since the previous line, CPU per task, trouble counters, ISP
 * and 3A. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static cam_tx_stats_t previous_tx;
    static cam_stats_t previous_cam;
    static uint64_t previous_time;
    static uint32_t previous_eth_irqs;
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
    const uint64_t now = fx1_mtime();
    uint32_t elapsed_ms =
        previous_time != 0U ? (uint32_t)((now - previous_time) / (FX1_MTIME_HZ / 1000U)) : seconds * 1000U;
    if (elapsed_ms == 0U) {
        elapsed_ms = 1U;
    }
    const uint32_t ms_ticks = FX1_MTIME_HZ / 1000U;
    cam_log_puts("[" STREAM_NAME "] STAT");
    cam_log_field("t_s", seconds);
    cam_log_field("raw_frames", counters.raw_frames);
    cam_log_field("fps_x10", (counters.raw_frames - previous.raw_frames) * 10000U / elapsed_ms);
    cam_log_field("raw_kbps",
                  (uint32_t)((tx_stats.rtp.payload_bytes_sent - previous_tx.rtp.payload_bytes_sent) * 8U / elapsed_ms));
    cam_log_field("pkts", tx_stats.rtp.packets_sent);
    cam_log_field("rtp_ms", (uint32_t)((tx_stats.pump_ticks - previous_tx.pump_ticks) / ms_ticks));
    cam_log_field("lock_ms", (uint32_t)((tx_stats.lock_ticks - previous_tx.lock_ticks) / ms_ticks));
    cam_log_field("tx_waits", tx_stats.waits - previous_tx.waits);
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
    cam_log_field("send_err", counters.send_errors);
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
    cam_log_field("heap_free", (uint32_t)xPortGetFreeHeapSize());
    cam_log_field("log_drop", cam_log_dropped());
    cam_log_puts("\n");
    previous = counters;
    previous_tx = tx_stats;
    previous_cam = cam;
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
    cam_log_puts("\n");
}

/* Bring-up: cost of one access of each kind (ns), printed once before the ISP is taken over. */
static void stream_bench(void) {
    enum { N = 1000 };

    volatile uint32_t *ddr =
        (volatile uint32_t *)(uintptr_t)(FX1_FPGA_FRAME_BUF_BASE + FX1_FPGA_FRAME_BUF_SIZE - 4096U);
    volatile uint32_t *isp = (volatile uint32_t *)(uintptr_t)(FX1_FPGA_ISP_BASE + FX1_ISP_COMMON_VER_ID_OFFSET);
    static volatile uint32_t sysram[256];
    uint64_t t[5];
    uint64_t t0 = fx1_mtime();
    for (uint32_t i = 0U; i < N; ++i) {
        (void)ddr[i & 255U];
    }
    t[0] = fx1_mtime() - t0;
    t0 = fx1_mtime();
    for (uint32_t i = 0U; i < N; ++i) {
        ddr[i & 255U] = i;
    }
    t[1] = fx1_mtime() - t0;
    t0 = fx1_mtime();
    for (uint32_t i = 0U; i < N; ++i) {
        ddr[i & 255U] = i;
        (void)ddr[i & 255U];
    }
    t[2] = fx1_mtime() - t0;
    t0 = fx1_mtime();
    for (uint32_t i = 0U; i < N; ++i) {
        (void)sysram[i & 255U];
    }
    t[3] = fx1_mtime() - t0;
    t0 = fx1_mtime();
    for (uint32_t i = 0U; i < N; ++i) {
        (void)*isp;
    }
    t[4] = fx1_mtime() - t0;
    static const char *const names[5] = {"bench ns ddr4 read", "bench ns ddr4 write", "bench ns ddr4 write+readback",
                                         "bench ns sysram read", "bench ns isp register read"};
    for (uint32_t k = 0U; k < 5U; ++k) {
        stream_log_value(names[k], (uint32_t)(t[k] * (1000000000ULL / FX1_MTIME_HZ) / N));
    }
}
