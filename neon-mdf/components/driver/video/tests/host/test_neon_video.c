/**
 * @file test_neon_video.c
 * @brief Host test of video/neon_video.h: the FX1 backend and the real h264enc core (h264enc.c,
 * h264enc_workaround.c) against the mock encoder HAL of mock_h264enc_hal_neon_fx1.c.
 * @details Buffers are mapped below 4 GiB (MAP_32BIT) so that the 32-bit CPU addresses of the API are host
 * addresses. Needs Linux x86-64.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "h264enc.h"
#include "mock_h264enc.h"
#include "video/neon_video.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
static int g_checks;
static int g_failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        g_checks++;                                                                                \
        if (!(condition)) {                                                                        \
            g_failures++;                                                                          \
            printf("    FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                        \
        }                                                                                          \
    } while (0)

#define CHECK_EQ(actual, expected)                                                                 \
    do {                                                                                           \
        unsigned long long a_ = (unsigned long long)(actual);                                      \
        unsigned long long e_ = (unsigned long long)(expected);                                    \
        g_checks++;                                                                                \
        if (a_ != e_) {                                                                            \
            g_failures++;                                                                          \
            printf("    FAIL %s:%d: %s == %s (got %llu, expected %llu)\n", __FILE__, __LINE__,    \
                   #actual, #expected, a_, e_);                                                    \
        }                                                                                          \
    } while (0)

#define RUN(test)                                                                                  \
    do {                                                                                           \
        int before_ = g_failures;                                                                  \
        test();                                                                                    \
        printf("%s %s\n", (g_failures == before_) ? "PASS" : "FAIL", #test);                       \
    } while (0)

#define TEST_WIDTH 176U
#define TEST_HEIGHT 144U
#define TEST_SLOTS 8U
#define TEST_ARENA_BYTES 0x200000U
#define TEST_REF_OFFSET 0x000000U
#define TEST_SLOT_OFFSET 0x020000U
#define TEST_OUT0_OFFSET 0x080000U
#define TEST_OUT1_OFFSET 0x0C0000U

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static uint32_t arena_base;
static neon_video_enc_buffers_t qcif;
static uint8_t hold[64U * 1024U];
static uint8_t capture[MOCK_STREAM_MAX];
static uint32_t capture_len;
static uint32_t capture_calls;
static uint32_t capture_fail;
static uint32_t yield_calls;

/*==================================================================================================
*                                         TEST HELPERS
==================================================================================================*/
static neon_status_t capture_output(void *context, const uint8_t *data, uint32_t size_bytes) {
    (void)context;
    capture_calls++;
    if (capture_fail != 0U) {
        return NEON_ERROR;
    }
    if (capture_len + size_bytes <= sizeof(capture)) {
        memcpy(capture + capture_len, data, size_bytes);
    }
    capture_len += size_bytes;
    return NEON_OK;
}

static void test_yield(void *context, uint32_t delay_us) {
    (void)context;
    (void)delay_us;
    yield_calls++;
}

static uint32_t ref_addr(void) {
    return arena_base + TEST_REF_OFFSET;
}

static uint32_t slot_addr(uint32_t display_index) {
    return arena_base + TEST_SLOT_OFFSET + (display_index % TEST_SLOTS) * qcif.frame_stride_bytes;
}

static uint32_t out_addr(uint32_t which) {
    return arena_base + ((which != 0U) ? TEST_OUT1_OFFSET : TEST_OUT0_OFFSET);
}

static void base_config(neon_video_enc_config_t *config, uint32_t frames, uint32_t gop_m, uint32_t gop_n) {
    neon_video_enc_get_default_config(config);
    config->width = TEST_WIDTH;
    config->height = TEST_HEIGHT;
    config->crop_bottom = 0U;
    config->qp = 30U;
    config->gop_m = gop_m;
    config->gop_n = gop_n;
    config->sequence_frames = frames;
    config->deblocking_alpha = 3U;
    config->deblocking_beta = 5U;
    config->reference_addr = ref_addr();
    config->reference_size_bytes = qcif.reference_size_bytes;
    config->hold_buffer = hold;
    config->hold_size_bytes = (uint32_t)sizeof(hold);
    config->yield_callback = test_yield;
    config->yield_context = NULL;
}

