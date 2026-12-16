/**
 * @file neon_video.c
 * @brief Implementation for the video codecs.
 * @details
 * * Backend video FX1: thin wrapper over the h264enc driver (video/encode).
 *
 * Every encoder call maps onto h264enc (see video/README.md for the table):
 *   init           h264enc_hal_neon_fx1_init() + h264enc_init()
 *   set_config     neon_video_enc_config_t -> struct h264enc_cfg, h264enc_hal_neon_fx1_add_region() for the
 *                  reference area, h264enc_hal_neon_fx1_set_yield(), h264enc_hal_neon_fx1_set_irq(),
 *                  h264enc_config()
 *   start          h264enc_wa1_init() (with a callback) + h264enc_start()
 *   get_next_frame h264enc_next_frame(); get_frame_type h264enc_frame_type()
 *   encode_frame   h264enc_next_frame() for the final flag, fx1_dma_prepare(), h264enc_encode_frame(),
 *                  fx1_dma_complete(), h264enc_wa1_push() (+ h264enc_wa1_finish() after the last frame)
 *   stop           h264enc_wa1_finish() + h264enc_stop()
 * The h264enc context, its HAL and the WA1 assembler live in a static context per instance (like the FU2
 * UART backend); the caller-owned handle only carries the public runtime fields. FX1 has no decoder: the
 * decoder functions only report NEON_NOT_SUPPORTED.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "video/neon_video.h"
#include <stddef.h>
#include <string.h>

#include "fx1_fw.h"
#include "h264enc.h"
#include "h264enc_hal_neon_fx1.h"
#include "h264enc_workaround.h"

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
#define VIDEO_ENC_HANDLE_MAGIC 0x56454E43UL /* "VENC": set by init, cleared by deinit. */
#define VIDEO_DEFAULT_WIDTH 1920U
#define VIDEO_DEFAULT_VISIBLE_HEIGHT 1080U
#define VIDEO_DEFAULT_FRAME_RATE 30U
#define VIDEO_DEC_DEFAULT_WIDTH 1920U
#define VIDEO_DEC_DEFAULT_HEIGHT 1088U
#define VIDEO_TIMESTAMP_HZ 90000U
#define VIDEO_US_PER_MS 1000U
#define VIDEO_DFCON_ALPHA(dfcon) (((uint32_t)(dfcon) >> 6U) & 0x1FU)
#define VIDEO_DFCON_BETA(dfcon) (((uint32_t)(dfcon) >> 1U) & 0x1FU)

/* The public constants restate the h264enc ones without exposing h264enc.h. */
_Static_assert(NEON_VIDEO_ENC_OUTPUT_SLACK_BYTES == H264ENC_NAL_SLACK, "WA3 slack differs from h264enc");
_Static_assert(NEON_VIDEO_ENC_INPUT_ALIGN_BYTES == H264ENC_CMB_ALIGN, "input alignment differs from h264enc");
_Static_assert(NEON_VIDEO_ENC_REFERENCE_ALIGN_BYTES == H264ENC_REFM_ALIGN, "reference alignment differs");
_Static_assert(NEON_VIDEO_ENC_OUTPUT_ALIGN_BYTES == H264ENC_NAL_ALIGN, "output alignment differs from h264enc");
_Static_assert(NEON_VIDEO_ENC_MAX_TIMEOUT_MS <= 0xFFFFFFFFUL / VIDEO_US_PER_MS, "timeout_us overflows");

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
/** Backend state of one encoder instance. */
typedef struct {
    neon_video_enc_handle_t *owner;          /* Handle that owns the instance, NULL when free. */
    struct h264enc_hal hal;                  /* Filled by h264enc_hal_neon_fx1_init(). */
    struct h264enc_hal_neon_fx1 neon;        /* Neon FX1 HAL state: windows, regions, yield hook. */
    struct h264enc_ctx encoder;              /* h264enc driver context. */
    struct h264enc_wa1 wa1;                  /* WA1 stream assembler of the running sequence. */
    neon_video_enc_config_t config;          /* Last configuration accepted. */
    uint32_t configured;                     /* 1 after a successful set_config. */
    uint32_t frame_bytes;                    /* I420 frame bytes of the coded size. */
    neon_video_enc_output_callback_t callback;
    void *callback_context;
    uint32_t wa1_active;                     /* 1 while wa1 belongs to a started sequence. */
    uint32_t callback_failed;                /* Set by video_enc_emit() when the callback fails. */
    neon_video_enc_stats_t stats;
} video_enc_context_t;

/** Status and error of one h264enc error code. */
typedef struct {
    neon_status_t status;
    neon_video_error_t error;
} video_result_map_t;

/*==================================================================================================
*                                         LOCAL VARIABLES
==================================================================================================*/
static video_enc_context_t video_enc_contexts[NEON_VIDEO_ENC_INSTANCE_COUNT];

static const uint32_t video_enc_reg_base[NEON_VIDEO_ENC_INSTANCE_COUNT] = {NEON_VIDEO_ENC0_REG_BASE};
static const uint32_t video_enc_dma_base[NEON_VIDEO_ENC_INSTANCE_COUNT] = {NEON_VIDEO_ENC0_DMA_BASE};

