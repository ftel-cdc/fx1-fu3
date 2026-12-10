/**
 * @file    main.c
 * @brief   NET_CAM_STREAM: live camera to two RTP/UDP streams on the FX1 FPGA camera image, bare metal.
 * @details IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (I420 1920x1080, set up by the resident firmware) ->
 *          frame slots in DDR4 -> two streams to one receiver:
 *          - H.264 (SISLAB encoder through neon_video, 1920x1088 coded, cropped to 1080) as RTP RFC 6184
 *            on CONFIG_CAM_STREAM_H264_PORT; the encoder's output is split into NAL units in place
 *            (h264enc_split, WA1 repair) and sent without a copy; SPS/PPS go again before every IDR;
 *          - the raw ISP frame (the coded I420 frame the encoder read, Y/U/V planes as they lie in memory)
 *            as RTP with RFC 4175 framing on CONFIG_CAM_STREAM_RAW_PORT, rate-capped, whenever the raw
 *            stream is idle: tools/rtp/rtp_raw_rx.py --format i420 rebuilds it.
 *          One main loop owns everything (no interrupt on this image): it captures into a free slot while
 *          the previous frame is padded and encoded, and every wait (ISP, padding, encoder polls) runs
 *          stream_service(): lwIP poll, ARP, both packetizers, capture progress, slot and NAL buffer
 *          release by TX ticket. Stops on a UART key or after CONFIG_CAM_STREAM_SECONDS; returns to the
 *          resident firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): reference frames 0x80000000, NAL areas 0x81000000 (two of
 *          8 MiB), slots 0x90000000 (4 MiB each), MAC rings and RTP headers 0xA0000000.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "fx1_fw.h"
#include "h264enc_split.h"
#include "neon_net.h"
#include "neon_rtp_stream.h"
#include "video/neon_video.h"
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
#define STREAM_SLOTS CONFIG_CAM_STREAM_SLOTS
#define STREAM_SLOT_BYTES 0x00400000U
#define STREAM_NO_SLOT 0xFFFFFFFFUL
#define STREAM_NAL_AREAS 2U
#define STREAM_NAL_AREA_BYTES (FX1_FPGA_H264_NAL_SIZE / STREAM_NAL_AREAS)
#define STREAM_PUMP_PACKETS 16U
#define STREAM_RESOLVE_MS 100U
#define STREAM_ARP_WAIT_MS 3000U
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_CAPTURE_ERRORS_MAX 5U
#define STREAM_FAIL_BASE 0x10U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_PS_MAX NEON_RTP_STREAM_COPY_MAX_BYTES
#define STREAM_UNITS_MAX (H264ENC_SPLIT_MAX_UNITS + 2U)
#define STREAM_STEP_TIMEOUT_MS 10000U

_Static_assert(STREAM_SLOTS >= 2U && STREAM_SLOTS * STREAM_SLOT_BYTES <= FX1_FPGA_FRAME_BUF_SIZE,
               "frame slots fit FX1_FPGA_FRAME_BUF");
_Static_assert(CAM_CODED_FRAME_BYTES <= STREAM_SLOT_BYTES, "a coded I420 frame fits a slot");
_Static_assert(STREAM_UNITS_MAX <= NEON_RTP_H264_UNITS_MAX, "NAL units of one access unit");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    SLOT_FREE = 0,
    SLOT_CAPTURING, /**< the ISP writes it */
    SLOT_CAPTURED,  /**< complete frame waiting to be encoded */
    SLOT_WORK,      /**< being padded and encoded */
    SLOT_RAW        /**< read by the MAC for the raw stream */
} stream_slot_state_t;

typedef struct {
    uint32_t captured;
    uint32_t encoded;
    uint32_t encode_errors;
    uint32_t h264_units;
    uint32_t idr;
    uint32_t raw_frames;
    uint32_t unrouted;
    uint32_t ps_resent;
    uint64_t pad_ticks;
    uint64_t encode_ticks;
    uint32_t h264_bytes;
} stream_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_eth_handle_t *eth;
static struct netif *stream_netif;
static neon_rtp_stream_t *h264_stream;
static neon_rtp_stream_t *raw_stream;
static neon_video_enc_handle_t encoder;
static h264enc_split_t splitter;
static stream_counters_t counters;

static stream_slot_state_t slot_state[STREAM_SLOTS];
static uint32_t slot_timestamp[STREAM_SLOTS];
static uint32_t capture_slot = STREAM_NO_SLOT;
static uint32_t capture_errors;
static cam_status_t capture_failure;
static uint64_t next_capture;
static uint64_t capture_period;

