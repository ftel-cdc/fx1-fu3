/**
 * @file    main.c
 * @brief   NET_WEBRTC_WHIP: publish an H.264 test pattern to MediaMTX over WebRTC (WHIP), FX1 FPGA camera Profile 1.
 * @details FreeRTOS. One task: static IPv4 (neon_net), WHIP session (neon_webrtc: libpeer ICE + DTLS-SRTP, SRTP
 *          AEAD_AES_128_GCM on the AES-GCM engine), then CONFIG_NET_WEBRTC_FPS frames per second: the CPU draws
 *          a test pattern (colour bars, a moving white box, a frame-counter bar) into one I420 frame in the DDR4,
 *          the SISLAB H.264 encoder codes it (neon_video, I P I P), h264enc_split repairs the NAL boundaries (WA1)
 *          and the access unit (SPS/PPS before every IDR picture) goes to neon_webrtc_send_video(). Every 5 s a
 *          status line: frames, bytes, SRTP packets, SRTCP received, keyframe requests, AES-GCM engine calls.
 *          After CONFIG_NET_WEBRTC_SECONDS (or a console key) the WHIP session is deleted and the verdict goes
 *          back to the resident firmware ("FX1 APP EXIT"). Watch it at http://<mediamtx>:8889/<path>.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "fx1_fw.h"
#include "h264enc_split.h"
#include "neon_freertos_fx1.h"
#include "neon_net.h"
#include "neon_tls_hw.h"
#include "neon_webrtc.h"
#include "sdkconfig.h"
#include "video/neon_video.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define WHIP_TASK_STACK_WORDS 4096U
#define WHIP_TASK_PRIORITY 2U
#define WHIP_FAIL_BASE 0xC300
#define WHIP_STEP_TIMEOUT_MS 20000U
#define WHIP_WIDTH ((uint32_t)CONFIG_NET_WEBRTC_WIDTH)
#define WHIP_HEIGHT ((uint32_t)CONFIG_NET_WEBRTC_HEIGHT)
#define WHIP_FPS ((uint32_t)CONFIG_NET_WEBRTC_FPS)
#define WHIP_Y_BYTES (WHIP_WIDTH * WHIP_HEIGHT)
#define WHIP_C_BYTES (WHIP_Y_BYTES / 4U)
/* DDR4 map of the camera image (fx1_platform_fpga_camera.h): frame at the ISP frame-buffer area, encoder
 * reference and NAL output areas. */
#define WHIP_FRAME_ADDR FX1_FPGA_FRAME_BUF_BASE
#define WHIP_NAL_ADDR FX1_FPGA_H264_NAL_BASE
#define WHIP_NAL_BYTES 0x00400000UL
#define WHIP_AU_MAX_BYTES (256U * 1024U)
#define WHIP_PS_MAX 64U
#define WHIP_BOX 64U
#define WHIP_REPORT_MS 5000U

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static neon_net_handle_t *net;
static neon_video_enc_handle_t encoder;
static h264enc_split_t splitter;
static uint8_t access_unit[WHIP_AU_MAX_BYTES] __attribute__((aligned(4)));
static uint8_t sps[WHIP_PS_MAX];
static uint8_t pps[WHIP_PS_MAX];
static uint32_t sps_bytes;
static uint32_t pps_bytes;
static uint32_t idr_pictures;
static uint32_t encode_errors;

/* BT.601 limited-range Y, U, V of white, yellow, cyan, green, magenta, red, blue, black. */
static const uint8_t bar_y[8] = {235U, 210U, 170U, 145U, 106U, 81U, 41U, 16U};
static const uint8_t bar_u[8] = {128U, 16U, 166U, 54U, 202U, 90U, 240U, 128U};
static const uint8_t bar_v[8] = {128U, 146U, 16U, 34U, 222U, 240U, 110U, 128U};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static void whip_task(void *argument);
static int whip_run(void);
static void whip_log(const char *text);
static void whip_log_value(const char *text, uint32_t value);
static int whip_parse_ip(const char *text, uint8_t out[4]);
static neon_status_t whip_bring_up(void);
static neon_status_t whip_open_encoder(void);
static void whip_draw_bars(void);
static void whip_draw_frame(uint32_t frame);
static int whip_encode_and_send(neon_webrtc_t *session);
static uint32_t whip_append(uint32_t offset, const uint8_t *data, uint32_t size);
static void whip_report(neon_webrtc_t *session, uint32_t seconds);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/**
 * @brief FreeRTOS: start the scheduler with the example's task (neon_net starts the tcpip thread).
 * @return Only when the scheduler could not start.
 */