/* mock_reset, init, set_config and (optionally) the capture callback. */
static void setup(neon_video_enc_handle_t *henc, neon_video_enc_config_t *config, uint32_t frames, uint32_t gop_m,
                  uint32_t gop_n, uint32_t with_callback) {
    mock_reset();
    capture_len = 0U;
    capture_calls = 0U;
    capture_fail = 0U;
    yield_calls = 0U;
    base_config(config, frames, gop_m, gop_n);
    CHECK_EQ(neon_video_enc_init(henc, NEON_VIDEO_ENC0), NEON_OK);
    CHECK_EQ(neon_video_enc_set_config(henc, config), NEON_OK);
    if (with_callback != 0U) {
        CHECK_EQ(neon_video_enc_register_callback(henc, capture_output, NULL), NEON_OK);
    }
}

/* get_next_frame + encode_frame until the sequence is done; one output buffer, or two alternately. */
static uint32_t encode_all(neon_video_enc_handle_t *henc, uint32_t alternate, neon_video_enc_frame_info_t *infos,
                           uint32_t max_infos) {
    neon_video_enc_frame_order_t order;
    neon_video_enc_frame_info_t info;
    uint32_t count = 0U;

    while (neon_video_enc_get_next_frame(henc, &order) == NEON_OK) {
        uint32_t out = out_addr((alternate != 0U) ? (count & 1U) : 0U);
        neon_status_t status = neon_video_enc_encode_frame(henc, slot_addr(order.display_index), out,
                                                           qcif.output_size_bytes, &info);
        CHECK_EQ(status, NEON_OK);
        if (status != NEON_OK) {
            break;
        }
        CHECK_EQ(info.order.encode_index, order.encode_index);
        CHECK_EQ(info.order.display_index, order.display_index);
        if (count < max_infos) {
            infos[count] = info;
        }
        count++;
    }
    return count;
}

static int captured_equals_ideal(void) {
    return capture_len == mock.ideal_len && memcmp(capture, mock.ideal, capture_len) == 0;
}

/*==================================================================================================
*                                              TESTS
==================================================================================================*/
static void test_defaults_and_buffers(void) {
    neon_video_enc_config_t config;
    neon_video_enc_buffers_t buffers;

    neon_video_enc_get_default_config(&config);
    CHECK_EQ(config.codec, NEON_VIDEO_CODEC_H264);
    CHECK_EQ(config.width, 1920U);
    CHECK_EQ(config.height, 1088U);
    CHECK_EQ(config.crop_bottom, 8U);
    CHECK_EQ(config.frame_rate_fps, 30U);
    CHECK_EQ(config.qp, 28U);
    CHECK_EQ(config.gop_m, NEON_VIDEO_ENC_GOP_I_ONLY_M);
    CHECK_EQ(config.gop_n, NEON_VIDEO_ENC_GOP_I_ONLY_N);
    CHECK_EQ(config.sequence_frames, NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES);
    CHECK_EQ(config.deblocking_enable, 1U);
    CHECK_EQ(config.deblocking_alpha, 0U);
    CHECK_EQ(config.deblocking_beta, 0U);
    CHECK_EQ(config.timeout_ms, NEON_VIDEO_ENC_DEFAULT_TIMEOUT_MS);
    CHECK(config.hold_buffer == NULL && config.yield_callback == NULL && config.reference_addr == 0U);
    neon_video_enc_get_default_config(NULL);

    config.width = TEST_WIDTH;
    config.height = TEST_HEIGHT;
    CHECK_EQ(neon_video_enc_calculate_buffers(&config, &buffers), NEON_OK);
    CHECK_EQ(buffers.frame_size_bytes, 38016U);
    CHECK_EQ(buffers.frame_stride_bytes, 40960U);
    CHECK_EQ(buffers.reference_size_bytes, 3U * 38016U);
    CHECK_EQ(buffers.output_size_bytes, 4U * 38016U + NEON_VIDEO_ENC_OUTPUT_SLACK_BYTES);
    CHECK_EQ(buffers.hold_size_bytes, 4U * 38016U);
    CHECK_EQ(neon_video_enc_calculate_buffers(NULL, &buffers), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_calculate_buffers(&config, NULL), NEON_INVALID_PARAM);
    config.width = 100U;
    CHECK_EQ(neon_video_enc_calculate_buffers(&config, &buffers), NEON_INVALID_PARAM);
    config.width = 2048U;
    CHECK_EQ(neon_video_enc_calculate_buffers(&config, &buffers), NEON_INVALID_PARAM);
    config.width = TEST_WIDTH;
    config.codec = NEON_VIDEO_CODEC_H265;
    CHECK_EQ(neon_video_enc_calculate_buffers(&config, &buffers), NEON_NOT_SUPPORTED);
}

