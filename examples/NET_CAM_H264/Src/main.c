/**
 * @file    main.c
 * @brief   NET_CAM_H264: live camera to one H.264 RTP/UDP stream on the FX1 FPGA camera image, bare metal.
 * @details IMX274 -> Xilinx CSI-2 RX -> FOX ISP CH0 (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART, I420 1920x1080,
 *          examples/NET_CAM_STREAM/Src/cam_isp.c) -> frame buffers in DDR4 -> pad to 1920x1088 (cam_pad.c) ->
 *          SISLAB encoder through neon_video (cropped to 1080 by the SPS) -> RTP RFC 6184 on
 *          CONFIG_CAM_STREAM_H264_PORT. The encoder's output is split into NAL units in place (h264enc_split,
 *          WA1 repair) and sent without a copy; SPS/PPS go again before every IDR. The raw I420 stream is the
 *          separate example NET_CAM_STREAM.
 *          One main loop owns everything (no interrupt on this image), as a two-stage pipeline: while the
 *          encoder works on frame n (polled through the neon_video yield hook), the CPU pads frame n + 1 a
 *          slice at a time (cam_pad_step); every wait runs stream_service(): lwIP poll, ARP, the packetizer,
 *          the ISP owner, NAL area release by TX ticket. Stops on a UART key or after CONFIG_CAM_STREAM_SECONDS; returns to the resident
 *          firmware's prompt ("FX1 APP EXIT").
 *          DDR4 (fx1/fx1_platform_fpga_camera.h): reference frames 0x80000000, NAL areas 0x81000000 (two of
 *          8 MiB), frame buffers 0x90000000 (4 MiB each), MAC rings and RTP headers 0xA0000000.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "cam_isp.h"
#include "cam_log.h"
#include "cam_pad.h"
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
#error "NET_CAM_H264 runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)"
#endif
#if !defined(CONFIG_NEON_MDF_NET_NO_SYS)
#error "NET_CAM_H264 is bare metal (CONFIG_NEON_MDF_NET_NO_SYS): the camera image has no interrupts"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define STREAM_NO_AREA 0xFFFFFFFFUL
#define STREAM_NAL_AREAS 2U
#define STREAM_NAL_AREA_BYTES (FX1_FPGA_H264_NAL_SIZE / STREAM_NAL_AREAS)
#define STREAM_PUMP_PACKETS 16U
#define STREAM_RESOLVE_MS 100U
#define STREAM_ARP_WAIT_MS 3000U
#define STREAM_DRAIN_MS 3000U
#define STREAM_REPORT_MS 1000U
#define STREAM_FAIL_BASE 0x10U
#define STREAM_RTP_CLOCK_HZ 90000U
#define STREAM_PS_MAX NEON_RTP_STREAM_COPY_MAX_BYTES
#define STREAM_UNITS_MAX (H264ENC_SPLIT_MAX_UNITS + 2U)
#define STREAM_STEP_TIMEOUT_MS 10000U
/** Encoder clock on the camera image (profile live-fox-isp-h264-eth-190mhz): converts PERF_CYCLES to time. */
#define STREAM_H264_CLOCK_KHZ 190000U

_Static_assert(STREAM_UNITS_MAX <= NEON_RTP_H264_UNITS_MAX, "NAL units of one access unit");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef struct {
    uint32_t captured;
    uint32_t encoded;
    uint32_t encode_errors;
    uint32_t h264_units;
    uint32_t idr;
    uint32_t ps_resent;
    uint64_t pad_ticks;        /**< padding while the encoder is idle */
    uint64_t pad_hidden_ticks; /**< padding inside the encoder's waits */
    uint64_t encode_ticks;
    uint64_t encode_cycles;      /**< encoder PERF_CYCLES (active), frames with valid counters */
    uint64_t encode_wait_cycles; /**< encoder PERF_MEM_WAIT (AXI wait) */
    uint32_t perf_frames;
    uint64_t split_ticks;     /**< NAL split and unit list */
    uint64_t send_wait_ticks; /**< waiting for the previous access unit to leave */
    uint64_t nal_wait_ticks;  /**< waiting for a NAL area */
    uint32_t h264_bytes;
} stream_counters_t;

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_eth_handle_t *eth;
static struct netif *stream_netif;
static neon_rtp_stream_t *h264_stream;
static neon_video_enc_handle_t encoder;
static h264enc_split_t splitter;
static stream_counters_t counters;

static uint64_t next_encode;
static uint64_t encode_period;

static uint32_t pad_slot = STREAM_NO_AREA; /**< frame being padded (or padded, waiting for the encoder) */
static uint32_t pad_base;
static uint32_t pad_timestamp;
static uint32_t pad_ready;
static uint32_t run_3a; /**< run the 3A worker at the encoder's first wait (cam_3a_gate) */