/* Indexed by -h264enc_err (H264ENC_OK .. H264ENC_ERR_DONE). */
static const video_result_map_t video_result_map[] = {
    {NEON_OK, NEON_VIDEO_ERROR_NONE},                  /* H264ENC_OK */
    {NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM},      /* H264ENC_ERR_PARAM */
    {NEON_ERROR, NEON_VIDEO_ERROR_INTERNAL},           /* H264ENC_ERR_HAL */
    {NEON_INVALID_PARAM, NEON_VIDEO_ERROR_CONFIG},     /* H264ENC_ERR_CFG */
    {NEON_ERROR, NEON_VIDEO_ERROR_STATE},              /* H264ENC_ERR_STATE */
    {NEON_INVALID_PARAM, NEON_VIDEO_ERROR_ALIGNMENT},  /* H264ENC_ERR_ALIGN */
    {NEON_TIMEOUT, NEON_VIDEO_ERROR_BUSY_STUCK},       /* H264ENC_ERR_BUSY_STUCK */
    {NEON_ERROR, NEON_VIDEO_ERROR_RESET},              /* H264ENC_ERR_RESET */
    {NEON_ERROR, NEON_VIDEO_ERROR_HARDWARE},           /* H264ENC_ERR_STAT */
    {NEON_TIMEOUT, NEON_VIDEO_ERROR_TIMEOUT},          /* H264ENC_ERR_TIMEOUT */
    {NEON_ERROR, NEON_VIDEO_ERROR_OUTPUT_SIZE},        /* H264ENC_ERR_NAL_LEN */
    {NEON_ERROR, NEON_VIDEO_ERROR_INTERNAL},           /* H264ENC_ERR_IRQ */
    {NEON_NOT_MAPPED, NEON_VIDEO_ERROR_MEMORY},        /* H264ENC_ERR_MEM */
    {NEON_ERROR, NEON_VIDEO_ERROR_HOLD_BUFFER},        /* H264ENC_ERR_NOSPACE */
    {NEON_ERROR, NEON_VIDEO_ERROR_SEQUENCE_DONE},      /* H264ENC_ERR_DONE */
};

static const char *const video_error_names[] = {
    "no error",                                      /* NEON_VIDEO_ERROR_NONE */
    "invalid argument",                              /* NEON_VIDEO_ERROR_PARAM */
    "invalid configuration",                         /* NEON_VIDEO_ERROR_CONFIG */
    "call not allowed in this state",                /* NEON_VIDEO_ERROR_STATE */
    "buffer address not aligned",                    /* NEON_VIDEO_ERROR_ALIGNMENT */
    "buffer not accessible",                         /* NEON_VIDEO_ERROR_MEMORY */
    "encoder soft reset failed",                     /* NEON_VIDEO_ERROR_RESET */
    "encoder stayed busy after disable",             /* NEON_VIDEO_ERROR_BUSY_STUCK */
    "encoder reported an error",                     /* NEON_VIDEO_ERROR_HARDWARE */
    "frame not completed in time",                   /* NEON_VIDEO_ERROR_TIMEOUT */
    "output empty or larger than the output buffer", /* NEON_VIDEO_ERROR_OUTPUT_SIZE */
    "output larger than the hold buffer",            /* NEON_VIDEO_ERROR_HOLD_BUFFER */
    "output callback failed",                        /* NEON_VIDEO_ERROR_CALLBACK */
    "sequence complete",                             /* NEON_VIDEO_ERROR_SEQUENCE_DONE */
    "internal driver error",                         /* NEON_VIDEO_ERROR_INTERNAL */
    "not supported",                                 /* NEON_VIDEO_ERROR_NOT_SUPPORTED */
};

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static video_enc_context_t *video_enc_context(const neon_video_enc_handle_t *henc);
static neon_status_t video_enc_fail(neon_video_enc_handle_t *henc, neon_status_t status, neon_video_error_t error);
static neon_status_t video_enc_result(neon_video_enc_handle_t *henc, video_enc_context_t *context, int result);
static void video_enc_count_error(video_enc_context_t *context, neon_video_error_t error);
static void video_enc_sync_state(neon_video_enc_handle_t *henc, const video_enc_context_t *context);
static uint8_t video_enc_size_valid(uint32_t width, uint32_t height);
static neon_status_t video_enc_map_config(const neon_video_enc_config_t *config, struct h264enc_cfg *cfg);
static neon_video_frame_type_t video_frame_type(char type);
static void video_enc_order(neon_video_enc_frame_order_t *order, const struct h264enc_frame_info *frame);
static uint32_t video_timestamp_90khz(uint32_t display_index, uint32_t frame_rate_fps);
static int video_enc_emit(void *ctx, const uint8_t *data, uint32_t len);
static void video_enc_wa1_close(video_enc_context_t *context);
static neon_status_t video_enc_end_sequence(neon_video_enc_handle_t *henc, video_enc_context_t *context);
static neon_status_t video_dec_not_supported(neon_video_dec_handle_t *hdec);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc neon_video_enc_get_default_config */
void neon_video_enc_get_default_config(neon_video_enc_config_t *config) {
    struct h264enc_cfg cfg;

    if (config == NULL) {
        return;
    }
    /* Start from the h264enc defaults so that both stay in step. */
    h264enc_cfg_init(&cfg, VIDEO_DEFAULT_WIDTH, VIDEO_DEFAULT_VISIBLE_HEIGHT);
    memset(config, 0, sizeof(*config));
    config->codec = NEON_VIDEO_CODEC_H264;
    config->width = cfg.width;
    config->height = cfg.height;
    config->crop_bottom = cfg.crop_bottom * 2U;
    config->frame_rate_fps = VIDEO_DEFAULT_FRAME_RATE;
    config->qp = cfg.qp;
    config->gop_m = cfg.gop_m;
    config->gop_n = cfg.gop_n;
    config->sequence_frames = NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES;
    config->deblocking_enable = ((cfg.dfcon & H264ENC_DFCON_ENABLE) != 0U) ? 1U : 0U;
    config->deblocking_alpha = VIDEO_DFCON_ALPHA(cfg.dfcon);
    config->deblocking_beta = VIDEO_DFCON_BETA(cfg.dfcon);
    config->timeout_ms = cfg.timeout_us / VIDEO_US_PER_MS;
}