static void test_init_and_ownership(void) {
    neon_video_enc_handle_t a;
    neon_video_enc_handle_t b;
    neon_video_enc_handle_t zeroed;
    neon_video_enc_config_t config;

    mock_reset();
    memset(&zeroed, 0, sizeof(zeroed));
    memset(&b, 0, sizeof(b));
    neon_video_enc_get_default_config(&config);
    CHECK_EQ(neon_video_enc_init(NULL, NEON_VIDEO_ENC0), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_init(&a, NEON_VIDEO_DEC0), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_init(&a, NEON_VIDEO_ENC0), NEON_OK);
    CHECK_EQ(neon_video_enc_get_state(&a), NEON_VIDEO_ENC_STATE_INITIALIZED);
    CHECK_EQ(mock.init_calls, 1U);
    CHECK_EQ(mock.reg_base, NEON_VIDEO_ENC0_REG_BASE);
    CHECK_EQ(mock.dma_base, NEON_VIDEO_ENC0_DMA_BASE);
    CHECK_EQ(neon_video_enc_init(&b, NEON_VIDEO_ENC0), NEON_BUSY);
    CHECK_EQ(neon_video_enc_init(&a, NEON_VIDEO_ENC0), NEON_BUSY);
    CHECK_EQ(neon_video_enc_get_state(&a), NEON_VIDEO_ENC_STATE_INITIALIZED);
    /* Not configured: no register access at all. */
    CHECK_EQ(neon_video_enc_get_config(&a, &config), NEON_ERROR);
    CHECK_EQ(neon_video_enc_start(&a), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&a), NEON_VIDEO_ERROR_STATE);
    CHECK_EQ(neon_video_enc_stop(&a), NEON_OK);
    CHECK_EQ(mock.srst_count + mock.activations + mock.barrier_calls, 0U);
    /* Handles that were never initialized, or that do not own the instance. */
    CHECK_EQ(neon_video_enc_stop(&zeroed), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_set_config(&b, &config), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_deinit(&a), NEON_OK);
    CHECK_EQ(neon_video_enc_get_state(&a), NEON_VIDEO_ENC_STATE_RESET);
    CHECK_EQ(neon_video_enc_deinit(&a), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_init(&b, NEON_VIDEO_ENC0), NEON_OK);
    CHECK_EQ(neon_video_enc_deinit(&b), NEON_OK);
    /* NULL handles. */
    CHECK_EQ(neon_video_enc_get_state(NULL), NEON_VIDEO_ENC_STATE_RESET);
    CHECK_EQ(neon_video_enc_get_error(NULL), NEON_VIDEO_ERROR_NONE);
    neon_video_enc_clear_error(NULL);
    CHECK_EQ(neon_video_enc_deinit(NULL), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_set_config(NULL, &config), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_start(NULL), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(NULL, 0x1000U, 0x2000U, 4096U, NULL), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_get_frame_type(NULL, 0U), NEON_VIDEO_FRAME_TYPE_NONE);
}

static void expect_config_error(neon_video_enc_handle_t *henc, const neon_video_enc_config_t *config,
                                neon_status_t status, neon_video_error_t error) {
    neon_video_enc_clear_error(henc);
    CHECK_EQ(neon_video_enc_set_config(henc, config), status);
    CHECK_EQ(neon_video_enc_get_error(henc), error);
}

