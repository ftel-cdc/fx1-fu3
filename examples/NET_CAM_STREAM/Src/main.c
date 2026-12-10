/**
 * @file    main.c
 * @brief   NET_CAM_STREAM: live camera to one raw I420 RTP/UDP stream on the FX1 FPGA camera image, bare metal.
 * @details IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART, I420 1920x1080,
 *          cam_isp.c) -> frame buffers in DDR4 -> RTP with RFC 4175 framing on CONFIG_CAM_STREAM_RAW_PORT: the
 *          frame exactly as the ISP wrote it (Y 1920 x 1080, then U and V 960 x 540, as 1620 lines of 1920
 *          bytes), sent by the MAC from the frame buffer without a copy, rate-capped
 *          (CONFIG_CAM_STREAM_RAW_KBPS). tools/rtp/rtp_raw_rx.py --format i420 --height 1080 rebuilds it.
 *          The H.264 stream is the separate example NET_CAM_H264.
 *          One main loop owns everything (no interrupt on this image): stream_service() runs lwIP poll, ARP,
 *          the packetizer, the ISP owner and the frame buffer release by TX ticket. Stops on a UART key or
 *          after CONFIG_CAM_STREAM_SECONDS; returns to the resident firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): frame buffers 0x90000000 (4 MiB each), MAC rings and RTP
 *          headers 0xA0000000.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "cam_log.h"
#include "fx1_fw.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "neon_net.h"
#include "neon_rtp_stream.h"
#include "lwip/ip4_addr.h"
#include "lwip/sys.h"
#include <stddef.h>
#include <string.h>

#if !defined(FX1_FPGA_PROFILE_CAMERA)
#error "NET_CAM_STREAM runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)"
#endif
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
#error "NET_CAM_STREAM is bare metal (CONFIG_NEON_MDF_NET_NO_SYS): the camera image has no interrupts"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_NO_SLOT 0xFFFFFFFFUL
#define STREAM_PUMP_PACKETS 16U
#define STREAM_RESOLVE_MS 100U
#define STREAM_ARP_WAIT_MS 3000U
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_FAIL_BASE 0x10U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_STEP_TIMEOUT_MS 10000U
/** One raw frame: the ISP's I420 planes as lines of CAM_WIDTH bytes (Y lines, then U and V at half width). */
#define STREAM_RAW_LINES (CAM_HEIGHT * 3U / 2U)

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t raw_frames;
    uint32_t send_errors;
    uint32_t service_calls;
    uint64_t rtp_ticks; /**< in neon_rtp_stream_pump() */
    uint64_t net_ticks; /**< in neon_net_poll() */
} stream_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_eth_handle_t *eth;
static struct netif *stream_netif;
static neon_rtp_stream_t *raw_stream;
static stream_counters_t counters;

static uint32_t raw_slot = STREAM_NO_SLOT; /**< frame buffer the MAC is reading */
static uint32_t raw_ticket;
static uint32_t raw_sealed;
static uint64_t raw_last;
static uint32_t raw_stopped; /**< no new frame once the stream stops */

static uint32_t last_poll_ms;
static uint32_t last_resolve_ms;

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static int stream_run(void);
static void stream_log(const char *text);
static void stream_log_value(const char *text, uint32_t value);
static void stream_put_field(const char *name, uint32_t value);
static int stream_parse_ip(const char *text, uint8_t out[4]);
static uint32_t stream_clock_90k(void);
static uint32_t stream_ms(uint64_t ticks);
static neon_status_t stream_net_up(void);
static neon_status_t stream_open_rtp(void);
static void stream_service(void);
static void stream_track_job(uint32_t retired);
static void stream_send_next(void);
static void stream_report(uint32_t seconds);
static void stream_drain(void);
static void stream_bench(void);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief Bare metal: set up, stream until a key or the time limit, stop.
 * @return 0 after a clean stop, STREAM_FAIL_BASE + step otherwise (the monitor prints FX1 APP EXIT).
 */