/** @copydoc neon_video_enc_calculate_buffers */
neon_status_t neon_video_enc_calculate_buffers(const neon_video_enc_config_t *config, neon_video_enc_buffers_t *buffers) {
    if (config == NULL || buffers == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (config->codec != NEON_VIDEO_CODEC_H264) {
        return NEON_NOT_SUPPORTED;
    }
    if (video_enc_size_valid(config->width, config->height) == 0U) {
        return NEON_INVALID_PARAM;
    }
    buffers->frame_size_bytes = h264enc_frame_bytes(config->width, config->height);
    buffers->frame_stride_bytes = h264enc_cmb_stride(config->width, config->height);
    buffers->reference_size_bytes = h264enc_refm_bytes(config->width, config->height);
    buffers->output_size_bytes = h264enc_nal_cap_bytes(config->width, config->height);
    buffers->hold_size_bytes = h264enc_wa1_hold_bytes(buffers->output_size_bytes - H264ENC_NAL_SLACK);
    return NEON_OK;
}

/** @copydoc neon_video_enc_init */
neon_status_t neon_video_enc_init(neon_video_enc_handle_t *henc, neon_video_t instance) {
    video_enc_context_t *context;
    uint32_t index = (uint32_t)instance - (uint32_t)NEON_VIDEO_ENC0;
    int result;

    if (henc == NULL || index >= NEON_VIDEO_ENC_INSTANCE_COUNT) {
        return NEON_INVALID_PARAM;
    }
    context = &video_enc_contexts[index];
    if (context->owner != NULL) {
        /* The handle may be uninitialized storage, or the owner itself: leave it unchanged. */
        return NEON_BUSY;
    }
    memset(context, 0, sizeof(*context));
    henc->instance = instance;
    henc->state = NEON_VIDEO_ENC_STATE_RESET;
    henc->error_code = NEON_VIDEO_ERROR_NONE;
    henc->private_context = 0U;
    if (h264enc_hal_neon_fx1_init(&context->hal, &context->neon, video_enc_reg_base[index],
                                  video_enc_dma_base[index]) != 0) {
        return video_enc_fail(henc, NEON_ERROR, NEON_VIDEO_ERROR_INTERNAL);
    }
    result = h264enc_init(&context->encoder, &context->hal);
    if (result != H264ENC_OK) {
        return video_enc_result(henc, NULL, result);
    }
    context->owner = henc;
    henc->private_context = VIDEO_ENC_HANDLE_MAGIC;
    video_enc_sync_state(henc, context);
    return NEON_OK;
}

/** @copydoc neon_video_enc_deinit */
neon_status_t neon_video_enc_deinit(neon_video_enc_handle_t *henc) {
    video_enc_context_t *context = video_enc_context(henc);
    neon_status_t status;

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    status = video_enc_end_sequence(henc, context);
    context->owner = NULL;
    henc->private_context = 0U;
    henc->state = NEON_VIDEO_ENC_STATE_RESET;
    return status;
}

/** @copydoc neon_video_enc_set_config */
neon_status_t neon_video_enc_set_config(neon_video_enc_handle_t *henc, const neon_video_enc_config_t *config) {
    video_enc_context_t *context = video_enc_context(henc);
    struct h264enc_cfg cfg;
    neon_status_t status;
    uint32_t index;
    uint32_t end;
    int result;

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (config == NULL) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    }
    if (context->encoder.state > H264ENC_STATE_CONFIGURED) {
        return video_enc_fail(henc, NEON_BUSY, NEON_VIDEO_ERROR_STATE);
    }
    status = video_enc_map_config(config, &cfg);
    if (status != NEON_OK) {
        return video_enc_fail(henc, status,
                              (status == NEON_NOT_SUPPORTED) ? NEON_VIDEO_ERROR_NOT_SUPPORTED : NEON_VIDEO_ERROR_CONFIG);
    }
    if (config->reference_addr == 0U || config->reference_size_bytes < h264enc_refm_bytes(cfg.width, cfg.height) ||
        (config->hold_buffer != NULL && config->hold_size_bytes == 0U)) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    }
    if ((config->reference_addr % NEON_VIDEO_ENC_REFERENCE_ALIGN_BYTES) != 0U) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_ALIGNMENT);
    }
    /* Same rule as h264enc_hal_neon_fx1_add_region(), checked first so that a failure keeps the old setup. */
    index = (uint32_t)henc->instance - (uint32_t)NEON_VIDEO_ENC0;
    end = config->reference_addr + config->reference_size_bytes;
    if (config->reference_addr < video_enc_dma_base[index] || (end < config->reference_addr && end != 0U)) {
        return video_enc_fail(henc, NEON_NOT_MAPPED, NEON_VIDEO_ERROR_MEMORY);
    }

    /* Rebuild the HAL: the reference area is its only DMA region (h264enc clears it at every start). */
    if (h264enc_hal_neon_fx1_init(&context->hal, &context->neon, video_enc_reg_base[index],
                                  video_enc_dma_base[index]) != 0 ||
        h264enc_hal_neon_fx1_add_region(&context->neon, config->reference_addr, config->reference_size_bytes) != 0) {
        context->configured = 0U;
        return video_enc_fail(henc, NEON_ERROR, NEON_VIDEO_ERROR_INTERNAL);
    }
    h264enc_hal_neon_fx1_set_yield(&context->neon, config->yield_callback, config->yield_context);
    if (h264enc_hal_neon_fx1_set_irq(&context->hal, &context->neon, config->irq_arm, config->irq_wait,
                                     config->irq_context) != 0) {
        context->configured = 0U;
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    }

    result = h264enc_config(&context->encoder, &cfg);
    if (result != H264ENC_OK) {
        context->configured = 0U;
        return video_enc_result(henc, context, result);
    }
    context->config = *config;
    context->frame_bytes = h264enc_frame_bytes(cfg.width, cfg.height);
    context->configured = 1U;
    video_enc_sync_state(henc, context);
    return NEON_OK;
}