static void test_config_validation(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t good;
    neon_video_enc_config_t bad;
    neon_video_enc_config_t read_back;

    setup(&henc, &good, 6U, 2U, 2U, 0U);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_READY);
    CHECK_EQ(neon_video_enc_get_config(&henc, &read_back), NEON_OK);
    CHECK(memcmp(&read_back, &good, sizeof(good)) == 0);

    bad = good, bad.width = 100U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.height = 32U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.qp = 52U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.gop_m = 3U, bad.gop_n = 1U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.gop_m = 16U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.crop_bottom = 3U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.crop_bottom = 16U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.sequence_frames = 0U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.frame_rate_fps = 0U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.deblocking_enable = 2U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.deblocking_beta = 32U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.timeout_ms = NEON_VIDEO_ENC_MAX_TIMEOUT_MS + 1U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG);
    bad = good, bad.codec = NEON_VIDEO_CODEC_H265;
    expect_config_error(&henc, &bad, NEON_NOT_SUPPORTED, NEON_VIDEO_ERROR_NOT_SUPPORTED);
    bad = good, bad.reference_addr = ref_addr() + 8U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_ALIGNMENT);
    bad = good, bad.reference_size_bytes = qcif.reference_size_bytes - 1U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    bad = good, bad.reference_addr = 0U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    bad = good, bad.reference_addr = 0xFFFF0000U, bad.reference_size_bytes = 0x20000U;
    expect_config_error(&henc, &bad, NEON_NOT_MAPPED, NEON_VIDEO_ERROR_MEMORY);
    bad = good, bad.hold_size_bytes = 0U;
    expect_config_error(&henc, &bad, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    expect_config_error(&henc, NULL, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);

    /* Failed calls keep the previous configuration. */
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_READY);
    CHECK_EQ(neon_video_enc_get_config(&henc, &read_back), NEON_OK);
    CHECK(memcmp(&read_back, &good, sizeof(good)) == 0);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_stop(&henc), NEON_OK);

    /* Crop rows -> SPS 2-row units; deblocking off; QP and the I-only GOP. */
    bad = good, bad.crop_bottom = 8U, bad.deblocking_enable = 0U, bad.deblocking_alpha = 0U;
    bad.deblocking_beta = 0U, bad.qp = 0U, bad.gop_m = 1U, bad.gop_n = 1U, bad.sequence_frames = 65535U;
    CHECK_EQ(neon_video_enc_set_config(&henc, &bad), NEON_OK);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA2 / 4U], H264ENC_SPARA2(4U, 0U));
    CHECK_EQ(mock.regs[H264ENC_REG_DFCON / 4U], 0U);
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA0 / 4U], H264ENC_SPARA0(0U, 1U, 1U));
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA1 / 4U], H264ENC_SPARA1(65535U));
    CHECK_EQ(neon_video_enc_get_frame_type(&henc, 1U), NEON_VIDEO_FRAME_TYPE_I);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_encode_ip_with_repair(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t infos[8];
    neon_video_enc_frame_order_t order;
    neon_video_enc_stats_t stats;
    uint64_t raw = 0U;
    uint32_t count;
    uint32_t i;

    setup(&henc, &config, 6U, NEON_VIDEO_ENC_GOP_IP_M, NEON_VIDEO_ENC_GOP_IP_N, 1U);
    mock.broken_mask = (1U << 0) | (1U << 3); /* boundaries before frames 1 and 4 */
    CHECK_EQ(neon_video_enc_get_frame_type(&henc, 0U), NEON_VIDEO_FRAME_TYPE_I);
    CHECK_EQ(neon_video_enc_get_frame_type(&henc, 1U), NEON_VIDEO_FRAME_TYPE_P);
    CHECK_EQ(neon_video_enc_get_frame_type(&henc, 6U), NEON_VIDEO_FRAME_TYPE_NONE);
    CHECK_EQ(neon_video_enc_get_next_frame(&henc, &order), NEON_ERROR); /* not started */
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_STATE);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_RUNNING);

    /* Sequence registers as h264enc programs them from the mapped configuration. */
    CHECK_EQ(mock.srst_count, 1U);
    CHECK_EQ(mock.regs[H264ENC_REG_FMSIZE / 4U], H264ENC_FMSIZE(TEST_WIDTH, TEST_HEIGHT));
    CHECK_EQ(mock.regs[H264ENC_REG_DFCON / 4U], H264ENC_DFCON(1U, 3U, 5U));
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA0 / 4U], H264ENC_SPARA0(30U, 2U, 2U));
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA1 / 4U], H264ENC_SPARA1(6U));
    CHECK_EQ(mock.regs[H264ENC_REG_SPARA2 / 4U], H264ENC_SPARA2(0U, 0U));
    CHECK_EQ(mock.regs[H264ENC_REG_REFM / 4U], ref_addr());
    CHECK_EQ(mock.zero_calls, 1U);
    CHECK_EQ(mock.zero_addr, ref_addr());
    CHECK_EQ(mock.zero_bytes, qcif.reference_size_bytes);

    count = encode_all(&henc, 0U, infos, 8U);
    CHECK_EQ(count, 6U);
    for (i = 0U; i < count && i < 8U; ++i) {
        CHECK_EQ(infos[i].order.encode_index, i);
        CHECK_EQ(infos[i].order.display_index, i);
        CHECK_EQ(infos[i].order.frame_type, ((i % 2U) == 0U) ? NEON_VIDEO_FRAME_TYPE_I : NEON_VIDEO_FRAME_TYPE_P);
        CHECK_EQ(infos[i].order.last_frame, (i == 5U) ? 1U : 0U);
        CHECK_EQ(infos[i].timestamp_90khz, i * 3000U);
        CHECK(infos[i].size_bytes > 0U && (infos[i].size_bytes % 4U) == 0U);
        CHECK((infos[i].flags & NEON_VIDEO_ENC_FRAME_FLAG_PERF_VALID) != 0U);
        CHECK_EQ(infos[i].cycles, 100000U + i + 2U);
        CHECK_EQ(infos[i].flags & NEON_VIDEO_ENC_FRAME_FLAG_SLACK_LOW, 0U);
        CHECK_EQ((infos[i].flags & NEON_VIDEO_ENC_FRAME_FLAG_REPAIRED) != 0U, (i == 1U || i == 4U) ? 1U : 0U);
        CHECK_EQ(mock.cmb_log[i], slot_addr(i));
        raw += infos[i].size_bytes;
    }
    CHECK_EQ(mock.regs[H264ENC_REG_SCON / 4U], 0U);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_DONE);
    CHECK_EQ(mock.stop_count, 1U); /* only the last frame carries SCON.STOP */
    /* The whole stream, last frame included, is delivered by the last encode call. */
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_get_next_frame(&henc, &order), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_SEQUENCE_DONE);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, NULL), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_SEQUENCE_DONE);

    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.sequences, 1U);
    CHECK_EQ(stats.frames, 6U);
    CHECK_EQ(stats.frames_i, 3U);
    CHECK_EQ(stats.frames_p, 3U);
    CHECK_EQ(stats.frames_b, 0U);
    CHECK_EQ(stats.errors, 0U);
    CHECK_EQ(stats.raw_bytes, raw);
    CHECK_EQ(stats.output_bytes, mock.ideal_len);
    CHECK_EQ(stats.wa1_repaired, 2U);
    CHECK_EQ(stats.wa1_unrepaired, 0U);
    CHECK_EQ(stats.wa1_trimmed, 0U);
    CHECK_EQ(stats.last_cycles, 100000U + 7U);
    CHECK(yield_calls > 0U);                 /* yield hook reaches the HAL */
    CHECK_EQ(mock.dma_prepare_calls, 12U);   /* input + output per frame */
    CHECK_EQ(mock.dma_complete_calls, 12U);

    /* A second sequence from DONE starts with SPS/PPS/IDR again; stop delivers nothing more. */
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(encode_all(&henc, 0U, infos, 8U), 6U);
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_stop(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_READY);
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.sequences, 2U);
    CHECK_EQ(stats.frames, 12U);
    CHECK_EQ(stats.wa1_repaired, 4U);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_b_frames_order(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t infos[16];
    struct h264enc_frame_info expected[16];
    neon_video_enc_stats_t stats;
    uint32_t count;
    uint32_t i;

    setup(&henc, &config, 12U, NEON_VIDEO_ENC_GOP_IPB_M, NEON_VIDEO_ENC_GOP_IPB_N, 1U);
    mock.broken_mask = 1U << 2;
    CHECK_EQ(h264enc_gop_order(4U, 2U, 12U, expected), H264ENC_OK);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    count = encode_all(&henc, 0U, infos, 16U);
    CHECK_EQ(count, 12U);
    for (i = 0U; i < count && i < 12U; ++i) {
        neon_video_frame_type_t type = (expected[i].type == 'I')   ? NEON_VIDEO_FRAME_TYPE_I
                                       : (expected[i].type == 'P') ? NEON_VIDEO_FRAME_TYPE_P
                                                                   : NEON_VIDEO_FRAME_TYPE_B;
        CHECK_EQ(infos[i].order.display_index, expected[i].display);
        CHECK_EQ(infos[i].order.frame_type, type);
        CHECK_EQ(neon_video_enc_get_frame_type(&henc, i), type);
        CHECK_EQ(mock.cmb_log[i], slot_addr(expected[i].display)); /* the caller's slot of that display index */
        CHECK_EQ(infos[i].timestamp_90khz, expected[i].display * 3000U);
    }
    CHECK(captured_equals_ideal());
    CHECK_EQ(mock.stop_count, 1U);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK(stats.frames_b > 0U);
    CHECK_EQ(stats.frames_i + stats.frames_p + stats.frames_b, 12U);
    CHECK_EQ(stats.wa1_repaired, 1U);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_raw_output_and_reference_mode(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t info;
    neon_video_enc_stats_t stats;

    /* No callback: the raw chunk stays in the output buffer, no WA1. */
    setup(&henc, &config, 4U, 1U, 1U, 0U);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_OK);
    CHECK_EQ(info.size_bytes, mock.last_chunk_bytes);
    CHECK(memcmp((const void *)(uintptr_t)out_addr(0U), mock.ideal, 16U) == 0); /* starts with the SPS */
    CHECK_EQ(neon_video_enc_stop(&henc), NEON_OK);
    CHECK_EQ(capture_calls, 0U);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.output_bytes, 0U);
    CHECK_EQ(stats.raw_bytes, info.size_bytes);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);

    /* Callback without a hold buffer: WA1 reads each chunk in place, two output buffers alternate. */
    mock_reset();
    capture_len = 0U;
    base_config(&config, 5U, 2U, 2U);
    config.hold_buffer = NULL;
    config.hold_size_bytes = 0U;
    CHECK_EQ(neon_video_enc_init(&henc, NEON_VIDEO_ENC0), NEON_OK);
    CHECK_EQ(neon_video_enc_set_config(&henc, &config), NEON_OK);
    CHECK_EQ(neon_video_enc_register_callback(&henc, capture_output, NULL), NEON_OK);
    mock.broken_mask = 0x5U;
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(encode_all(&henc, 1U, NULL, 0U), 5U);
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.wa1_repaired, 2U);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_state_and_argument_errors(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t info;
    neon_video_enc_stats_t stats;

    setup(&henc, &config, 6U, 2U, 2U, 1U);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_STATE);
    CHECK_EQ(mock.activations, 0U);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_BUSY);
    CHECK_EQ(neon_video_enc_set_config(&henc, &config), NEON_BUSY);
    CHECK_EQ(neon_video_enc_register_callback(&henc, NULL, NULL), NEON_BUSY);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_STATE);

    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U) + 8U, out_addr(0U), qcif.output_size_bytes, &info),
             NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_ALIGNMENT);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U) + 2U, qcif.output_size_bytes, &info),
             NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_ALIGNMENT);
    /* 0xFFFFFFFF is H264ENC_NAL_KEEP for h264enc ("keep the NAL pointer"): it must never get through. */
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), 0xFFFFFFFFU, 1U, &info), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), 0xFFFFFFFCU, 4U, &info), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), 0U, qcif.output_size_bytes, &info), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, 0U, out_addr(0U), qcif.output_size_bytes, &info), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), 0U, &info), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), 0xFFFFF000U, 0x2000U, &info), NEON_INVALID_PARAM);
    CHECK_EQ(mock.activations, 0U);                                  /* rejected before the hardware */
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_RUNNING);
    neon_video_enc_clear_error(&henc);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_NONE);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, NULL), NEON_OK);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.errors, 0U);                                     /* argument/state errors are not counted */
    CHECK_EQ(neon_video_enc_get_stats(&henc, NULL), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_get_next_frame(&henc, NULL), NEON_INVALID_PARAM);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
    CHECK_EQ(mock.regs[H264ENC_REG_SCON / 4U], 0U);
}