int main(void) {
    NEON_FX1_FreeRTOS_Init();
    if (xTaskCreate(whip_task, "whip", WHIP_TASK_STACK_WORDS, NULL, WHIP_TASK_PRIORITY, NULL) != pdPASS) {
        return WHIP_FAIL_BASE;
    }
    vTaskStartScheduler();
    return WHIP_FAIL_BASE;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void whip_task(void *argument) {
    (void)argument;
    fx1_exit(whip_run());
}

static int whip_run(void) {
    whip_log("NET_WEBRTC_WHIP start: H.264 test pattern -> WHIP " CONFIG_NET_WEBRTC_WHIP_URL);
    whip_log_value("video width", WHIP_WIDTH);
    whip_log_value("video height", WHIP_HEIGHT);
    whip_log_value("video fps", WHIP_FPS);
    neon_status_t net_status = neon_net_init(&net, NEON_NET0);
    if (net_status == NEON_OK) {
        net_status = whip_bring_up();
    }
    if (net_status != NEON_OK) {
        whip_log_value("network did not come up, status", (uint32_t)net_status);
        return WHIP_FAIL_BASE + 1;
    }
    whip_log("network up " CONFIG_NET_WEBRTC_STATIC_IP);
    if (whip_open_encoder() != NEON_OK) {
        whip_log("H.264 encoder did not start");
        return WHIP_FAIL_BASE + 2;
    }
    whip_draw_bars();

    neon_tls_hw_reset_stats();
    neon_webrtc_config_t config;
    memset(&config, 0, sizeof(config));
    config.whip_url = CONFIG_NET_WEBRTC_WHIP_URL;
    config.bearer_token = CONFIG_NET_WEBRTC_WHIP_TOKEN;
    config.video_fps = WHIP_FPS;
    neon_webrtc_t *session = NULL;
    const uint64_t t0 = fx1_mtime();
    neon_status_t status = neon_webrtc_whip_start(&session, &config);
    neon_webrtc_stats_t stats;
    neon_webrtc_get_stats(session, &stats);
    whip_log_value("WHIP POST status", stats.http_status);
    if (status != NEON_OK) {
        whip_log_value("WHIP start failed", (uint32_t)status);
        return WHIP_FAIL_BASE + 3;
    }
    whip_log_value("offer/answer ms", (uint32_t)((fx1_mtime() - t0) / (FX1_MTIME_HZ / 1000U)));
    status = neon_webrtc_wait_connected(session, CONFIG_NET_WEBRTC_CONNECT_TIMEOUT_MS);
    neon_webrtc_get_stats(session, &stats);
    if (status != NEON_OK) {
        whip_log_value("ICE/DTLS-SRTP not connected, status", (uint32_t)status);
        (void)neon_webrtc_stop(session);
        return WHIP_FAIL_BASE + 4;
    }
    whip_log_value("CONNECTED (ICE + DTLS-SRTP AEAD_AES_128_GCM) after ms", stats.connect_ms);

    const TickType_t period = pdMS_TO_TICKS(1000U / WHIP_FPS);
    TickType_t next = xTaskGetTickCount();
    const TickType_t start = next;
    TickType_t report = next + pdMS_TO_TICKS(WHIP_REPORT_MS);
    uint32_t frame = 0U;
    int result = 0;
    for (;;) {
        whip_draw_frame(frame++);
        if (whip_encode_and_send(session) != 0) {
            result = WHIP_FAIL_BASE + 5;
            break;
        }
        const TickType_t now = xTaskGetTickCount();
        if ((int32_t)(now - report) >= 0) {
            whip_report(session, (now - start) / configTICK_RATE_HZ);
            report += pdMS_TO_TICKS(WHIP_REPORT_MS);
        }
        neon_webrtc_get_stats(session, &stats);
        if (stats.state != NEON_WEBRTC_STATE_CONNECTED) {
            whip_log("peer connection lost");
            result = WHIP_FAIL_BASE + 6;
            break;
        }
        if ((CONFIG_NET_WEBRTC_SECONDS != 0 && (now - start) >= pdMS_TO_TICKS(CONFIG_NET_WEBRTC_SECONDS * 1000U)) ||
            fx1_getc() >= 0) {
            break;
        }
        if ((int32_t)(next + period - xTaskGetTickCount()) > 0) {
            vTaskDelayUntil(&next, period); /* next += period, sleeps until then */
        } else {
            next = xTaskGetTickCount(); /* behind: no catch-up burst */
        }
    }
    whip_report(session, (xTaskGetTickCount() - start) / configTICK_RATE_HZ);
    neon_webrtc_get_stats(session, &stats);
    const uint32_t sent = stats.frames_sent;
    (void)neon_webrtc_stop(session);
    (void)neon_video_enc_stop(&encoder);
    (void)neon_video_enc_deinit(&encoder);
    neon_tls_hw_stats_t hw;
    neon_tls_hw_get_stats(&hw);
    whip_log_value("SUMMARY frames sent", sent);
    whip_log_value("SUMMARY IDR pictures", idr_pictures);
    whip_log_value("SUMMARY AES-GCM engine encryptions", hw.gcm_encrypt_hw);
    whip_log_value("SUMMARY software GCM calls", hw.gcm_sw);
    whip_log_value("SUMMARY engine errors", hw.hw_errors);
    /* DTLS ECDSA P-256 (own certificate, ServerKeyExchange, the peer's CertificateVerify): on the engine when it takes
     * the digest (PDI profile1_1812 on), else in software. */
    whip_log_value("SUMMARY ECDSA engine signatures", hw.ecdsa_sign_hw);
    whip_log_value("SUMMARY ECDSA software signatures", hw.ecdsa_sign_sw);
    whip_log_value("SUMMARY ECDSA engine verifications", hw.ecdsa_verify_hw);
    whip_log_value("SUMMARY ECDSA software verifications", hw.ecdsa_verify_sw);
    if (result == 0 && (sent == 0U || hw.gcm_encrypt_hw == 0U || hw.hw_errors != 0U)) {
        result = WHIP_FAIL_BASE + 7;
    }
    whip_log(result == 0 ? "NET_WEBRTC_WHIP PASS" : "NET_WEBRTC_WHIP FAIL");
    return result;
}

static void whip_log(const char *text) {
    fx1_puts("[WHIP] ");
    fx1_puts(text);
    fx1_puts("\r\n");
}

static void whip_log_value(const char *text, uint32_t value) {
    fx1_puts("[WHIP] ");
    fx1_puts(text);
    fx1_putc('=');
    fx1_putdec(value);
    fx1_puts("\r\n");
}

static int whip_parse_ip(const char *text, uint8_t out[4]) {
    uint32_t part = 0U;
    uint32_t index = 0U;
    uint32_t digits = 0U;
    for (const char *p = text;; ++p) {
        if (*p >= '0' && *p <= '9') {
            part = part * 10U + (uint32_t)(*p - '0');
            ++digits;
            if (part > 255U) {
                return 0;
            }
        } else if ((*p == '.' || *p == '\0') && digits != 0U && index < 4U) {
            out[index++] = (uint8_t)part;
            part = 0U;
            digits = 0U;
            if (*p == '\0') {
                break;
            }
        } else {
            return 0;
        }
    }
    return index == 4U;
}

static neon_status_t whip_bring_up(void) {
    neon_net_config_t config;
    (void)neon_net_get_default_config(&config);
    memcpy(config.hostname, "fx1-webrtc", sizeof("fx1-webrtc"));
    config.ipv4_mode = NEON_NET_IPV4_STATIC;
    if (!whip_parse_ip(CONFIG_NET_WEBRTC_STATIC_IP, config.ipv4_address) ||
        !whip_parse_ip(CONFIG_NET_WEBRTC_STATIC_NETMASK, config.ipv4_netmask) ||
        !whip_parse_ip(CONFIG_NET_WEBRTC_STATIC_GATEWAY, config.ipv4_gateway)) {
        return NEON_INVALID_PARAM;
    }
    neon_status_t status = neon_net_set_config(net, &config);
    if (status == NEON_OK) {
        status = neon_net_start(net);
    }
    if (status == NEON_OK) {
        status = neon_net_wait_ready(net, WHIP_STEP_TIMEOUT_MS);
    }
    return status;
}

/* SISLAB H.264 (neon_video), polled, I P I P (no B pictures: WebRTC receivers expect none). */
static neon_status_t whip_open_encoder(void) {
    neon_video_enc_config_t config;
    neon_video_enc_get_default_config(&config);
    config.width = WHIP_WIDTH;
    config.height = WHIP_HEIGHT;
    config.crop_bottom = 0U;
    config.frame_rate_fps = WHIP_FPS;
    config.qp = CONFIG_NET_WEBRTC_QP;
    config.gop_m = CONFIG_NET_WEBRTC_GOP;
    config.gop_n = CONFIG_NET_WEBRTC_GOP == 1 ? 1U : 2U;
    config.sequence_frames = NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES;
    config.reference_addr = FX1_FPGA_H264_REF_BASE;
    config.reference_size_bytes = FX1_FPGA_H264_REF_SIZE;
    config.hold_buffer = NULL;
    neon_status_t status = neon_video_enc_init(&encoder, NEON_VIDEO_ENC0);
    if (status == NEON_OK) {
        status = neon_video_enc_set_config(&encoder, &config);
    }
    if (status == NEON_OK) {
        status = neon_video_enc_start(&encoder);
    }
    if (status != NEON_OK) {
        whip_log_value("neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
    }
    h264enc_split_reset(&splitter);
    return status;
}

/* Eight vertical colour bars over the whole frame (uncached DDR4 writes, 32-bit). */
static void whip_draw_bars(void) {
    volatile uint32_t *y = (volatile uint32_t *)(uintptr_t)WHIP_FRAME_ADDR;
    volatile uint32_t *u = (volatile uint32_t *)(uintptr_t)(WHIP_FRAME_ADDR + WHIP_Y_BYTES);
    volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)(WHIP_FRAME_ADDR + WHIP_Y_BYTES + WHIP_C_BYTES);
    for (uint32_t row = 0U; row < WHIP_HEIGHT; ++row) {
        for (uint32_t x = 0U; x < WHIP_WIDTH; x += 4U) {
            const uint32_t bar = x * 8U / WHIP_WIDTH;
            y[(row * WHIP_WIDTH + x) / 4U] = bar_y[bar] * 0x01010101UL;
        }
    }
    for (uint32_t row = 0U; row < WHIP_HEIGHT / 2U; ++row) {
        for (uint32_t x = 0U; x < WHIP_WIDTH / 2U; x += 4U) {
            const uint32_t bar = x * 16U / WHIP_WIDTH;
            u[(row * WHIP_WIDTH / 2U + x) / 4U] = bar_u[bar] * 0x01010101UL;
            v[(row * WHIP_WIDTH / 2U + x) / 4U] = bar_v[bar] * 0x01010101UL;
        }
    }
}

/* Moving box (luma only: restore the bars where it was, draw it where it is) and a frame-counter bar at the
 * bottom (binary, 32 cells). */
static void whip_draw_frame(uint32_t frame) {
    volatile uint8_t *y = (volatile uint8_t *)(uintptr_t)WHIP_FRAME_ADDR;
    const uint32_t span_x = WHIP_WIDTH - WHIP_BOX;
    const uint32_t span_y = WHIP_HEIGHT - WHIP_BOX - 16U;
    const uint32_t step = frame * 8U;
    const uint32_t bx = (step / span_x) % 2U == 0U ? step % span_x : span_x - step % span_x;
    const uint32_t by = ((frame * 4U) / span_y) % 2U == 0U ? (frame * 4U) % span_y : span_y - (frame * 4U) % span_y;
    static uint32_t old_x;
    static uint32_t old_y;
    static uint32_t drawn;
    if (drawn) {
        for (uint32_t row = old_y; row < old_y + WHIP_BOX; ++row) {
            for (uint32_t x = old_x; x < old_x + WHIP_BOX; ++x) {
                y[row * WHIP_WIDTH + x] = bar_y[x * 8U / WHIP_WIDTH];
            }
        }
    }
    for (uint32_t row = by; row < by + WHIP_BOX; ++row) {
        for (uint32_t x = bx; x < bx + WHIP_BOX; ++x) {
            y[row * WHIP_WIDTH + x] = 235U;
        }
    }
    old_x = bx;
    old_y = by;
    drawn = 1U;
    const uint32_t cell = WHIP_WIDTH / 32U;
    for (uint32_t row = WHIP_HEIGHT - 12U; row < WHIP_HEIGHT - 4U; ++row) {
        for (uint32_t bit = 0U; bit < 32U; ++bit) {
            const uint8_t level = ((frame >> (31U - bit)) & 1U) != 0U ? 235U : 16U;
            for (uint32_t x = bit * cell + 1U; x < (bit + 1U) * cell - 1U; ++x) {
                y[row * WHIP_WIDTH + x] = level;
            }
        }
    }
}

static uint32_t whip_append(uint32_t offset, const uint8_t *data, uint32_t size) {
    if (offset + size > sizeof(access_unit)) {
        return offset;
    }
    memcpy(&access_unit[offset], data, size);
    return offset + size;
}

/* Encode the frame, split the chunk (WA1 repair), assemble the Annex-B access unit and send it. */
static int whip_encode_and_send(neon_webrtc_t *session) {
    static const uint8_t start_code[4] = {0U, 0U, 0U, 1U};
    neon_video_enc_frame_order_t order;
    if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
        (void)neon_video_enc_start(&encoder); /* sequence complete: new one (SPS, PPS, IDR) */
        if (neon_video_enc_get_next_frame(&encoder, &order) != NEON_OK) {
            return -1;
        }
    }
    neon_video_enc_frame_info_t info;
    if (neon_video_enc_encode_frame(&encoder, WHIP_FRAME_ADDR, WHIP_NAL_ADDR, WHIP_NAL_BYTES, &info) != NEON_OK) {
        whip_log_value("encode failed, neon_video error", (uint32_t)neon_video_enc_get_error(&encoder));
        (void)neon_video_enc_start(&encoder);
        return ++encode_errors > 3U ? -1 : 0;
    }
    const char type = info.order.frame_type == NEON_VIDEO_FRAME_TYPE_I ? 'I'
                      : info.order.frame_type == NEON_VIDEO_FRAME_TYPE_B ? 'B'
                                                                         : 'P';
    h264enc_split_unit_t parts[H264ENC_SPLIT_MAX_UNITS];
    const uint32_t count =
        h264enc_split_chunk(&splitter, WHIP_NAL_ADDR, info.size_bytes, type, info.order.encode_index == 0U, parts);
    uint32_t size = 0U;
    uint32_t has_ps = 0U;
    for (uint32_t i = 0U; i < count; ++i) {
        uint8_t *store = parts[i].type == 7U ? sps : parts[i].type == 8U ? pps : NULL;
        uint32_t *store_bytes = parts[i].type == 7U ? &sps_bytes : &pps_bytes;
        if (store != NULL && 4U + parts[i].prefix_len + parts[i].len <= WHIP_PS_MAX) {
            memcpy(store, start_code, 4U);
            memcpy(&store[4], parts[i].prefix, parts[i].prefix_len);
            h264enc_split_read(parts[i].addr, &store[4U + parts[i].prefix_len], parts[i].len);
            *store_bytes = 4U + parts[i].prefix_len + parts[i].len;
            has_ps = 1U;
        }
    }
    for (uint32_t i = 0U; i < count; ++i) {
        if (parts[i].type == 5U) {
            ++idr_pictures;
            if (!has_ps && sps_bytes != 0U && pps_bytes != 0U) {
                size = whip_append(size, sps, sps_bytes);
                size = whip_append(size, pps, pps_bytes);
                has_ps = 1U;
            }
        }
        if (size + 4U + parts[i].prefix_len + parts[i].len > sizeof(access_unit)) {
            whip_log_value("access unit too large", parts[i].len);
            continue;
        }
        size = whip_append(size, start_code, 4U);
        size = whip_append(size, parts[i].prefix, parts[i].prefix_len);
        h264enc_split_read(parts[i].addr, &access_unit[size], parts[i].len);
        size += parts[i].len;
    }
    if (size != 0U) {
        (void)neon_webrtc_send_video(session, access_unit, size);
    }
    if (neon_webrtc_take_keyframe_request(session)) {
        /* I P I P: the next I picture is at most one frame away. */
    }
    return 0;
}