/** @copydoc neon_video_enc_get_config */
neon_status_t neon_video_enc_get_config(const neon_video_enc_handle_t *henc, neon_video_enc_config_t *config) {
    const video_enc_context_t *context = video_enc_context(henc);

    if (context == NULL || config == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (context->configured == 0U) {
        return NEON_ERROR;
    }
    *config = context->config;
    return NEON_OK;
}

/** @copydoc neon_video_enc_register_callback */
neon_status_t neon_video_enc_register_callback(neon_video_enc_handle_t *henc, neon_video_enc_output_callback_t callback,
                                               void *context) {
    video_enc_context_t *enc = video_enc_context(henc);

    if (enc == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (enc->encoder.state > H264ENC_STATE_CONFIGURED) {
        return video_enc_fail(henc, NEON_BUSY, NEON_VIDEO_ERROR_STATE);
    }
    enc->callback = callback;
    enc->callback_context = context;
    return NEON_OK;
}

/** @copydoc neon_video_enc_start */
neon_status_t neon_video_enc_start(neon_video_enc_handle_t *henc) {
    video_enc_context_t *context = video_enc_context(henc);
    neon_status_t status;
    int result;

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (context->configured == 0U) {
        return video_enc_fail(henc, NEON_ERROR, NEON_VIDEO_ERROR_STATE);
    }
    if (context->encoder.state == H264ENC_STATE_RUNNING) {
        return video_enc_fail(henc, NEON_BUSY, NEON_VIDEO_ERROR_STATE);
    }
    if (context->encoder.state > H264ENC_STATE_CONFIGURED) {
        status = video_enc_end_sequence(henc, context); /* DONE or ERROR: finish the previous sequence. */
        if (status != NEON_OK) {
            return status;
        }
    }
    result = h264enc_start(&context->encoder,
                           h264enc_hal_neon_fx1_dma(&context->neon, context->config.reference_addr));
    if (result != H264ENC_OK) {
        return video_enc_result(henc, context, result);
    }
    if (context->callback != NULL) {
        (void)h264enc_wa1_init(&context->wa1, context->config.hold_buffer, context->config.hold_size_bytes,
                               H264ENC_WA1_F_DEFAULT, video_enc_emit, context);
        context->wa1_active = 1U;
    }
    context->stats.sequences++;
    video_enc_sync_state(henc, context);
    return NEON_OK;
}

/** @copydoc neon_video_enc_get_next_frame */
neon_status_t neon_video_enc_get_next_frame(neon_video_enc_handle_t *henc, neon_video_enc_frame_order_t *order) {
    video_enc_context_t *context = video_enc_context(henc);
    struct h264enc_frame_info frame;
    int result;

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (order == NULL) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    }
    result = h264enc_next_frame(&context->encoder, &frame);
    if (result != H264ENC_OK) {
        return video_enc_result(henc, NULL, result);
    }
    video_enc_order(order, &frame);
    return NEON_OK;
}

/** @copydoc neon_video_enc_get_frame_type */
neon_video_frame_type_t neon_video_enc_get_frame_type(neon_video_enc_handle_t *henc, uint32_t encode_index) {
    video_enc_context_t *context = video_enc_context(henc);

    if (context == NULL) {
        return NEON_VIDEO_FRAME_TYPE_NONE;
    }
    return video_frame_type(h264enc_frame_type(&context->encoder, encode_index));
}

/** @copydoc neon_video_enc_encode_frame */
neon_status_t neon_video_enc_encode_frame(neon_video_enc_handle_t *henc, uint32_t input_addr, uint32_t output_addr,
                                          uint32_t output_size_bytes, neon_video_enc_frame_info_t *info) {
    video_enc_context_t *context = video_enc_context(henc);
    neon_video_enc_frame_info_t local;
    neon_video_error_t output_error = NEON_VIDEO_ERROR_NONE;
    struct h264enc_frame_info frame;
    struct h264enc_frame_stats st;
    uint32_t dma_base;
    int result;

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    if (info == NULL) {
        info = &local;
    }
    memset(info, 0, sizeof(*info));
    result = h264enc_next_frame(&context->encoder, &frame);
    if (result != H264ENC_OK) {
        return video_enc_result(henc, NULL, result);
    }
    dma_base = context->neon.dma_base;
    if (input_addr == 0U || output_addr == 0U || output_size_bytes == 0U || input_addr < dma_base ||
        output_addr < dma_base || output_addr + output_size_bytes < output_addr) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_PARAM);
    }
    /* Also keeps H264ENC_NAL_KEEP (0xFFFFFFFF), which h264enc reads as "keep the NAL pointer", out. */
    if ((input_addr % NEON_VIDEO_ENC_INPUT_ALIGN_BYTES) != 0U || (output_addr % NEON_VIDEO_ENC_OUTPUT_ALIGN_BYTES) != 0U) {
        return video_enc_fail(henc, NEON_INVALID_PARAM, NEON_VIDEO_ERROR_ALIGNMENT);
    }

    /* The encoder reads the input frame and writes the output buffer; the CPU (WA1) reads it afterwards. */
    fx1_dma_prepare((const volatile void *)(uintptr_t)input_addr, context->frame_bytes, FX1_DMA_TO_DEVICE);
    fx1_dma_prepare((const volatile void *)(uintptr_t)output_addr, output_size_bytes, FX1_DMA_FROM_DEVICE);
    result = h264enc_encode_frame(&context->encoder, h264enc_hal_neon_fx1_dma(&context->neon, input_addr),
                                  h264enc_hal_neon_fx1_dma(&context->neon, output_addr), output_size_bytes,
                                  (int)frame.final, &st);
    fx1_dma_complete((const volatile void *)(uintptr_t)output_addr, output_size_bytes, FX1_DMA_FROM_DEVICE);
    fx1_dma_complete((const volatile void *)(uintptr_t)input_addr, context->frame_bytes, FX1_DMA_TO_DEVICE);
    if (result != H264ENC_OK) {
        return video_enc_result(henc, context, result);
    }

    video_enc_order(&info->order, &frame);
    info->size_bytes = st.nal_bytes;
    if (st.perf_valid != 0U) {
        info->cycles = st.cycles;
        info->memory_wait_cycles = st.mem_wait;
        info->memory_read_bytes = st.rd_bytes;
        info->memory_write_bytes = st.wr_bytes;
        info->flags |= NEON_VIDEO_ENC_FRAME_FLAG_PERF_VALID;
        context->stats.last_cycles = st.cycles;
        if (st.cycles > context->stats.max_cycles) {
            context->stats.max_cycles = st.cycles;
        }
    }
    if ((st.flags & H264ENC_FRAME_SLACK_LOW) != 0U) {
        info->flags |= NEON_VIDEO_ENC_FRAME_FLAG_SLACK_LOW;
        context->stats.wa3_slack_low++;
    }
    info->timestamp_90khz = video_timestamp_90khz(frame.display, context->config.frame_rate_fps);

    context->stats.frames++;
    context->stats.raw_bytes += st.nal_bytes;
    if (st.nal_bytes > context->stats.max_size_bytes) {
        context->stats.max_size_bytes = st.nal_bytes;
    }
    if (info->order.frame_type == NEON_VIDEO_FRAME_TYPE_I) {
        context->stats.frames_i++;
    } else if (info->order.frame_type == NEON_VIDEO_FRAME_TYPE_P) {
        context->stats.frames_p++;
    } else if (info->order.frame_type == NEON_VIDEO_FRAME_TYPE_B) {
        context->stats.frames_b++;
    }

    if (context->wa1_active != 0U) {
        /* WA1 reads the chunk in place (and copies it into the hold buffer, if any). */
        context->callback_failed = 0U;
        result = h264enc_wa1_push(&context->wa1, (const uint8_t *)(uintptr_t)output_addr, st.nal_bytes, frame.type);
        if (result == H264ENC_WA1_REPAIRED) {
            info->flags |= NEON_VIDEO_ENC_FRAME_FLAG_REPAIRED;
        } else if (result == H264ENC_WA1_BAD) {
            info->flags |= NEON_VIDEO_ENC_FRAME_FLAG_UNREPAIRED;
        } else if (result == H264ENC_ERR_NOSPACE) {
            info->flags |= NEON_VIDEO_ENC_FRAME_FLAG_UNCHECKED;
            context->stats.wa1_unchecked++;
            output_error = NEON_VIDEO_ERROR_HOLD_BUFFER;
        }
        if (context->encoder.state == H264ENC_STATE_DONE) {
            /* Last frame (with the end-of-stream NAL): deliver it now rather than at stop. */
            (void)h264enc_wa1_finish(&context->wa1);
            video_enc_wa1_close(context);
        }
        if (context->callback_failed != 0U) {
            output_error = NEON_VIDEO_ERROR_CALLBACK;
        }
    }
    video_enc_sync_state(henc, context);
    if (output_error != NEON_VIDEO_ERROR_NONE) {
        video_enc_count_error(context, output_error);
        return video_enc_fail(henc, NEON_ERROR, output_error);
    }
    return NEON_OK;
}