static void test_encoder_errors(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t info;
    neon_video_enc_stats_t stats;

    /* STAT.ERROR on the second frame, then a restart from ERROR. */
    setup(&henc, &config, 6U, 2U, 2U, 1U);
    mock.error_at = 1;
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(1U), out_addr(0U), qcif.output_size_bytes, &info), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_HARDWARE);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_ERROR);
    CHECK_EQ(neon_video_enc_set_config(&henc, &config), NEON_BUSY);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_RUNNING);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_OK);
    CHECK_EQ(info.order.encode_index, 0U);
    CHECK_EQ(info.order.frame_type, NEON_VIDEO_FRAME_TYPE_I);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.errors, 1U);
    CHECK_EQ(stats.sequences, 2U);
    CHECK_EQ(stats.wa1_trimmed, 1U); /* the first sequence ended after frame 0: its dangling fragment */
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);

    /* Timeout. */
    setup(&henc, &config, 6U, 2U, 2U, 1U);
    config.timeout_ms = 1U;
    CHECK_EQ(neon_video_enc_set_config(&henc, &config), NEON_OK);
    mock.hang_at = 0;
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info),
             NEON_TIMEOUT);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_TIMEOUT);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_ERROR);
    CHECK_EQ(mock.active, 0U); /* disabled after the timeout */
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);

    /* Output larger than the buffer, and an output buffer without the WA3 slack. */
    setup(&henc, &config, 6U, 2U, 2U, 0U);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), 32U, &info), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_OUTPUT_SIZE);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_ERROR);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), 512U, &info), NEON_OK);
    CHECK((info.flags & NEON_VIDEO_ENC_FRAME_FLAG_SLACK_LOW) != 0U);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.wa3_slack_low, 1U);
    CHECK_EQ(stats.errors, 1U);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_output_errors(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_info_t info;
    neon_video_enc_stats_t stats;

    /* Hold buffer too small: the chunk is delivered unchecked, the sequence goes on. */
    mock_reset();
    capture_len = 0U;
    capture_fail = 0U;
    base_config(&config, 6U, 2U, 2U);
    config.hold_size_bytes = 16U;
    CHECK_EQ(neon_video_enc_init(&henc, NEON_VIDEO_ENC0), NEON_OK);
    CHECK_EQ(neon_video_enc_set_config(&henc, &config), NEON_OK);
    CHECK_EQ(neon_video_enc_register_callback(&henc, capture_output, NULL), NEON_OK);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_HOLD_BUFFER);
    CHECK((info.flags & NEON_VIDEO_ENC_FRAME_FLAG_UNCHECKED) != 0U);
    CHECK_EQ(capture_len, info.size_bytes);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_RUNNING);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.wa1_unchecked, 1U);
    CHECK_EQ(stats.max_size_bytes, info.size_bytes);
    CHECK_EQ(stats.errors, 1U);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);

    /* Callback failure: reported by the call that delivered the data (frame 1 delivers frame 0). */
    setup(&henc, &config, 6U, 2U, 2U, 1U);
    capture_fail = 1U;
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, &info), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(1U), out_addr(0U), qcif.output_size_bytes, &info), NEON_ERROR);
    CHECK_EQ(neon_video_enc_get_error(&henc), NEON_VIDEO_ERROR_CALLBACK);
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_RUNNING);
    CHECK_EQ(neon_video_enc_stop(&henc), NEON_ERROR); /* frame 1 is delivered at stop and fails again */
    CHECK_EQ(neon_video_enc_get_state(&henc), NEON_VIDEO_ENC_STATE_READY);
    capture_fail = 0U;
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