static uint32_t nal_ticket[STREAM_NAL_AREAS];
static uint32_t nal_sealed[STREAM_NAL_AREAS];
static uint32_t nal_pending[STREAM_NAL_AREAS];
static uint32_t h264_job_area = STREAM_NO_AREA;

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
static neon_status_t stream_net_up(void);
static neon_status_t stream_open_rtp(void);
static neon_status_t stream_open_encoder(void);
static void stream_service(void);
static void stream_take_next(void);
static void stream_pad_work(uint64_t *ticks);
static void stream_encoder_yield(void *context, uint32_t delay_us);
static void stream_track_jobs(uint32_t retired);
static int stream_wait_nal_area(uint32_t area);
static int stream_encode(uint32_t slot, uint32_t base, uint32_t timestamp);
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
    stream_log("NET_CAM_H264 start, " FX1_PLATFORM_NAME ", bare metal (polled)");
    stream_log("camera -> FOX ISP (IQ profile + AEC/AWB of FX1_ISP_FPGA_UART) CH0 I420 1920x1080 -> H.264 RTP "
               "to " CONFIG_CAM_STREAM_DEST_IP "; any UART key stops");
    stream_log_value("H.264 port", CONFIG_CAM_STREAM_H264_PORT);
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
    cam_3a_gate(true); /* 3A runs alongside the encoder (stream_encoder_yield) */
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
    encode_period = (uint64_t)FX1_MTIME_HZ / CONFIG_CAM_STREAM_FPS;
    next_encode = fx1_mtime();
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
        cam_get_stats(&cam);
        if (cam.fault != 0U) {
            stream_log_value("ISP fault", cam.fault);
            cam_dump();
            result = (int)STREAM_FAIL_BASE + 5;
            break;
        }
        stream_take_next();
        stream_pad_work(&counters.pad_ticks);
        if (pad_ready != 0U) {
            const uint32_t slot = pad_slot;
            pad_slot = STREAM_NO_AREA; /* the next frame may be taken (and padded) during this encode */
            pad_ready = 0U;
            if (stream_encode(slot, pad_base, pad_timestamp) != 0) {
                result = (int)STREAM_FAIL_BASE + 6;
            }
        }
        if (result != 0) {
            break;
        }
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
    (void)neon_video_enc_stop(&encoder);
    (void)neon_video_enc_deinit(&encoder);
    cam_close();
    stream_report(seconds);
    (void)neon_rtp_stream_close(h264_stream);
    (void)neon_net_stop(net);
    (void)neon_net_deinit(net);
    stream_log_value("SUMMARY frames encoded", counters.encoded);
    stream_log_value("SUMMARY exit", (uint32_t)result);
    return result;
}

static void stream_log(const char *text) {
    cam_log_flush(); /* keep the order of queued status lines and direct messages */
    fx1_puts("[NET_CAM_H264] ");
    fx1_puts(text);
    fx1_putc('\n');
}