static uint32_t raw_slot = STREAM_NO_SLOT;
static uint32_t raw_ticket;
static uint32_t raw_sealed;
static uint64_t raw_last;

static uint32_t nal_ticket[STREAM_NAL_AREAS];
static uint32_t nal_sealed[STREAM_NAL_AREAS];
static uint32_t nal_pending[STREAM_NAL_AREAS];
static uint32_t h264_job_area = STREAM_NO_SLOT;

static uint8_t sps[STREAM_PS_MAX];
static uint8_t pps[STREAM_PS_MAX];
static uint32_t sps_bytes;
static uint32_t pps_bytes;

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
static uint32_t stream_slot_base(uint32_t slot);
static neon_status_t stream_net_up(void);
static neon_status_t stream_open_rtp(void);
static neon_status_t stream_open_encoder(void);
static void stream_service(void);
static void stream_pad_hook(void);
static void stream_encoder_yield(void *context, uint32_t delay_us);
static void stream_capture_service(void);
static void stream_track_jobs(uint32_t retired);
static int stream_wait_nal_area(uint32_t area);
static int stream_encode(uint32_t slot);
static void stream_keep_ps(const h264enc_split_unit_t *unit, uint8_t *store, uint32_t *bytes);
static void stream_report(uint32_t seconds);
static void stream_drain(void);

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
    stream_log("camera -> FOX ISP CH0 I420 1920x1080 -> H.264 RTP to " CONFIG_CAM_STREAM_DEST_IP
               " and raw I420 RTP; any UART key stops");
    stream_log_value("H.264 port", CONFIG_CAM_STREAM_H264_PORT);
    stream_log_value("raw port", CONFIG_CAM_STREAM_RAW_PORT);
    stream_log_value("raw ceiling kbit/s (0: off)", CONFIG_CAM_STREAM_RAW_KBPS);
    const cam_status_t opened = cam_open();
    cam_stats_t cam;
    cam_get_stats(&cam);
    stream_log_value("ISP version", cam.version);
    if (opened != CAM_OK) {
        stream_log(cam_status_name(opened));
        return (int)STREAM_FAIL_BASE + 1;
    }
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
        stream_log("RTP streams did not open");
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 3;
    }
    capture_period = (uint64_t)FX1_MTIME_HZ / CONFIG_CAM_STREAM_FPS;
    next_capture = fx1_mtime();
    if (stream_open_encoder() != NEON_OK) {
        stream_log("H.264 encoder did not start");
        (void)neon_net_stop(net);
        cam_close();
        return (int)STREAM_FAIL_BASE + 4;
    }
    const uint64_t started = fx1_mtime();
    uint64_t last_report = started;
    uint32_t seconds = 0U;
    int result = 0;
    while (fx1_getc() < 0) {
        stream_service();
        if (capture_errors >= STREAM_CAPTURE_ERRORS_MAX) {
            stream_log(cam_status_name(capture_failure));
            result = (int)STREAM_FAIL_BASE + 5;
            break;
        }
        for (uint32_t slot = 0U; slot < STREAM_SLOTS; ++slot) {
            if (slot_state[slot] == SLOT_CAPTURED && stream_encode(slot) != 0) {
                result = (int)STREAM_FAIL_BASE + 6;
            }
        }
        if (result != 0) {
            break;
        }
        const uint64_t now = fx1_mtime();
        if (now - last_report >= (uint64_t)STREAM_REPORT_MS * (FX1_MTIME_HZ / 1000U)) {
            last_report = now;
            stream_report(++seconds);
#if CONFIG_CAM_STREAM_SECONDS != 0
            if (seconds >= (uint32_t)CONFIG_CAM_STREAM_SECONDS) {
                break;
            }
#endif
        }
    }
    stream_log(result == 0 ? "stopping" : "stopping on an error");
    stream_drain();
    (void)neon_video_enc_stop(&encoder);
    (void)neon_video_enc_deinit(&encoder);
    cam_close();
    stream_report(seconds);
    (void)neon_rtp_stream_close(h264_stream);
    (void)neon_rtp_stream_close(raw_stream);
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    stream_log_value("SUMMARY frames encoded", counters.encoded);
    stream_log_value("SUMMARY raw frames sent", counters.raw_frames);
    stream_log_value("SUMMARY exit", (uint32_t)result);
    return result;
}