static void test_deinit_delivers_and_trims(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_stats_t stats;

    setup(&henc, &config, 30U, 2U, 2U, 1U);
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, NULL), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(1U), out_addr(0U), qcif.output_size_bytes, NULL), NEON_OK);
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.wa1_trimmed, 0U);
    /* Ended early: stop delivers frame 1 without the start code of the frame that never came. */
    CHECK_EQ(neon_video_enc_stop(&henc), NEON_OK);
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_get_stats(&henc, &stats), NEON_OK);
    CHECK_EQ(stats.wa1_trimmed, 1U);
    CHECK_EQ(stats.output_bytes, mock.ideal_len);
    /* Deinit of a running sequence does the same. */
    CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
    CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(0U), out_addr(0U), qcif.output_size_bytes, NULL), NEON_OK);
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
    CHECK(captured_equals_ideal());
    CHECK_EQ(mock.regs[H264ENC_REG_SCON / 4U], 0U);
}

static void test_decoder_not_supported(void) {
    neon_video_dec_handle_t hdec;
    neon_video_dec_config_t config;
    neon_video_dec_frame_info_t info;

    neon_video_dec_get_default_config(&config);
    CHECK_EQ(config.codec, NEON_VIDEO_CODEC_H264);
    CHECK_EQ(config.max_width, 1920U);
    CHECK_EQ(config.max_height, 1088U);
    neon_video_dec_get_default_config(NULL);
    memset(&info, 0xA5, sizeof(info));
    CHECK_EQ(neon_video_dec_init(&hdec, NEON_VIDEO_DEC0), NEON_NOT_SUPPORTED);
    CHECK_EQ(hdec.error_code, NEON_VIDEO_ERROR_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_set_config(&hdec, &config), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_start(&hdec), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_decode_frame(&hdec, 0x1000U, 64U, 0x2000U, 38016U, &info), NEON_NOT_SUPPORTED);
    CHECK_EQ(info.frame_ready, 0U);
    CHECK_EQ(info.consumed_bytes, 0U);
    CHECK_EQ(neon_video_dec_stop(&hdec), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_get_state(&hdec), NEON_VIDEO_DEC_STATE_RESET);
    CHECK_EQ(neon_video_dec_deinit(&hdec), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_init(NULL, NEON_VIDEO_DEC0), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_decode_frame(NULL, 0U, 0U, 0U, 0U, NULL), NEON_NOT_SUPPORTED);
    CHECK_EQ(neon_video_dec_get_state(NULL), NEON_VIDEO_DEC_STATE_RESET);
}