static void stream_log_value(const char *text, uint32_t value) {
    cam_log_flush();
    fx1_puts("[NET_CAM_H264] ");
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
    config.destination_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.source_port = (uint16_t)CONFIG_CAM_STREAM_H264_PORT;
    config.ssrc = 0x46583148UL; /* "FX1H" */
    config.max_rate_kbps = 0U;  /* as fast as the ring drains */
    const neon_status_t status = neon_rtp_stream_open(&h264_stream, &config);
    if (status != NEON_OK) {
        return status;
    }
    const uint32_t start = sys_now();
    while (neon_rtp_stream_resolve(h264_stream, stream_netif, sys_now()) != NEON_OK &&
           sys_now() - start < STREAM_ARP_WAIT_MS) {
        (void)neon_net_poll(net);
    }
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
    config.height = CAM_ENC_HEIGHT;
    config.crop_bottom = CAM_ENC_CROP_BOTTOM;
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

/* Everything that must keep moving while the loop waits: lwIP, ARP, the packetizer, the ISP owner. */
static void stream_service(void) {
    const uint32_t now_ms = sys_now();
    if (now_ms != last_poll_ms) {
        last_poll_ms = now_ms;
        (void)neon_net_poll(net);
    }
    if (now_ms - last_resolve_ms >= STREAM_RESOLVE_MS) {
        last_resolve_ms = now_ms;
        (void)neon_rtp_stream_resolve(h264_stream, stream_netif, now_ms);
    }
    (void)neon_rtp_stream_pump(h264_stream, eth, STREAM_PUMP_PACKETS, NULL);
    uint32_t retired = 0U;
    if (neon_eth_get_tx_retired(eth, &retired) == NEON_OK) {
        stream_track_jobs(retired);
    }
    cam_service();
    cam_log_drain();
}

/* Newest ISP frame into the pad stage when it is free and the encode rate allows (capture time = RTP time). */
static void stream_take_next(void) {
    uint32_t slot = 0U;
    uint32_t base = 0U;
    if (pad_slot != STREAM_NO_AREA || fx1_mtime() < next_encode || !cam_take(&slot, &base)) {
        return;
    }
    next_encode += encode_period;
    if (next_encode < fx1_mtime()) {
        next_encode = fx1_mtime();
    }
    ++counters.captured;
    pad_slot = slot;
    pad_base = base;
    pad_timestamp = stream_clock_90k();
    pad_ready = 0U;
    cam_pad_start(base);
}

/* One slice of padding for the frame in the pad stage, timed into *ticks. */
static void stream_pad_work(uint64_t *ticks) {
    if (pad_slot == STREAM_NO_AREA || pad_ready != 0U) {
        return;
    }
    const uint64_t start = fx1_mtime();
    pad_ready = (uint32_t)cam_pad_step(CAM_PAD_SLICE_BYTES);
    *ticks += fx1_mtime() - start;
}

/* neon_video wait hook: between register polls (0) or for delay_us, keep the stream going and pad the next
 * frame meanwhile. */
static void stream_encoder_yield(void *context, uint32_t delay_us) {
    (void)context;
    const uint64_t end = fx1_mtime() + (uint64_t)delay_us * (FX1_MTIME_HZ / 1000000U);
    if (run_3a != 0U) {
        run_3a = 0U; /* the encoder just started: the 3A run overlaps its work */
        cam_3a_run();
    }
    do {
        stream_service();
        stream_take_next();
        stream_pad_work(&counters.pad_hidden_ticks);
    } while (fx1_mtime() < end);
}

/* Ticket of the finished job: a NAL area is free once the MAC read its last packet. */
static void stream_track_jobs(uint32_t retired) {
    neon_rtp_stream_status_t status;
    (void)neon_rtp_stream_get_status(h264_stream, &status);
    if (h264_job_area != STREAM_NO_AREA && status.busy == 0U) {
        nal_ticket[h264_job_area] = status.last_ticket;
        nal_sealed[h264_job_area] = 1U;
        h264_job_area = STREAM_NO_AREA;
    }
    for (uint32_t area = 0U; area < STREAM_NAL_AREAS; ++area) {
        if (nal_pending[area] != 0U && nal_sealed[area] != 0U && neon_eth_tx_ticket_done(retired, nal_ticket[area])) {
            nal_pending[area] = 0U;
            nal_sealed[area] = 0U;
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

/* Encode a padded frame, give its buffer back, split, queue the access unit. Returns 0 or -1. */
static int stream_encode(uint32_t slot, uint32_t base, uint32_t timestamp) {
    const uint32_t area = counters.encoded % STREAM_NAL_AREAS;
    const uint64_t wait_start = fx1_mtime();
    const int area_free = stream_wait_nal_area(area);
    counters.nal_wait_ticks += fx1_mtime() - wait_start;
    if (!area_free) {
        stream_log("NAL area still with the MAC (TX stalled)");
        cam_release(slot);
        return -1;
    }
    neon_video_enc_frame_order_t order;
    if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
        /* sequence complete (or failed): a new one starts with SPS, PPS and an IDR picture */
        (void)neon_video_enc_start(&encoder);
        if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
            cam_release(slot);
            return -1;
        }
    }
    const uint32_t nal = FX1_FPGA_H264_NAL_BASE + area * STREAM_NAL_AREA_BYTES;
    neon_video_enc_frame_info_t frame;
    run_3a = 1U;
    const uint64_t t0 = fx1_mtime();
    const neon_status_t encoded = neon_video_enc_encode_frame(&encoder, base, nal, STREAM_NAL_AREA_BYTES, &frame);
    counters.encode_ticks += fx1_mtime() - t0;
    run_3a = 0U;
    cam_release(slot); /* the encoder has read the frame; the bitstream is in the NAL area */
    if (encoded != NEON_OK) {
        ++counters.encode_errors;
        stream_log_value("encode failed, neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
        (void)neon_video_enc_start(&encoder); /* WA2 reset, new sequence */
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
    counters.split_ticks += fx1_mtime() - split_start;
    /* One access unit at a time: the previous one is normally gone long before. */
    const uint64_t send_start = fx1_mtime();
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
    counters.send_wait_ticks += fx1_mtime() - send_start;
    if (count != 0U && neon_rtp_stream_send_h264(h264_stream, units, count, timestamp) == NEON_OK) {
        nal_pending[area] = 1U;
        nal_sealed[area] = 0U;
        h264_job_area = area;
        counters.h264_units += count;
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

/* One line per report: rates over the real time since the previous line, timings, trouble counters. */
static void stream_report(uint32_t seconds) {
    static stream_counters_t previous;
    static uint64_t previous_payload;
    static uint64_t previous_time;
    static uint32_t previous_service_ms;
    static uint32_t previous_worker_ms;
    neon_rtp_stream_stats_t stats;
    neon_eth_stats_t eth_stats;
    cam_stats_t cam;
    (void)neon_rtp_stream_get_stats(h264_stream, &stats);
    memset(&eth_stats, 0, sizeof(eth_stats));
    (void)neon_eth_get_stats(eth, &eth_stats);
    cam_get_stats(&cam);
    const uint64_t now = fx1_mtime();
    uint32_t elapsed_ms = previous_time != 0U ? stream_ms(now - previous_time) : seconds * 1000U;
    if (elapsed_ms == 0U) {
        elapsed_ms = 1U;
    }
    const uint32_t encoded = counters.encoded - previous.encoded;
    cam_log_puts("[NET_CAM_H264] STAT");
    stream_put_field("t_s", seconds);
    stream_put_field("captured", counters.captured);
    stream_put_field("encoded", counters.encoded);
    stream_put_field("fps_x10", encoded * 10000U / elapsed_ms);
    stream_put_field("pad_ms", encoded != 0U ? stream_ms(counters.pad_ticks - previous.pad_ticks) / encoded : 0U);
    stream_put_field("pad_hidden_ms",
                     encoded != 0U ? stream_ms(counters.pad_hidden_ticks - previous.pad_hidden_ticks) / encoded : 0U);
    stream_put_field("enc_ms", encoded != 0U ? stream_ms(counters.encode_ticks - previous.encode_ticks) / encoded : 0U);
    const uint32_t perf = counters.perf_frames - previous.perf_frames;
    const uint64_t cycles = counters.encode_cycles - previous.encode_cycles;
    stream_put_field("enc_hw_ms", perf != 0U ? (uint32_t)(cycles / perf / STREAM_H264_CLOCK_KHZ) : 0U);
    stream_put_field(
        "enc_memwait_pct",
        cycles != 0U ? (uint32_t)((counters.encode_wait_cycles - previous.encode_wait_cycles) * 100U / cycles) : 0U);
    stream_put_field("split_ms", encoded != 0U ? stream_ms(counters.split_ticks - previous.split_ticks) / encoded : 0U);
    stream_put_field("send_wait_ms",
                     encoded != 0U ? stream_ms(counters.send_wait_ticks - previous.send_wait_ticks) / encoded : 0U);
    stream_put_field("nal_wait_ms",
                     encoded != 0U ? stream_ms(counters.nal_wait_ticks - previous.nal_wait_ticks) / encoded : 0U);
    stream_put_field("frame_ms", encoded != 0U ? elapsed_ms / encoded : 0U);
    stream_put_field("isp_ms", cam.service_ms - previous_service_ms);
    stream_put_field("isp_3a_ms", cam.worker_ms - previous_worker_ms);
    stream_put_field("h264_kbps", (uint32_t)((stats.payload_bytes_sent - previous_payload) * 8U / elapsed_ms));
    stream_put_field("idr", counters.idr);
    stream_put_field("pkts", stats.packets_sent);
    stream_put_field("mac_tx", eth_stats.mac_tx_frames);
    stream_put_field("tx_err", eth_stats.tx_errors);
    stream_put_field("mac_rx", eth_stats.mac_rx_frames);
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
    stream_put_field("enc_err", counters.encode_errors);
    stream_put_field("wa1_repaired", splitter.repaired);
    stream_put_field("wa1_bad", splitter.bad + splitter.odd_tail);
    stream_put_field("log_drop", cam_log_dropped());
    cam_log_puts("\n");
    previous = counters;
    previous_payload = stats.payload_bytes_sent;
    previous_service_ms = cam.service_ms;
    previous_worker_ms = cam.worker_ms;
    previous_time = now;
}

/* Let queued packets go out and stop encoding. */
static void stream_drain(void) {
    next_encode = UINT64_MAX / 2U;
    if (pad_slot != STREAM_NO_AREA) {
        cam_release(pad_slot);
        pad_slot = STREAM_NO_AREA;
    }
    const uint32_t start = sys_now();
    while (sys_now() - start < STREAM_DRAIN_MS) {
        stream_service();
        neon_rtp_stream_status_t status;
        (void)neon_rtp_stream_get_status(h264_stream, &status);
        if (status.busy == 0U && nal_pending[0] == 0U && nal_pending[1] == 0U) {
            break;
        }
    }
    (void)neon_rtp_stream_abort(h264_stream);
}