/** @copydoc neon_video_enc_stop */
neon_status_t neon_video_enc_stop(neon_video_enc_handle_t *henc) {
    video_enc_context_t *context = video_enc_context(henc);

    if (context == NULL) {
        return NEON_INVALID_PARAM;
    }
    return video_enc_end_sequence(henc, context);
}

/** @copydoc neon_video_enc_get_stats */
neon_status_t neon_video_enc_get_stats(const neon_video_enc_handle_t *henc, neon_video_enc_stats_t *stats) {
    const video_enc_context_t *context = video_enc_context(henc);

    if (context == NULL || stats == NULL) {
        return NEON_INVALID_PARAM;
    }
    *stats = context->stats;
    if (context->wa1_active != 0U) {
        stats->wa1_repaired += context->wa1.repaired;
        stats->wa1_unrepaired += context->wa1.bad;
        stats->wa1_trimmed += context->wa1.trimmed;
    }
    return NEON_OK;
}

/** @copydoc neon_video_enc_get_state */
neon_video_enc_state_t neon_video_enc_get_state(const neon_video_enc_handle_t *henc) {
    return (henc == NULL) ? NEON_VIDEO_ENC_STATE_RESET : henc->state;
}

/** @copydoc neon_video_enc_get_error */
neon_video_error_t neon_video_enc_get_error(const neon_video_enc_handle_t *henc) {
    return (henc == NULL) ? NEON_VIDEO_ERROR_NONE : henc->error_code;
}