static void stream_log(const char *text) {
    fx1_puts("[NET_CAM_STREAM] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void stream_log_value(const char *text, uint32_t value) {
    fx1_puts("[NET_CAM_STREAM] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_putc('\n');
}

static void stream_put_field(const char *name, uint32_t value) {
    fx1_putc(' ');
    fx1_puts(name);
    fx1_putc('=');
    fx1_putdec(value);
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

static uint32_t stream_slot_base(uint32_t slot) {
    return FX1_FPGA_FRAME_BUF_BASE + slot * STREAM_SLOT_BYTES;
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

/* Both sessions towards CONFIG_CAM_STREAM_DEST_IP; wait a little for the receiver's ARP answer. */
static neon_status_t stream_open_rtp(void) {
    neon_rtp_stream_config_t config;
    (void)neon_rtp_stream_get_default_config(&config);
    if (!stream_parse_ip(CONFIG_CAM_STREAM_DEST_IP, config.destination_ip)) {
        return NEON_INVALID_PARAM;
    }
    config.destination_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.source_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.ssrc = 0x46583148UL; /* "FX1H" */
    config.max_rate_kbps = 0U;  /* H.264 first: as fast as the ring drains */
    neon_status_t status = neon_rtp_stream_open(&h264_stream, &config);
    config.destination_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.source_port = (uint16_t)CONFIG_CAM_STREAM_RAW_PORT;
    config.ssrc = 0x46583149UL; /* "FX1I" */
    config.max_rate_kbps = CONFIG_CAM_STREAM_RAW_KBPS;
    if (status == NEON_OK) {
        status = neon_rtp_stream_open(&raw_stream, &config);
    }
    if (status != NEON_OK) {
        return status;
    }
    const uint32_t start = sys_now();
    while (neon_rtp_stream_resolve(h264_stream, stream_netif, sys_now()) != NEON_OK &&
           sys_now() - start < STREAM_ARP_WAIT_MS) {
        (void)neon_net_poll(net);
    }
    (void)neon_rtp_stream_resolve(raw_stream, stream_netif, sys_now());
    neon_rtp_stream_status_t rtp_status;
    (void)neon_rtp_stream_get_status(h264_stream, &rtp_status);
    stream_log(rtp_status.routed != 0U ? "receiver MAC resolved (ARP)"
                                       : "receiver MAC unknown yet: frames are dropped until ARP answers");
    return NEON_OK;
}

/* SISLAB H.264 through neon_video: 1920x1088 coded, crop 8, raw output (split in place, no callback). */
static neon_status_t stream_open_encoder(void) {
    neon_video_enc_config_t config;
    neon_video_enc_get_default_config(&config);
    config.width = CAM_WIDTH;
    config.height = CAM_CODED_HEIGHT;
    config.crop_bottom = CAM_CODED_HEIGHT - CAM_HEIGHT;
    config.frame_rate_fps = CONFIG_CAM_STREAM_FPS;
    config.qp = CONFIG_CAM_STREAM_QP;
    config.gop_m = CONFIG_CAM_STREAM_GOP_M;
    config.gop_n = CONFIG_CAM_STREAM_GOP_M == 1 ? 1U : 2U;
    config.sequence_frames = NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES;
    config.reference_addr = FX1_FPGA_H264_REF_BASE;
    config.reference_size_bytes = FX1_FPGA_H264_REF_SIZE;
    config.hold_buffer = NULL;
    config.yield_callback = stream_encoder_yield;
    config.yield_context = NULL;
    neon_status_t status = neon_video_enc_init(&encoder, NEON_VIDEO_ENC0);
    if (status == NEON_OK) {
        status = neon_video_enc_set_config(&encoder, &config);
    }
    if (status == NEON_OK) {
        status = neon_video_enc_start(&encoder);
    }
    if (status != NEON_OK) {
        stream_log_value("neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
    }
    h264enc_split_reset(&splitter);
    return status;
}

/* Everything that must keep moving while the loop waits: lwIP, ARP, both packetizers, the capture. */
static void stream_service(void) {
    const uint32_t now_ms = sys_now();
    if (now_ms != last_poll_ms) {
        last_poll_ms = now_ms;
        (void)neon_net_poll(net);
    }
    if (now_ms - last_resolve_ms >= STREAM_RESOLVE_MS) {
        last_resolve_ms = now_ms;
        (void)neon_rtp_stream_resolve(h264_stream, stream_netif, now_ms);
        (void)neon_rtp_stream_resolve(raw_stream, stream_netif, now_ms);
    }
    neon_rtp_stream_status_t h264_status;
    (void)neon_rtp_stream_pump(h264_stream, eth, STREAM_PUMP_PACKETS, NULL);
    (void)neon_rtp_stream_get_status(h264_stream, &h264_status);
    if (h264_status.busy == 0U) {
        (void)neon_rtp_stream_pump(raw_stream, eth, STREAM_PUMP_PACKETS, NULL);
    }
    uint32_t retired = 0U;
    if (neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
        stream_track_jobs(retired);
    }
    stream_capture_service();
}

static void stream_pad_hook(void) {
    stream_service();
}

/* neon_video wait hook: between register polls (0) or for delay_us, keep the streams going. */
static void stream_encoder_yield(void *context, uint32_t delay_us) {
    (void)context;
    const uint64_t end = fx1_mtime() + (uint64_t)delay_us * (FX1_MTIME_HZ / 1000000U);
    do {
        stream_service();
    } while (fx1_mtime() < end);
}

/* One capture at a time, into a free slot, at most CONFIG_CAM_STREAM_FPS, and only while no captured
 * frame waits (the encoder takes the newest one). */
static void stream_capture_service(void) {
    if (capture_slot != STREAM_NO_SLOT) {
        cam_status_t error = CAM_OK;
        const int progress = cam_poll(&error);
        if (progress == 0) {
            return;
        }
        if (progress > 0) {
            slot_state[capture_slot] = SLOT_CAPTURED;
            slot_timestamp[capture_slot] = stream_clock_90k();
            ++counters.captured;
            capture_errors = 0U;
        } else {
            slot_state[capture_slot] = SLOT_FREE;
            capture_failure = error;
            ++capture_errors;
        }
        capture_slot = STREAM_NO_SLOT;
    }
    uint32_t free_slot = STREAM_NO_SLOT;
    for (uint32_t slot = 0U; slot < STREAM_SLOTS; ++slot) {
        if (slot_state[slot] == SLOT_CAPTURED) {
            return;
        }
        if (slot_state[slot] == SLOT_FREE && free_slot == STREAM_NO_SLOT) {
            free_slot = slot;
        }
    }
    const uint64_t now = fx1_mtime();
    if (free_slot == STREAM_NO_SLOT || now < next_capture) {
        return;
    }
    next_capture += capture_period;
    if (next_capture < now) {
        next_capture = now;
    }
    if (cam_arm(stream_slot_base(free_slot)) == CAM_OK) {
        slot_state[free_slot] = SLOT_CAPTURING;
        capture_slot = free_slot;
    } else {
        capture_failure = CAM_E_RECOVERY;
        ++capture_errors;
    }
}

/* Tickets of finished jobs: the NAL area and the raw slot are free once the MAC read their last packet. */
static void stream_track_jobs(uint32_t retired) {
    neon_rtp_stream_status_t status;
    (void)neon_rtp_stream_get_status(h264_stream, &status);
    if (h264_job_area != STREAM_NO_SLOT && status.busy == 0U) {
        nal_ticket[h264_job_area] = status.last_ticket;
        nal_sealed[h264_job_area] = 1U;
        h264_job_area = STREAM_NO_SLOT;
    }
    for (uint32_t area = 0U; area < STREAM_NAL_AREAS; ++area) {
        if (nal_pending[area] != 0U && nal_sealed[area] != 0U && neon_eth_tx_ticket_done(retired, nal_ticket[area])) {
            nal_pending[area] = 0U;
            nal_sealed[area] = 0U;
        }
    }
    if (raw_slot != STREAM_NO_SLOT) {
        (void)neon_rtp_stream_get_status(raw_stream, &status);
        if (raw_sealed == 0U && status.busy == 0U) {
            raw_ticket = status.last_ticket;
            raw_sealed = 1U;
        }
        if (raw_sealed != 0U && neon_eth_tx_ticket_done(retired, raw_ticket)) {
            slot_state[raw_slot] = SLOT_FREE;
            raw_slot = STREAM_NO_SLOT;
            raw_sealed = 0U;
        }
    }
}

/* The encoder may overwrite a NAL area only after the MAC read the last packet sent from it. */
static int stream_wait_nal_area(uint32_t area) {
    const uint32_t start = sys_now();
    while (nal_pending[area] != 0U) {
        if (sys_now() - start >= STREAM_STEP_TIMEOUT_MS) {
            return 0;
        }
        stream_service();
    }
    return 1;
}

/* Pad, encode, split, queue the access unit, maybe hand the slot to the raw stream. Returns 0 or -1. */
static int stream_encode(uint32_t slot) {
    const uint32_t base = stream_slot_base(slot);
    slot_state[slot] = SLOT_WORK;
    uint64_t t0 = fx1_mtime();
    cam_pad(base, stream_pad_hook);
    uint64_t t1 = fx1_mtime();
    counters.pad_ticks += t1 - t0;

    const uint32_t area = counters.encoded % STREAM_NAL_AREAS;
    if (!stream_wait_nal_area(area)) {
        stream_log("NAL area still with the MAC (TX stalled)");
        slot_state[slot] = SLOT_FREE;
        return -1;
    }
    neon_video_enc_frame_order_t order;
    if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
        /* sequence complete (or failed): a new one starts with SPS, PPS and an IDR picture */
        (void)neon_video_enc_start(&encoder);
        if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
            slot_state[slot] = SLOT_FREE;
            return -1;
        }
    }
    const uint32_t nal = FX1_FPGA_H264_NAL_BASE + area * STREAM_NAL_AREA_BYTES;
    neon_video_enc_frame_info_t frame;
    t0 = fx1_mtime();
    const neon_status_t encoded = neon_video_enc_encode_frame(&encoder, base, nal, STREAM_NAL_AREA_BYTES, &frame);
    t1 = fx1_mtime();
    counters.encode_ticks += t1 - t0;
    if (encoded != NEON_OK) {
        ++counters.encode_errors;
        stream_log_value("encode failed, neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
        slot_state[slot] = SLOT_FREE;
        (void)neon_video_enc_start(&encoder); /* WA2 reset, new sequence */
        return counters.encode_errors > 3U ? -1 : 0;
    }
    ++counters.encoded;
    counters.h264_bytes += frame.size_bytes;

    /* Encoder chunk -> NAL units in place; SPS/PPS again before an IDR picture that lacks them. */
    const char type = frame.order.frame_type == NEON_VIDEO_FRAME_TYPE_I   ? 'I'
                      : frame.order.frame_type == NEON_VIDEO_FRAME_TYPE_B ? 'B'
                                                                          : 'P';
    h264enc_split_unit_t parts[H264ENC_SPLIT_MAX_UNITS];
    const uint32_t part_count =
        h264enc_split_chunk(&splitter, nal, frame.size_bytes, type, frame.order.encode_index == 0U, parts);
    neon_rtp_nal_t units[STREAM_UNITS_MAX];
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
            memset(&units[count], 0, sizeof(units[0]) * 2U);
            units[count].data = sps; /* small: copied into the packet header */
            units[count++].size_bytes = sps_bytes;
            units[count].data = pps;
            units[count++].size_bytes = pps_bytes;
            has_ps = 1U;
            ++counters.ps_resent;
        }
        if (parts[i].type == 5U) {
            ++counters.idr;
        }
        neon_rtp_nal_t *unit = &units[count++];
        memset(unit, 0, sizeof(*unit));
        memcpy(unit->prefix, parts[i].prefix, parts[i].prefix_len);
        unit->prefix_bytes = parts[i].prefix_len;
        unit->data = (const uint8_t *)(uintptr_t)parts[i].addr;
        unit->size_bytes = parts[i].len;
    }
    const uint32_t timestamp = slot_timestamp[slot];
    /* One access unit at a time: the previous one is normally gone long before. */
    const uint32_t start = sys_now();
    neon_rtp_stream_status_t status;
    (void)neon_rtp_stream_get_status(h264_stream, &status);
    while (status.busy != 0U && sys_now() - start < STREAM_STEP_TIMEOUT_MS) {
        stream_service();
        (void)neon_rtp_stream_get_status(h264_stream, &status);
    }
    uint32_t retired = 0U;
    if (neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
        stream_track_jobs(retired); /* record the finished job's ticket before a new job starts */
    }
    if (count != 0U && neon_rtp_stream_send_h264(h264_stream, units, count, timestamp) == NEON_OK) {
        nal_pending[area] = 1U;
        nal_sealed[area] = 0U;
        h264_job_area = area;
        counters.h264_units += count;
    }

    /* Raw stream: the same coded frame (Y, U, V planes, 1920 bytes per line) whenever it is idle. */
    slot_state[slot] = SLOT_FREE;
    if (CONFIG_CAM_STREAM_RAW_KBPS != 0 && raw_slot == STREAM_NO_SLOT) {
        const uint64_t now = fx1_mtime();
        (void)neon_rtp_stream_get_status(raw_stream, &status);
#if CONFIG_CAM_STREAM_RAW_INTERVAL_MS != 0
        const int interval_over = counters.raw_frames == 0U ||
                                  now - raw_last >= (uint64_t)CONFIG_CAM_STREAM_RAW_INTERVAL_MS * (FX1_MTIME_HZ / 1000U);
#else
        const int interval_over = 1;
#endif
        if (status.busy == 0U && interval_over) {
            const neon_rtp_raw_frame_t raw = {(const uint8_t *)(uintptr_t)base, CAM_WIDTH,
                                              CAM_CODED_HEIGHT * 3U / 2U, CAM_WIDTH, 1U, 1U};
            if (neon_rtp_stream_send_raw(raw_stream, &raw, timestamp) == NEON_OK) {
                slot_state[slot] = SLOT_RAW;
                raw_slot = slot;
                raw_sealed = 0U;
                raw_last = now;
                ++counters.raw_frames;
            }
        }
    }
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

/* One line per second: rates, timings and the counters that show trouble. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static uint64_t previous_h264_payload;
    static uint64_t previous_raw_payload;
    neon_rtp_stream_stats_t h264_stats;
    neon_rtp_stream_stats_t raw_stats;
    cam_stats_t cam;
    (void)neon_rtp_stream_get_stats(h264_stream, &h264_stats);
    (void)neon_rtp_stream_get_stats(raw_stream, &raw_stats);
    cam_get_stats(&cam);
    const uint32_t encoded = counters.encoded - previous.encoded;
    fx1_puts("[NET_CAM_STREAM] STAT");
    stream_put_field("t_s", seconds);
    stream_put_field("captured", counters.captured);
    stream_put_field("encoded", counters.encoded);
    stream_put_field("fps", encoded);
    stream_put_field("pad_ms", encoded != 0U ? stream_ms(counters.pad_ticks - previous.pad_ticks) / encoded : 0U);
    stream_put_field("enc_ms",
                     encoded != 0U ? stream_ms(counters.encode_ticks - previous.encode_ticks) / encoded : 0U);
    stream_put_field("h264_kbps", (uint32_t)((h264_stats.payload_bytes_sent - previous_h264_payload) * 8U / 1000U));
    stream_put_field("idr", counters.idr);
    stream_put_field("raw_frames", counters.raw_frames);
    stream_put_field("raw_kbps", (uint32_t)((raw_stats.payload_bytes_sent - previous_raw_payload) * 8U / 1000U));
    stream_put_field("pkts", h264_stats.packets_sent + raw_stats.packets_sent);
    stream_put_field("unrouted", h264_stats.jobs_unrouted + raw_stats.jobs_unrouted);
    stream_put_field("aborted", h264_stats.jobs_aborted + raw_stats.jobs_aborted);
    stream_put_field("ring_full", h264_stats.tx_ring_full + raw_stats.tx_ring_full);
    stream_put_field("isp_err", cam.errors);
    stream_put_field("isp_stream_err", cam.stream_errors);
    stream_put_field("enc_err", counters.encode_errors);
    stream_put_field("wa1_repaired", splitter.repaired);
    stream_put_field("wa1_bad", splitter.bad + splitter.odd_tail);
    fx1_putc('\n');
    previous = counters;
    previous_h264_payload = h264_stats.payload_bytes_sent;
    previous_raw_payload = raw_stats.payload_bytes_sent;
}

/* Let queued packets go out and stop arming captures. */
static void stream_drain(void) {
    capture_period = UINT64_MAX / 2U;
    next_capture = UINT64_MAX / 2U;
    const uint32_t start = sys_now();
    while (sys_now() - start < STREAM_DRAIN_MS) {
        stream_service();
        neon_rtp_stream_status_t h264_status;
        neon_rtp_stream_status_t raw_status;
        (void)neon_rtp_stream_get_status(h264_stream, &h264_status);
        (void)neon_rtp_stream_get_status(raw_stream, &raw_status);
        if (h264_status.busy == 0U && raw_status.busy == 0U && capture_slot == STREAM_NO_SLOT &&
            raw_slot == STREAM_NO_SLOT && nal_pending[0] == 0U && nal_pending[1] == 0U) {
            break;
        }
    }
    (void)neon_rtp_stream_abort(h264_stream);
    (void)neon_rtp_stream_abort(raw_stream);
}