int main(void) {
    return stream_run();
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static int stream_run(void) {
    stream_log("NET_CAM_STREAM start, " FX1_PLATFORM_NAME ", bare metal (polled)");
    stream_log("camera -> FOX ISP (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART) CH0 I420 1920x1080 -> raw I420 RTP "
               "to " CONFIG_CAM_STREAM_DEST_IP "; any UART key stops");
    stream_log_value("raw port", CONFIG_CAM_STREAM_RAW_PORT);
    stream_log_value("raw ceiling kbit/s", CONFIG_CAM_STREAM_RAW_KBPS);
    stream_bench();
    const cam_status_t opened = cam_open();
    cam_stats_t cam;
    cam_get_stats(&cam);
    stream_log_value("ISP version", cam.version);
    if (opened != CAM_OK) {
        stream_log(cam_status_name(opened));
        cam_get_stats(&cam);
        stream_log_value("ISP fault", cam.fault);
        cam_dump();
        cam_close();
        return (int)STREAM_FAIL_BASE + 1;
    }
    stream_log("ISP owned: IQ profile loaded, AEC/AWB running");
    if (neon_net_init(&net, NEON_NET0) != NEON_OK || stream_net_up() != NEON_OK) {
        stream_log("network did not come up");
        cam_close();
        return (int)STREAM_FAIL_BASE + 2;
    }
    eth = neon_net_get_eth(net);
    stream_netif = neon_net_get_netif(net);
    neon_net_info_t info;
    (void)neon_net_get_info(net, &info);
    stream_log_value("link Mbps", info.speed_mbps);
    if (eth == NULL || stream_netif == NULL || stream_open_rtp() != NEON_OK) {
        stream_log("RTP stream did not open");
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 3;
    }
    const uint64_t started = fx1_mtime();
    uint64_t last_report = started;
    uint32_t seconds = 0U;
    int result = 0;
    while (fx1_getc() < 0) {
        stream_service();
        cam_get_stats(&cam);
        if (cam.fault != 0U) {
            stream_log_value("ISP fault", cam.fault);
            cam_dump();
            result = (int)STREAM_FAIL_BASE + 5;
            break;
        }
        stream_send_next();
        const uint64_t now = fx1_mtime();
        if (now - last_report >= (uint64_t)STREAM_REPORT_MS * (FX1_MTIME_HZ / 1000U)) {
            last_report = now;
            seconds = stream_ms(now - started) / 1000U;
            stream_report(seconds);
            static uint32_t dumped;
            if (seconds >= 10U && dumped == 0U) {
                dumped = 1U; /* one ISP/3A state dump for bring-up */
                cam_dump();
            }
#if CONFIG_CAM_STREAM_SECONDS != 0
            if (seconds >= (uint32_t)CONFIG_CAM_STREAM_SECONDS) {
                break;
            }
#endif
        }
    }
    stream_log(result == 0 ? "stopping" : "stopping on an error");
    stream_drain();
    cam_close();
    stream_report(seconds);
    (void)neon_rtp_stream_close(raw_stream);
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    stream_log_value("SUMMARY raw frames sent", counters.raw_frames);
    stream_log_value("SUMMARY exit", (uint32_t)result);
    return result;
}

static void stream_log(const char *text) {
    cam_log_flush(); /* keep the order of queued status lines and direct messages */
    fx1_puts("[NET_CAM_STREAM] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void stream_log_value(const char *text, uint32_t value) {
    cam_log_flush();
    fx1_puts("[NET_CAM_STREAM] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_putc('\n');
}

static void stream_put_field(const char *name, uint32_t value) {
    cam_log_field(name, value); /* status lines go through the console ring (cam_log.h) */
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

static uint32_t stream_ms(uint64_t ticks) {
    return (uint32_t)(ticks / (FX1_MTIME_HZ / 1000U));
}

/* Static IPv4 (the lab VLAN has no DHCP server for the board). */
static neon_status_t stream_net_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-cam", sizeof("fx1-cam"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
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

/* The session towards CONFIG_CAM_STREAM_DEST_IP; wait a little for the receiver's ARP answer. */
static neon_status_t stream_open_rtp(void) {
    neon_rtp_stream_config_t config;
    (void)neon_rtp_stream_get_default_config(&config);
    if (!stream_parse_ip(CONFIG_CAM_STREAM_DEST_IP, config.destination_ip)) {
        return NEON_INVALID_PARAM;
    }
    config.destination_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.source_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.ssrc = 0x46583149UL; /* "FX1I" */
    config.max_rate_kbps = CONFIG_CAM_STREAM_RAW_KBPS;
    const neon_status_t status = neon_rtp_stream_open(&raw_stream, &config);
    if (status != NEON_OK) {
        return status;
    }
    const uint32_t start = sys_now();
    while (neon_rtp_stream_resolve(raw_stream, stream_netif, sys_now()) != NEON_OK &&
           sys_now() - start < STREAM_ARP_WAIT_MS) {
        (void)neon_net_poll(net);
    }
    neon_rtp_stream_status_t rtp_status;
    (void)neon_rtp_stream_get_status(raw_stream, &rtp_status);
    stream_log(rtp_status.routed != 0U ? "receiver MAC resolved (ARP)"
                                       : "receiver MAC unknown yet: frames are dropped until ARP answers");
    return NEON_OK;
}

/* Everything that must keep moving: lwIP, ARP, the packetizer, the ISP owner, the frame buffer release. */
static void stream_service(void) {
    const uint32_t now_ms = sys_now();
    ++counters.service_calls;
    uint64_t t0 = fx1_mtime();
    if (now_ms != last_poll_ms) {
        last_poll_ms = now_ms;
        (void)neon_net_poll(net);
    }
    if (now_ms - last_resolve_ms >= STREAM_RESOLVE_MS) {
        last_resolve_ms = now_ms;
        (void)neon_rtp_stream_resolve(raw_stream, stream_netif, now_ms);
    }
    uint64_t t1 = fx1_mtime();
    counters.net_ticks += t1 - t0;
    (void)neon_rtp_stream_pump(raw_stream, eth, STREAM_PUMP_PACKETS, NULL);
    counters.rtp_ticks += fx1_mtime() - t1;
    uint32_t retired = 0U;
    if (neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
        stream_track_job(retired);
    }
    cam_service();
    cam_log_drain();
}

/* The frame buffer goes back to the ISP once the MAC read the frame's last packet. */
static void stream_track_job(uint32_t retired) {
    if (raw_slot == STREAM_NO_SLOT) {
        return;
    }
    neon_rtp_stream_status_t status;
    (void)neon_rtp_stream_get_status(raw_stream, &status);
    if (raw_sealed == 0U && status.busy == 0U) {
        raw_ticket = status.last_ticket;
        raw_sealed = 1U;
    }
    if (raw_sealed != 0U && neon_eth_tx_ticket_done(retired, raw_ticket)) {
        cam_release(raw_slot);
        raw_slot = STREAM_NO_SLOT;
        raw_sealed = 0U;
    }
}

/* Newest ISP frame onto the wire once the previous one has left (and CONFIG_CAM_STREAM_RAW_INTERVAL_MS). */
static void stream_send_next(void) {
    if (raw_stopped != 0U || raw_slot != STREAM_NO_SLOT) {
        return;
    }
    const uint64_t now = fx1_mtime();
#if CONFIG_CAM_STREAM_RAW_INTERVAL_MS != 0
    if (counters.raw_frames != 0U &&
        now - raw_last < (uint64_t)CONFIG_CAM_STREAM_RAW_INTERVAL_MS * (FX1_MTIME_HZ / 1000U)) {
        return;
    }
#endif
    uint32_t slot = 0U;
    uint32_t base = 0U;
    if (!cam_take(&slot, &base)) {
        return;
    }
    const neon_rtp_raw_frame_t raw = {(const uint8_t *)(uintptr_t)base, CAM_WIDTH, STREAM_RAW_LINES, CAM_WIDTH, 1U, 1U};
    if (neon_rtp_stream_send_raw(raw_stream, &raw, stream_clock_90k()) != NEON_OK) {
        ++counters.send_errors;
        cam_release(slot);
        return;
    }
    raw_slot = slot;
    raw_sealed = 0U;
    raw_last = now;
    ++counters.raw_frames;
}

/* One line per report: rates over the real time since the previous line, trouble counters, ISP and 3A. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static uint64_t previous_payload;
    static uint64_t previous_time;
    static uint32_t previous_service_ms;
    static uint32_t previous_worker_ms;
    neon_rtp_stream_stats_t stats;
    neon_eth_stats_t eth_stats;
    cam_stats_t cam;
    (void)neon_rtp_stream_get_stats(raw_stream, &stats);
    memset(&eth_stats, 0, sizeof(eth_stats));
    (void)neon_eth_get_stats(eth, &eth_stats);
    cam_get_stats(&cam);
    const uint64_t now = fx1_mtime();
    uint32_t elapsed_ms = previous_time != 0U ? stream_ms(now - previous_time) : seconds * 1000U;
    if (elapsed_ms == 0U) {
        elapsed_ms = 1U;
    }
    cam_log_puts("[NET_CAM_STREAM] STAT");
    stream_put_field("t_s", seconds);
    stream_put_field("raw_frames", counters.raw_frames);
    stream_put_field("fps_x10", (counters.raw_frames - previous.raw_frames) * 10000U / elapsed_ms);
    stream_put_field("raw_kbps", (uint32_t)((stats.payload_bytes_sent - previous_payload) * 8U / elapsed_ms));
    stream_put_field("pkts", stats.packets_sent);
    stream_put_field("loops", counters.service_calls - previous.service_calls);
    stream_put_field("rtp_ms", stream_ms(counters.rtp_ticks - previous.rtp_ticks));
    stream_put_field("net_ms", stream_ms(counters.net_ticks - previous.net_ticks));
    stream_put_field("isp_ms", cam.service_ms - previous_service_ms);
    stream_put_field("isp_3a_ms", cam.worker_ms - previous_worker_ms);
    stream_put_field("mac_tx", eth_stats.mac_tx_frames);
    stream_put_field("tx_err", eth_stats.tx_errors);
    stream_put_field("mac_rx", eth_stats.mac_rx_frames);
    stream_put_field("send_err", counters.send_errors);
    stream_put_field("unrouted", stats.jobs_unrouted);
    stream_put_field("aborted", stats.jobs_aborted);
    stream_put_field("ring_full", stats.tx_ring_full);
    stream_put_field("isp_frames", cam.frames);
    stream_put_field("isp_drop", cam.stream_drops);
    stream_put_field("isp_stream_err", cam.stream_errors);
    stream_put_field("isp_fault", cam.fault);
    stream_put_field("aec", cam.aec_results);
    stream_put_field("awb", cam.awb_results);
    stream_put_field("iq_applied", cam.profiles_applied);
    stream_put_field("luma", cam.luma);
    stream_put_field("cct", cam.cct);
    stream_put_field("exp_lines", cam.lines);
    stream_put_field("gain_q8", cam.gain_q8);
    stream_put_field("framing", cam.framing);
    stream_put_field("short_lines", cam.short_lines);
    stream_put_field("isp_damaged", cam.damaged);
    stream_put_field("pump_gap_ms", cam.pump_gap_max_ms);
    stream_put_field("log_drop", cam_log_dropped());
    cam_log_puts("\n");
    previous = counters;
    previous_payload = stats.payload_bytes_sent;
    previous_service_ms = cam.service_ms;
    previous_worker_ms = cam.worker_ms;
    previous_time = now;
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

/* Let the frame in flight go out, take no new one. */
static void stream_drain(void) {
    raw_stopped = 1U;
    const uint32_t start = sys_now();
    while (sys_now() - start < STREAM_DRAIN_MS) {
        stream_service();
        neon_rtp_stream_status_t status;
        (void)neon_rtp_stream_get_status(raw_stream, &status);
        if (status.busy == 0U && raw_slot == STREAM_NO_SLOT) {
            break;
        }
    }
    (void)neon_rtp_stream_abort(raw_stream);
}