/** @copydoc neon_video_enc_clear_error */
void neon_video_enc_clear_error(neon_video_enc_handle_t *henc) {
    if (henc != NULL) {
        henc->error_code = NEON_VIDEO_ERROR_NONE;
    }
}

/** @copydoc neon_video_dec_get_default_config */
void neon_video_dec_get_default_config(neon_video_dec_config_t *config) {
    if (config == NULL) {
        return;
    }
    config->codec = NEON_VIDEO_CODEC_H264;
    config->max_width = VIDEO_DEC_DEFAULT_WIDTH;
    config->max_height = VIDEO_DEC_DEFAULT_HEIGHT;
}

/** @copydoc neon_video_dec_init */
neon_status_t neon_video_dec_init(neon_video_dec_handle_t *hdec, neon_video_t instance) {
    if (hdec != NULL) {
        hdec->instance = instance;
        hdec->private_context = 0U;
    }
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_deinit */
neon_status_t neon_video_dec_deinit(neon_video_dec_handle_t *hdec) {
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_set_config */
neon_status_t neon_video_dec_set_config(neon_video_dec_handle_t *hdec, const neon_video_dec_config_t *config) {
    (void)config;
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_start */
neon_status_t neon_video_dec_start(neon_video_dec_handle_t *hdec) {
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_decode_frame */
neon_status_t neon_video_dec_decode_frame(neon_video_dec_handle_t *hdec, uint32_t input_addr, uint32_t input_size_bytes,
                                          uint32_t output_addr, uint32_t output_size_bytes,
                                          neon_video_dec_frame_info_t *info) {
    (void)input_addr;
    (void)input_size_bytes;
    (void)output_addr;
    (void)output_size_bytes;
    if (info != NULL) {
        memset(info, 0, sizeof(*info));
    }
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_stop */
neon_status_t neon_video_dec_stop(neon_video_dec_handle_t *hdec) {
    return video_dec_not_supported(hdec);
}

/** @copydoc neon_video_dec_get_state */
neon_video_dec_state_t neon_video_dec_get_state(const neon_video_dec_handle_t *hdec) {
    (void)hdec;
    return NEON_VIDEO_DEC_STATE_RESET;
}

/** @copydoc neon_video_status_to_string */
const char *neon_video_status_to_string(neon_status_t status) {
    switch (status) {
    case NEON_OK:
        return "NEON_OK";
    case NEON_ERROR:
        return "NEON_ERROR";
    case NEON_BUSY:
        return "NEON_BUSY";
    case NEON_TIMEOUT:
        return "NEON_TIMEOUT";
    case NEON_INVALID_PARAM:
        return "NEON_INVALID_PARAM";
    case NEON_NOT_SUPPORTED:
        return "NEON_NOT_SUPPORTED";
    case NEON_LOCKED:
        return "NEON_LOCKED";
    case NEON_NOT_MAPPED:
        return "NEON_NOT_MAPPED";
    default:
        return "NEON_UNKNOWN_STATUS";
    }
}

/** @copydoc neon_video_error_to_string */
const char *neon_video_error_to_string(neon_video_error_t error) {
    uint32_t index = (uint32_t)error;

    if (index >= (uint32_t)(sizeof(video_error_names) / sizeof(video_error_names[0]))) {
        return "unknown error";
    }
    return video_error_names[index];
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* Backend context of an initialized handle, or NULL (NULL, never initialized, deinitialized, not owner). */
static video_enc_context_t *video_enc_context(const neon_video_enc_handle_t *henc) {
    uint32_t index;

    if (henc == NULL || henc->private_context != VIDEO_ENC_HANDLE_MAGIC) {
        return NULL;
    }
    index = (uint32_t)henc->instance - (uint32_t)NEON_VIDEO_ENC0;
    if (index >= NEON_VIDEO_ENC_INSTANCE_COUNT || video_enc_contexts[index].owner != henc) {
        return NULL;
    }
    return &video_enc_contexts[index];
}

static neon_status_t video_enc_fail(neon_video_enc_handle_t *henc, neon_status_t status, neon_video_error_t error) {
    henc->error_code = error;
    return status;
}

/* Maps an h264enc result, stores the error and, with a context, counts it and updates the state. */
static neon_status_t video_enc_result(neon_video_enc_handle_t *henc, video_enc_context_t *context, int result) {
    video_result_map_t map = {NEON_ERROR, NEON_VIDEO_ERROR_INTERNAL};
    uint32_t index = (result <= 0) ? (uint32_t)(-result) : 0xFFFFFFFFU;

    if (index < (uint32_t)(sizeof(video_result_map) / sizeof(video_result_map[0]))) {
        map = video_result_map[index];
    }
    if (context != NULL) {
        video_enc_count_error(context, map.error);
        video_enc_sync_state(henc, context);
    }
    if (map.status == NEON_OK) {
        return NEON_OK;
    }
    return video_enc_fail(henc, map.status, map.error);
}

/* stats.errors counts encoder and output failures, not argument or state errors. */
static void video_enc_count_error(video_enc_context_t *context, neon_video_error_t error) {
    switch (error) {
    case NEON_VIDEO_ERROR_NONE:
    case NEON_VIDEO_ERROR_PARAM:
    case NEON_VIDEO_ERROR_CONFIG:
    case NEON_VIDEO_ERROR_STATE:
    case NEON_VIDEO_ERROR_ALIGNMENT:
    case NEON_VIDEO_ERROR_SEQUENCE_DONE:
    case NEON_VIDEO_ERROR_NOT_SUPPORTED:
        break;
    default:
        context->stats.errors++;
        break;
    }
}

static void video_enc_sync_state(neon_video_enc_handle_t *henc, const video_enc_context_t *context) {
    switch (context->encoder.state) {
    case H264ENC_STATE_INIT:
        henc->state = NEON_VIDEO_ENC_STATE_INITIALIZED;
        break;
    case H264ENC_STATE_CONFIGURED:
        henc->state = NEON_VIDEO_ENC_STATE_READY;
        break;
    case H264ENC_STATE_RUNNING:
        henc->state = NEON_VIDEO_ENC_STATE_RUNNING;
        break;
    case H264ENC_STATE_DONE:
        henc->state = NEON_VIDEO_ENC_STATE_DONE;
        break;
    case H264ENC_STATE_ERROR:
        henc->state = NEON_VIDEO_ENC_STATE_ERROR;
        break;
    default:
        henc->state = NEON_VIDEO_ENC_STATE_RESET;
        break;
    }
}

static uint8_t video_enc_size_valid(uint32_t width, uint32_t height) {
    return (uint8_t)((width % NEON_VIDEO_ENC_SIZE_ALIGN) == 0U && (height % NEON_VIDEO_ENC_SIZE_ALIGN) == 0U &&
                     width >= NEON_VIDEO_ENC_MIN_SIZE && height >= NEON_VIDEO_ENC_MIN_SIZE &&
                     width <= NEON_VIDEO_ENC_MAX_SIZE && height <= NEON_VIDEO_ENC_MAX_SIZE);
}

/* Public configuration -> struct h264enc_cfg; h264enc_cfg_check() has the last word. */
static neon_status_t video_enc_map_config(const neon_video_enc_config_t *config, struct h264enc_cfg *cfg) {
    if (config->codec != NEON_VIDEO_CODEC_H264) {
        return NEON_NOT_SUPPORTED;
    }
    if ((config->crop_bottom % 2U) != 0U || config->crop_bottom > NEON_VIDEO_ENC_MAX_CROP_BOTTOM ||
        config->frame_rate_fps == 0U || config->frame_rate_fps > NEON_VIDEO_ENC_MAX_FRAME_RATE ||
        config->deblocking_enable > 1U || config->deblocking_alpha > NEON_VIDEO_ENC_MAX_DEBLOCKING_OFFSET ||
        config->deblocking_beta > NEON_VIDEO_ENC_MAX_DEBLOCKING_OFFSET ||
        config->timeout_ms > NEON_VIDEO_ENC_MAX_TIMEOUT_MS) {
        return NEON_INVALID_PARAM;
    }
    h264enc_cfg_init(cfg, config->width, config->height);
    cfg->width = config->width;
    cfg->height = config->height;
    cfg->crop_bottom = config->crop_bottom / 2U; /* SPS frame_crop_bottom_offset: 2-row units in 4:2:0. */
    cfg->qp = config->qp;
    cfg->gop_m = config->gop_m;
    cfg->gop_n = config->gop_n;
    cfg->frames = config->sequence_frames;
    cfg->dfcon = H264ENC_DFCON(config->deblocking_enable, config->deblocking_alpha, config->deblocking_beta);
    /* Completion interrupt when the caller gives both hooks (the image routes it), else STAT polling. */
    cfg->use_irq = (config->irq_arm != NULL && config->irq_wait != NULL) ? 1U : 0U;
    cfg->timeout_us = config->timeout_ms * VIDEO_US_PER_MS; /* 0: the h264enc default (2 s). */
    cfg->slice_qp_delta = 0U;
    return (h264enc_cfg_check(cfg) == H264ENC_CFG_OK) ? NEON_OK : NEON_INVALID_PARAM;
}

static neon_video_frame_type_t video_frame_type(char type) {
    switch (type) {
    case 'I':
        return NEON_VIDEO_FRAME_TYPE_I;
    case 'P':
        return NEON_VIDEO_FRAME_TYPE_P;
    case 'B':
        return NEON_VIDEO_FRAME_TYPE_B;
    default:
        return NEON_VIDEO_FRAME_TYPE_NONE;
    }
}

static void video_enc_order(neon_video_enc_frame_order_t *order, const struct h264enc_frame_info *frame) {
    order->encode_index = frame->index;
    order->display_index = frame->display;
    order->frame_type = video_frame_type(frame->type);
    order->last_frame = frame->final;
}

/* display_index * 90000 / fps with 32-bit arithmetic; the result wraps modulo 2^32 like RTP time. */
static uint32_t video_timestamp_90khz(uint32_t display_index, uint32_t frame_rate_fps) {
    return (display_index / frame_rate_fps) * VIDEO_TIMESTAMP_HZ +
           ((display_index % frame_rate_fps) * VIDEO_TIMESTAMP_HZ) / frame_rate_fps;
}

/* WA1 output -> application callback (h264enc_emit_fn). */
static int video_enc_emit(void *ctx, const uint8_t *data, uint32_t len) {
    video_enc_context_t *context = (video_enc_context_t *)ctx;

    context->stats.output_bytes += len;
    if (context->callback != NULL && context->callback(context->callback_context, data, len) != NEON_OK) {
        context->callback_failed = 1U;
        return 1;
    }
    return 0;
}

/* Adds the WA1 counters of the finished sequence to the totals. */
static void video_enc_wa1_close(video_enc_context_t *context) {
    context->stats.wa1_repaired += context->wa1.repaired;
    context->stats.wa1_unrepaired += context->wa1.bad;
    context->stats.wa1_trimmed += context->wa1.trimmed;
    context->wa1_active = 0U;
}

/* Delivers the held output, then disables the encoder if a sequence was started. */
static neon_status_t video_enc_end_sequence(neon_video_enc_handle_t *henc, video_enc_context_t *context) {
    neon_status_t status = NEON_OK;
    int result;

    if (context->wa1_active != 0U) {
        context->callback_failed = 0U;
        (void)h264enc_wa1_finish(&context->wa1);
        video_enc_wa1_close(context);
        if (context->callback_failed != 0U) {
            video_enc_count_error(context, NEON_VIDEO_ERROR_CALLBACK);
            status = video_enc_fail(henc, NEON_ERROR, NEON_VIDEO_ERROR_CALLBACK);
        }
    }
    if (context->encoder.state > H264ENC_STATE_CONFIGURED) {
        result = h264enc_stop(&context->encoder);
        if (result != H264ENC_OK) {
            status = video_enc_result(henc, context, result);
        }
    }
    video_enc_sync_state(henc, context);
    return status;
}

static neon_status_t video_dec_not_supported(neon_video_dec_handle_t *hdec) {
    if (hdec != NULL) {
        hdec->state = NEON_VIDEO_DEC_STATE_RESET;
        hdec->error_code = NEON_VIDEO_ERROR_NOT_SUPPORTED;
    }
    return NEON_NOT_SUPPORTED;
}