static void test_strings(void) {
    static const neon_status_t statuses[] = {NEON_OK,           NEON_ERROR,         NEON_BUSY,
                                             NEON_TIMEOUT,      NEON_INVALID_PARAM, NEON_NOT_SUPPORTED,
                                             NEON_LOCKED,       NEON_NOT_MAPPED};
    uint32_t i;
    uint32_t j;

    CHECK(strcmp(neon_video_status_to_string(NEON_NOT_SUPPORTED), "NEON_NOT_SUPPORTED") == 0);
    CHECK(strcmp(neon_video_status_to_string((neon_status_t)0x55), "NEON_UNKNOWN_STATUS") == 0);
    for (i = 0U; i < sizeof(statuses) / sizeof(statuses[0]); ++i) {
        for (j = i + 1U; j < sizeof(statuses) / sizeof(statuses[0]); ++j) {
            CHECK(strcmp(neon_video_status_to_string(statuses[i]), neon_video_status_to_string(statuses[j])) != 0);
        }
    }
    for (i = 0U; i <= (uint32_t)NEON_VIDEO_ERROR_NOT_SUPPORTED; ++i) {
        const char *text = neon_video_error_to_string((neon_video_error_t)i);
        CHECK(text != NULL && text[0] != '\0' && strcmp(text, "unknown error") != 0);
        for (j = i + 1U; j <= (uint32_t)NEON_VIDEO_ERROR_NOT_SUPPORTED; ++j) {
            CHECK(strcmp(text, neon_video_error_to_string((neon_video_error_t)j)) != 0);
        }
    }
    CHECK(strcmp(neon_video_error_to_string((neon_video_error_t)99), "unknown error") == 0);
}