static void whip_report(neon_webrtc_t *session, uint32_t seconds) {
    neon_webrtc_stats_t stats;
    neon_tls_hw_stats_t hw;
    neon_webrtc_get_stats(session, &stats);
    neon_tls_hw_get_stats(&hw);
    fx1_puts("[WHIP] t=");
    fx1_putdec(seconds);
    fx1_puts("s frames=");
    fx1_putdec(stats.frames_sent);
    fx1_puts(" dropped=");
    fx1_putdec(stats.frames_dropped);
    fx1_puts(" kbytes=");
    fx1_putdec(stats.bytes_sent / 1024U);
    fx1_puts(" srtp=");
    fx1_putdec(stats.srtp_packets);
    fx1_puts(" srtcp_in=");
    fx1_putdec(stats.rtcp_packets);
    fx1_puts(" srtcp_auth_fail=");
    fx1_putdec(stats.srtp_auth_failures);
    fx1_puts(" pli=");
    fx1_putdec(stats.keyframe_requests);
    fx1_puts(" idr=");
    fx1_putdec(idr_pictures);
    fx1_puts(" gcm_hw_enc=");
    fx1_putdec(hw.gcm_encrypt_hw);
    fx1_puts(" gcm_hw_dec=");
    fx1_putdec(hw.gcm_decrypt_hw);
    fx1_puts(" gcm_sw=");
    fx1_putdec(hw.gcm_sw);
    fx1_puts(" hw_err=");
    fx1_putdec(hw.hw_errors);
    fx1_puts("\r\n");
}