/* The PERF block misses the third activation: only that frame waits for the snapshot's time limit, the later ones and
 * the next sequence do not. */
static void test_perf_block_misses_a_frame(void) {
    neon_video_enc_handle_t henc;
    neon_video_enc_config_t config;
    neon_video_enc_frame_order_t order;
    neon_video_enc_frame_info_t info;
    uint32_t sequence;

    setup(&henc, &config, 8U, NEON_VIDEO_ENC_GOP_IP_M, NEON_VIDEO_ENC_GOP_IP_N, 1U);
    mock.perf_miss_at = 2;
    for (sequence = 0U; sequence < 2U; ++sequence) {
        CHECK_EQ(neon_video_enc_start(&henc), NEON_OK);
        while (neon_video_enc_get_next_frame(&henc, &order) == NEON_OK) {
            const uint32_t missed = (sequence == 0U && order.encode_index == 2U) ? 1U : 0U;
            const uint64_t start = mock.now_us;
            CHECK_EQ(neon_video_enc_encode_frame(&henc, slot_addr(order.display_index), out_addr(0U),
                                                 qcif.output_size_bytes, &info), NEON_OK);
            CHECK_EQ((info.flags & NEON_VIDEO_ENC_FRAME_FLAG_PERF_VALID) != 0U, missed == 0U);
            CHECK_EQ(mock.now_us - start >= 3000U, missed != 0U);
            CHECK(mock.now_us - start < 6000U); /* statistics must not cost a frame */
            CHECK(missed != 0U || mock.now_us - start < 1000U);
        }
    }
    CHECK(captured_equals_ideal());
    CHECK_EQ(neon_video_enc_deinit(&henc), NEON_OK);
}

/*==================================================================================================
*                                              MAIN
==================================================================================================*/
int main(void) {
    neon_video_enc_config_t config;
    void *arena = mmap(NULL, TEST_ARENA_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);

    if (arena == MAP_FAILED || (uintptr_t)arena > 0xFFFFFFFFU - TEST_ARENA_BYTES) {
        printf("cannot map the test buffers below 4 GiB\n");
        return 2;
    }
    arena_base = (uint32_t)(uintptr_t)arena;
    neon_video_enc_get_default_config(&config);
    config.width = TEST_WIDTH;
    config.height = TEST_HEIGHT;
    if (neon_video_enc_calculate_buffers(&config, &qcif) != NEON_OK ||
        TEST_SLOT_OFFSET + TEST_SLOTS * qcif.frame_stride_bytes > TEST_OUT0_OFFSET ||
        TEST_OUT0_OFFSET + qcif.output_size_bytes > TEST_OUT1_OFFSET ||
        TEST_OUT1_OFFSET + qcif.output_size_bytes > TEST_ARENA_BYTES) {
        printf("test buffer layout does not fit\n");
        return 2;
    }

    RUN(test_defaults_and_buffers);
    RUN(test_init_and_ownership);
    RUN(test_config_validation);
    RUN(test_encode_ip_with_repair);
    RUN(test_b_frames_order);
    RUN(test_raw_output_and_reference_mode);
    RUN(test_state_and_argument_errors);
    RUN(test_encoder_errors);
    RUN(test_output_errors);
    RUN(test_deinit_delivers_and_trims);
    RUN(test_perf_block_misses_a_frame);
    RUN(test_decoder_not_supported);
    RUN(test_strings);
    printf("%d checks, %d failures\n", g_checks, g_failures);
    (void)munmap(arena, TEST_ARENA_BYTES);
    return (g_failures == 0) ? 0 : 1;
}
