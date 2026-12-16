/**
 * @file neon_video.h
 * @brief Public declarations for the video codecs (H.264 encoder, decoder placeholder).
 * @details
 * * NEON_VIDEO - Neon handle API for the FX1 video codecs.
 *
 * Encoder: the SISLAB H.264 2.4.0 hardware encoder (main profile, CAVLC, progressive I420 8-bit in,
 * Annex-B out), driven frame by frame: one neon_video_enc_encode_frame() call is one activation of the
 * encoder on one source frame. The backend is a thin wrapper over the h264enc driver
 * (video/encode/h264enc.h) and its Neon FX1 HAL (h264enc_hal_neon_fx1); the encoder logic is not
 * duplicated here. Known hardware issues are handled inside:
 *   - WA1 (NAL boundary bug): with an output callback, every frame's output goes through the h264enc WA1
 *     repair and the callback receives the repaired Annex-B stream. Without a callback the raw output is
 *     left in the output buffer and the caller must repair it (h264enc_workaround.h).
 *   - WA2 (state leak between sequences): soft reset at every neon_video_enc_start().
 *   - WA3 (NAL DMA overrun): every output buffer needs NEON_VIDEO_ENC_OUTPUT_SLACK_BYTES free after the
 *     data of a frame; neon_video_enc_calculate_buffers() includes it.
 *
 * Decoder: declared with the same handle pattern, but no FX1 platform has a decoder yet. Every decoder
 * function returns NEON_NOT_SUPPORTED (neon_video_dec_get_state() returns NEON_VIDEO_DEC_STATE_RESET).
 *
 * Addresses are 32-bit CPU addresses. The backend converts them to encoder DMA addresses
 * (NEON_VIDEO_ENC0_DMA_BASE) and does the fx1_dma_prepare()/fx1_dma_complete() calls for the input and
 * output buffers of each frame.
 * @note The encoder is polled by default. Every call is for task context and blocks at most for the
 * configured per-frame timeout; a yield callback lets a FreeRTOS task sleep between register polls. On an
 * image that routes the encoder interrupt (FX1 FPGA camera Profile 1: PLIC source FX1_FPGA_IRQ_H264) the
 * irq_arm/irq_wait callbacks let the task sleep until the frame is done instead. One task owns a handle;
 * calls are not ISR-safe.
 */

#ifndef __NEON_VIDEO_H__
#define __NEON_VIDEO_H__

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdint.h>
#include "neon_types.h"
#include "video/neon_video_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/*==================================================================================================
*                                        DEFINES AND MACROS
==================================================================================================*/
/* Encoder limits. */
#define NEON_VIDEO_ENC_MIN_SIZE 48U                   /* Smallest coded width/height in pixels. */
#define NEON_VIDEO_ENC_MAX_SIZE 2032U                 /* Largest coded width/height (11-bit FMSIZE fields). */
#define NEON_VIDEO_ENC_SIZE_ALIGN 16U                 /* Coded width/height are multiples of this. */
#define NEON_VIDEO_ENC_MAX_QP 51U
#define NEON_VIDEO_ENC_MAX_CROP_BOTTOM 14U            /* Rows; even values only. */
#define NEON_VIDEO_ENC_MAX_GOP_M 15U
#define NEON_VIDEO_ENC_MAX_SEQUENCE_FRAMES 65535U
#define NEON_VIDEO_ENC_MAX_FRAME_RATE 240U
#define NEON_VIDEO_ENC_MAX_DEBLOCKING_OFFSET 31U       /* DFCON alpha/beta fields are 5 bits. */
#define NEON_VIDEO_ENC_MAX_TIMEOUT_MS 4294967U
#define NEON_VIDEO_ENC_DEFAULT_TIMEOUT_MS 2000U       /* Per-frame timeout when timeout_ms is 0. */

/* Buffer rules. Recommended: 4 KiB alignment for input frames and the reference area, 64 bytes for output. */
#define NEON_VIDEO_ENC_INPUT_ALIGN_BYTES 16U
#define NEON_VIDEO_ENC_REFERENCE_ALIGN_BYTES 16U
#define NEON_VIDEO_ENC_OUTPUT_ALIGN_BYTES 4U
/* Free bytes every output buffer needs after the data of a frame (WA3: one maximum AXI4 burst). */
#define NEON_VIDEO_ENC_OUTPUT_SLACK_BYTES 1024U

/* GOP presets (gop_m, gop_n). gop_m is the I-to-I distance, gop_n the reference (I/P) spacing. */
#define NEON_VIDEO_ENC_GOP_I_ONLY_M 1U /* I I I ... */
#define NEON_VIDEO_ENC_GOP_I_ONLY_N 1U
#define NEON_VIDEO_ENC_GOP_IP_M 2U     /* I P I P ... */
#define NEON_VIDEO_ENC_GOP_IP_N 2U
#define NEON_VIDEO_ENC_GOP_IPB_M 4U    /* I P B P I ... */
#define NEON_VIDEO_ENC_GOP_IPB_N 2U

/* neon_video_enc_frame_info_t.flags */
#define NEON_VIDEO_ENC_FRAME_FLAG_PERF_VALID (1UL << 0)     /* cycles and memory counters belong to this frame. */
#define NEON_VIDEO_ENC_FRAME_FLAG_SLACK_LOW (1UL << 1)      /* size_bytes + slack > output_size_bytes: the WA3
                                                             * overrun may have written past the buffer. */
#define NEON_VIDEO_ENC_FRAME_FLAG_REPAIRED (1UL << 2)       /* WA1 repaired the boundary before this frame. */
#define NEON_VIDEO_ENC_FRAME_FLAG_UNREPAIRED (1UL << 3)     /* WA1 found a broken boundary it could not repair. */
#define NEON_VIDEO_ENC_FRAME_FLAG_UNCHECKED (1UL << 4)      /* Larger than the hold buffer: delivered as is. */

/*==================================================================================================
*                                  STRUCTURES AND OTHER TYPEDEFS
==================================================================================================*/
typedef enum {
    NEON_VIDEO_CODEC_H264 = 0,
    NEON_VIDEO_CODEC_H265 = 1, /* Reserved: no H.265 codec yet (NEON_NOT_SUPPORTED). */
} neon_video_codec_t;

typedef enum {
    NEON_VIDEO_FRAME_TYPE_NONE = 0, /* Invalid index or no frame. */
    NEON_VIDEO_FRAME_TYPE_I = 1,    /* Intra (IDR) frame. */
    NEON_VIDEO_FRAME_TYPE_P = 2,
    NEON_VIDEO_FRAME_TYPE_B = 3,
} neon_video_frame_type_t;

/** Cause of the last failed call, from neon_video_enc_get_error(). */
typedef enum {
    NEON_VIDEO_ERROR_NONE = 0,
    NEON_VIDEO_ERROR_PARAM = 1,          /* NULL pointer, unknown instance or invalid argument. */
    NEON_VIDEO_ERROR_CONFIG = 2,         /* Configuration rejected (size, QP, GOP, crop, deblocking, ...). */
    NEON_VIDEO_ERROR_STATE = 3,          /* Call not allowed in the current state. */
    NEON_VIDEO_ERROR_ALIGNMENT = 4,      /* Buffer address not aligned. */
    NEON_VIDEO_ERROR_MEMORY = 5,         /* Reference area not accessible (below the DMA base, wraps). */
    NEON_VIDEO_ERROR_RESET = 6,          /* Soft reset before the sequence failed. */
    NEON_VIDEO_ERROR_BUSY_STUCK = 7,     /* The encoder stayed busy after it was disabled. */
    NEON_VIDEO_ERROR_HARDWARE = 8,       /* The encoder reported an error. */
    NEON_VIDEO_ERROR_TIMEOUT = 9,        /* No completion within timeout_ms. */
    NEON_VIDEO_ERROR_OUTPUT_SIZE = 10,   /* Output empty or larger than output_size_bytes. */
    NEON_VIDEO_ERROR_HOLD_BUFFER = 11,   /* Output larger than the hold buffer: delivered without WA1 repair. */
    NEON_VIDEO_ERROR_CALLBACK = 12,      /* The output callback returned an error. */
    NEON_VIDEO_ERROR_SEQUENCE_DONE = 13, /* The sequence is complete: stop, or start a new one. */
    NEON_VIDEO_ERROR_INTERNAL = 14,      /* HAL setup or interrupt wait failed. */
    NEON_VIDEO_ERROR_NOT_SUPPORTED = 15, /* Codec or function not available (every decoder function). */
} neon_video_error_t;

typedef enum {
    NEON_VIDEO_ENC_STATE_RESET = 0,       /* Not initialized, or deinitialized. */
    NEON_VIDEO_ENC_STATE_INITIALIZED = 1, /* Instance owned, no configuration yet. */
    NEON_VIDEO_ENC_STATE_READY = 2,       /* Configured, no sequence running. */
    NEON_VIDEO_ENC_STATE_RUNNING = 3,     /* Sequence started, frames pending. */
    NEON_VIDEO_ENC_STATE_DONE = 4,        /* The last frame of the sequence was encoded. */
    NEON_VIDEO_ENC_STATE_ERROR = 5,       /* A frame failed; stop, or start a new sequence. */
} neon_video_enc_state_t;

/**
 * @brief Repaired output of the encoder (Annex-B bytes, any length, not aligned to NAL units).
 * @details Called from neon_video_enc_encode_frame() and neon_video_enc_stop(); data is valid only during
 * the call. WA1 holds one frame back, so the bytes of frame k arrive while frame k + 1 is delivered, and
 * the last frame of a sequence when it is encoded or at neon_video_enc_stop().
 * @return NEON_OK, or an error: the encode call then reports NEON_VIDEO_ERROR_CALLBACK.
 */
typedef neon_status_t (*neon_video_enc_output_callback_t)(void *context, const uint8_t *data, uint32_t size_bytes);

/**
 * @brief Wait hook called between register polls (e.g. vTaskDelay of at least one tick).
 * @details delay_us is 0 between polls (yield briefly) or the wait the driver needs in microseconds.
 */
typedef void (*neon_video_enc_yield_callback_t)(void *context, uint32_t delay_us);

/**
 * @brief Encoder interrupt, arm: let the next completion interrupt reach the waiting task (e.g. clear a
 *        stale task notification). Called before each activation and again after an early wake-up.
 * @return 0, or a negative value (the frame then fails with NEON_VIDEO_ERROR_INTERNAL).
 * @details The caller's PLIC handler acknowledges the encoder by reading STAT (offset 0x04; reading STAT or
 *          STM_LEN lowers the level line, SISLAB HW spec 4.4) before the PLIC completion, then wakes the task.
 *          The status bits stay readable: the driver reads STAT again after every wake-up.
 */
typedef int (*neon_video_enc_irq_arm_callback_t)(void *context);

/**
 * @brief Encoder interrupt, wait: sleep until the interrupt fired or timeout_us passed.
 * @return 1 when the interrupt fired, 0 on timeout, a negative value on error.
 */
typedef int (*neon_video_enc_irq_wait_callback_t)(void *context, uint32_t timeout_us);

typedef struct {
    neon_video_codec_t codec;          /* NEON_VIDEO_CODEC_H264. */
    uint32_t width;                    /* Coded width in pixels: multiple of 16, 48..2032. */
    uint32_t height;                   /* Coded height in pixels: multiple of 16, 48..2032. */
    /* Rows the decoder removes at the bottom (SPS frame cropping): even, 0..14. For a visible height
     * that is not a multiple of 16 set height to the next multiple and crop_bottom to the difference
     * (1080p: height 1088, crop_bottom 8). */
    uint32_t crop_bottom;
    /* Nominal frame rate 1..240. The encoder does not code it; it only sets timestamp_90khz. */
    uint32_t frame_rate_fps;
    uint32_t qp;                       /* 0..51; 28 on the FX1 board runs. */
    uint32_t gop_m;                    /* I-to-I distance: 1 = I only, 2..15 (NEON_VIDEO_ENC_GOP_*). */
    uint32_t gop_n;                    /* Reference spacing: 1 with gop_m 1, otherwise 2. */
    /* Frames per sequence 1..65535 (closed GOPs); the last one carries the end-of-stream NAL. Every
     * sequence starts with SPS, PPS and an IDR frame. */
    uint32_t sequence_frames;
    uint32_t deblocking_enable;        /* 1: in-loop deblocking filter on (default); 0: off. */
    uint32_t deblocking_alpha;         /* DFCON alpha field 0..31, written as is; 0 on the board runs. */
    uint32_t deblocking_beta;          /* DFCON beta field 0..31, written as is; 0 on the board runs. */
    uint32_t timeout_ms;               /* Per-frame completion timeout; 0 = NEON_VIDEO_ENC_DEFAULT_TIMEOUT_MS. */
    /* Reference frames area (CPU address, 16-byte aligned), at least buffers.reference_size_bytes. The
     * driver clears it at every start; nothing else may use it while a sequence runs. */
    uint32_t reference_addr;
    uint32_t reference_size_bytes;
    /* WA1 hold buffer (CPU memory), used only with an output callback. Non-NULL: each frame's output is
     * copied here, so one output buffer can be reused for every frame; it must fit the largest frame.
     * NULL: the output of frame k is read in place until frame k + 1 has been encoded (alternate two
     * output buffers). */
    uint8_t *hold_buffer;
    uint32_t hold_size_bytes;
    neon_video_enc_yield_callback_t yield_callback; /* NULL: busy-wait between register polls. */
    void *yield_context;
    /* Completion interrupt (SCON.GIE): both set = wait with irq_wait instead of polling STAT; both NULL =
     * poll (default). Only on an image that routes the encoder interrupt to the CPU. */
    neon_video_enc_irq_arm_callback_t irq_arm;
    neon_video_enc_irq_wait_callback_t irq_wait;
    void *irq_context;
} neon_video_enc_config_t;

/** Buffer sizes of a configuration, from neon_video_enc_calculate_buffers(). */
typedef struct {
    uint32_t frame_size_bytes;     /* One I420 input frame of the coded size: Y, then U, then V planes. */
    uint32_t frame_stride_bytes;   /* frame_size_bytes rounded up to 4 KiB: suggested distance between frames. */
    uint32_t reference_size_bytes; /* Minimum reference area: 3 frames. */
    uint32_t output_size_bytes;    /* Recommended output buffer: 4 frames + NEON_VIDEO_ENC_OUTPUT_SLACK_BYTES. */
    uint32_t hold_size_bytes;      /* Hold buffer that fits any frame; real frames are much smaller. */
} neon_video_enc_buffers_t;

/** Position of a frame in the encode order of the sequence. */
typedef struct {
    uint32_t encode_index;              /* Activation index from the start of the sequence. */
    uint32_t display_index;             /* Display index of the source frame to encode. */
    neon_video_frame_type_t frame_type;
    uint32_t last_frame;                /* 1: last frame of the sequence. */
} neon_video_enc_frame_order_t;

/** Result of one neon_video_enc_encode_frame(). */
typedef struct {
    neon_video_enc_frame_order_t order; /* The frame that was encoded. */
    uint32_t size_bytes;                /* Raw bytes the encoder wrote at output_addr (before WA1). */
    uint32_t cycles;                    /* Encoder active cycles; valid with FLAG_PERF_VALID. */
    uint32_t memory_wait_cycles;        /* AXI wait cycles. */
    uint32_t memory_read_bytes;
    uint32_t memory_write_bytes;
    /* display_index * 90000 / frame_rate_fps: presentation time from the start of the sequence, 32-bit
     * wrap like an RTP timestamp. */
    uint32_t timestamp_90khz;
    uint32_t flags;                     /* NEON_VIDEO_ENC_FRAME_FLAG_* */
} neon_video_enc_frame_info_t;

/** Counters since neon_video_enc_init(). */
typedef struct {
    uint32_t sequences;       /* Sequences started. */
    uint32_t frames;          /* Frames encoded. */
    uint32_t frames_i;
    uint32_t frames_p;
    uint32_t frames_b;
    uint32_t errors;          /* Encoder and output failures (not argument or state errors). */
    uint64_t raw_bytes;       /* Sum of size_bytes. */
    uint64_t output_bytes;    /* Bytes passed to the output callback. */
    uint32_t last_cycles;     /* Encoder cycles of the last frame with valid counters. */
    uint32_t max_cycles;
    uint32_t max_size_bytes;  /* Largest frame: size the hold buffer from it. */
    uint32_t wa1_repaired;    /* WA1 boundaries repaired. */
    uint32_t wa1_unrepaired;  /* WA1 boundaries left broken. */
    uint32_t wa1_trimmed;     /* Dangling next-slice fragments removed when a sequence ended early. */
    uint32_t wa1_unchecked;   /* Frames larger than the hold buffer, delivered without the repair. */
    uint32_t wa3_slack_low;   /* Frames with FLAG_SLACK_LOW. */
} neon_video_enc_stats_t;

typedef struct neon_video_enc_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_video_t instance;
    volatile neon_video_enc_state_t state;
    volatile neon_video_error_t error_code; /* Cause of the last failed call; see neon_video_enc_get_error(). */
    uint32_t private_context;               /* Backend used; application does not fix this field. */
} neon_video_enc_handle_t;

typedef enum {
    NEON_VIDEO_DEC_STATE_RESET = 0,
    NEON_VIDEO_DEC_STATE_READY = 1,
    NEON_VIDEO_DEC_STATE_RUNNING = 2,
} neon_video_dec_state_t;

typedef struct {
    neon_video_codec_t codec;
    uint32_t max_width;  /* Largest coded picture the stream may carry. */
    uint32_t max_height;
} neon_video_dec_config_t;

typedef struct {
    uint32_t consumed_bytes;            /* Input bytes used. */
    uint32_t frame_ready;               /* 1: a picture was written at output_addr. */
    uint32_t width;                     /* Coded size of that picture. */
    uint32_t height;
    uint32_t crop_bottom;
    neon_video_frame_type_t frame_type;
} neon_video_dec_frame_info_t;

typedef struct neon_video_dec_handle_s {
    /* Driver-owned runtime fields; use the public APIs to inspect or update. */
    neon_video_t instance;
    volatile neon_video_dec_state_t state;
    volatile neon_video_error_t error_code;
    uint32_t private_context; /* Backend used; application does not fix this field. */
} neon_video_dec_handle_t;

/*==================================================================================================
*                                       FUNCTION PROTOTYPES
==================================================================================================*/
/**
 * @brief Fill the default encoder configuration.
 * @param[out] config Module configuration.
 * @details
 * H.264, 1920x1088 coded with crop_bottom 8 (1080p), 30 fps, QP 28, I only, 65535 frames per sequence,
 * deblocking on, 2 s timeout, no buffers, no hold buffer, no yield callback. Set the buffers before
 * neon_video_enc_set_config().
 */
void neon_video_enc_get_default_config(neon_video_enc_config_t *config);

/**
 * @brief Compute the buffer sizes a configuration needs. Needs no handle and no hardware.
 * @param[in] config Configuration; only codec, width and height are used.
 * @param[out] buffers Buffer sizes.
 * @return NEON_OK, NEON_INVALID_PARAM for a NULL pointer or an invalid size, or NEON_NOT_SUPPORTED for
 * another codec.
 */
neon_status_t neon_video_enc_calculate_buffers(const neon_video_enc_config_t *config, neon_video_enc_buffers_t *buffers);

/**
 * @brief Initialize a caller-owned encoder handle without touching the hardware.
 * @param[out] henc Handle storage; it need not be preinitialized.
 * @param[in] instance Encoder instance, NEON_VIDEO_ENC0.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_BUSY if the instance is owned, or NEON_ERROR if the HAL
 * cannot be set up (FX1_MTIME_HZ not a multiple of 1 MHz).
 * @details Binds the h264enc driver to the Neon FX1 HAL (register window NEON_VIDEO_ENC0_REG_BASE) and
 * clears the counters. Call neon_video_enc_set_config() next.
 */
neon_status_t neon_video_enc_init(neon_video_enc_handle_t *henc, neon_video_t instance);

/**
 * @brief Stop a running sequence (as neon_video_enc_stop()) and release the instance.
 * @param[in,out] henc Encoder handle.
 * @return NEON_OK, NEON_INVALID_PARAM, or the status of the stop (the instance is released anyway).
 */
neon_status_t neon_video_enc_deinit(neon_video_enc_handle_t *henc);

/**
 * @brief Validate and apply a configuration. No register access.
 * @param[in,out] henc Handle in INITIALIZED or READY state.
 * @param[in] config Configuration copied by the driver.
 * @return NEON_OK, NEON_INVALID_PARAM for an invalid configuration or buffer, NEON_NOT_SUPPORTED for
 * another codec, NEON_NOT_MAPPED if the reference area is below the DMA base or wraps, or NEON_BUSY in
 * RUNNING, DONE or ERROR state (stop the sequence first). A failed call keeps the previous configuration.
 */
neon_status_t neon_video_enc_set_config(neon_video_enc_handle_t *henc, const neon_video_enc_config_t *config);

/**
 * @brief Read the active configuration.
 * @param[in] henc Configured handle.
 * @param[out] config Configuration snapshot.
 * @return NEON_OK, NEON_INVALID_PARAM, or NEON_ERROR if not configured.
 */
neon_status_t neon_video_enc_get_config(const neon_video_enc_handle_t *henc, neon_video_enc_config_t *config);

/**
 * @brief Register the output callback that receives the WA1-repaired stream; NULL selects raw output.
 * @param[in,out] henc Handle in INITIALIZED or READY state.
 * @param[in] callback Output callback, or NULL.
 * @param[in] context Opaque application data passed to the callback.
 * @return NEON_OK, NEON_INVALID_PARAM, or NEON_BUSY in RUNNING, DONE or ERROR state (stop first).
 * Takes effect at the next start.
 */
neon_status_t neon_video_enc_register_callback(neon_video_enc_handle_t *henc, neon_video_enc_output_callback_t callback,
                                               void *context);

/**
 * @brief Start a sequence: soft reset (WA2), clear the reference area, program the sequence registers.
 * @param[in,out] henc Handle in READY, DONE or ERROR state. From DONE or ERROR the previous sequence is
 * stopped first (its held output is delivered).
 * @return NEON_OK, NEON_ERROR if not configured or the reset failed, NEON_TIMEOUT if the encoder stays
 * busy, NEON_NOT_MAPPED, or NEON_BUSY while a sequence runs (stop it first).
 */
neon_status_t neon_video_enc_start(neon_video_enc_handle_t *henc);

/**
 * @brief Describe the frame the next neon_video_enc_encode_frame() encodes.
 * @param[in,out] henc Running handle.
 * @param[out] order Encode index, display index of the source frame to pass, frame type, last frame.
 * @return NEON_OK, NEON_INVALID_PARAM, or NEON_ERROR (NEON_VIDEO_ERROR_SEQUENCE_DONE once the last frame
 * was encoded, NEON_VIDEO_ERROR_STATE if no sequence runs).
 * @details With B frames the display order differs from the encode order, and a B frame needs the later
 * P frame first: the source frames up to that display index must exist.
 */
neon_status_t neon_video_enc_get_next_frame(neon_video_enc_handle_t *henc, neon_video_enc_frame_order_t *order);

/**
 * @brief Frame type of an encode index of the configured sequence.
 * @param[in,out] henc Configured handle (the GOP iterator cache is updated).
 * @param[in] encode_index Activation index, 0 .. sequence_frames - 1.
 * @return Frame type, or NEON_VIDEO_FRAME_TYPE_NONE for an invalid handle or index.
 */
neon_video_frame_type_t neon_video_enc_get_frame_type(neon_video_enc_handle_t *henc, uint32_t encode_index);

/**
 * @brief Encode the next frame of the sequence (one activation) and wait for it.
 * @param[in,out] henc Running handle.
 * @param[in] input_addr CPU address of the I420 source frame of order.display_index (coded size,
 * buffers.frame_size_bytes), 16-byte aligned.
 * @param[in] output_addr CPU address of the output buffer, 4-byte aligned.
 * @param[in] output_size_bytes Bytes available at output_addr, including the WA3 slack; use
 * buffers.output_size_bytes or more.
 * @param[out] info Frame result; may be NULL.
 * @return NEON_OK; NEON_INVALID_PARAM (alignment, size); NEON_ERROR for a hardware error, an output
 * error or a finished sequence; NEON_TIMEOUT. See neon_video_enc_get_error() for the cause.
 * @details The end-of-stream flag of the last frame is set automatically. A hardware error, a timeout or
 * an output size error leaves the handle in ERROR: start a new sequence. A hold buffer or callback error
 * is reported after the frame was encoded; the sequence continues.
 */
neon_status_t neon_video_enc_encode_frame(neon_video_enc_handle_t *henc, uint32_t input_addr, uint32_t output_addr,
                                          uint32_t output_size_bytes, neon_video_enc_frame_info_t *info);

/**
 * @brief End the sequence: deliver the held output (WA1 finish), disable the encoder and wait for idle.
 * @param[in,out] henc Initialized handle; safe in every state after init. Registers are accessed only
 * when a sequence was started.
 * @return NEON_OK, NEON_INVALID_PARAM, NEON_TIMEOUT if the encoder stays busy, or NEON_ERROR if the
 * output callback failed. The handle returns to READY (or INITIALIZED if never configured).
 */
neon_status_t neon_video_enc_stop(neon_video_enc_handle_t *henc);

/**
 * @brief Read the encoder counters.
 * @param[in] henc Initialized handle.
 * @param[out] stats Counter snapshot, including the WA1 counters of the running sequence.
 * @return NEON_OK or NEON_INVALID_PARAM.
 */
neon_status_t neon_video_enc_get_stats(const neon_video_enc_handle_t *henc, neon_video_enc_stats_t *stats);

/**
 * @brief Read the encoder state.
 * @param[in] henc Encoder handle.
 * @return Current state, NEON_VIDEO_ENC_STATE_RESET for NULL.
 */
neon_video_enc_state_t neon_video_enc_get_state(const neon_video_enc_handle_t *henc);

/**
 * @brief Read the cause of the last failed call.
 * @param[in] henc Encoder handle.
 * @return Error, NEON_VIDEO_ERROR_NONE for NULL. Kept until the next failure or neon_video_enc_clear_error().
 */
neon_video_error_t neon_video_enc_get_error(const neon_video_enc_handle_t *henc);

/**
 * @brief Clear the stored error.
 * @param[in,out] henc Encoder handle.
 */
void neon_video_enc_clear_error(neon_video_enc_handle_t *henc);

/**
 * @brief Fill the default decoder configuration (H.264, 1920x1088).
 * @param[out] config Module configuration.
 */
void neon_video_dec_get_default_config(neon_video_dec_config_t *config);

/**
 * @brief Initialize a decoder handle.
 * @param[out] hdec Handle storage.
 * @param[in] instance Decoder instance, NEON_VIDEO_DEC0.
 * @return NEON_NOT_SUPPORTED: no FX1 platform has a video decoder yet.
 */
neon_status_t neon_video_dec_init(neon_video_dec_handle_t *hdec, neon_video_t instance);

/**
 * @brief Release a decoder handle.
 * @param[in,out] hdec Decoder handle.
 * @return NEON_NOT_SUPPORTED (no decoder).
 */
neon_status_t neon_video_dec_deinit(neon_video_dec_handle_t *hdec);

/**
 * @brief Apply a decoder configuration.
 * @param[in,out] hdec Decoder handle.
 * @param[in] config Configuration.
 * @return NEON_NOT_SUPPORTED (no decoder).
 */
neon_status_t neon_video_dec_set_config(neon_video_dec_handle_t *hdec, const neon_video_dec_config_t *config);

/**
 * @brief Start decoding a stream.
 * @param[in,out] hdec Decoder handle.
 * @return NEON_NOT_SUPPORTED (no decoder).
 */
neon_status_t neon_video_dec_start(neon_video_dec_handle_t *hdec);

/**
 * @brief Decode the next picture.
 * @param[in,out] hdec Decoder handle.
 * @param[in] input_addr CPU address of Annex-B input.
 * @param[in] input_size_bytes Input bytes available.
 * @param[in] output_addr CPU address of the I420 output frame.
 * @param[in] output_size_bytes Bytes available at output_addr.
 * @param[out] info Result; may be NULL.
 * @return NEON_NOT_SUPPORTED (no decoder).
 */
neon_status_t neon_video_dec_decode_frame(neon_video_dec_handle_t *hdec, uint32_t input_addr, uint32_t input_size_bytes,
                                          uint32_t output_addr, uint32_t output_size_bytes,
                                          neon_video_dec_frame_info_t *info);

/**
 * @brief Stop decoding.
 * @param[in,out] hdec Decoder handle.
 * @return NEON_NOT_SUPPORTED (no decoder).
 */
neon_status_t neon_video_dec_stop(neon_video_dec_handle_t *hdec);

/**
 * @brief Read the decoder state.
 * @param[in] hdec Decoder handle.
 * @return NEON_VIDEO_DEC_STATE_RESET (no decoder).
 */
neon_video_dec_state_t neon_video_dec_get_state(const neon_video_dec_handle_t *hdec);

/**
 * @brief Name of a common status code, e.g. "NEON_NOT_SUPPORTED".
 * @param[in] status Status.
 * @return Constant string, "NEON_UNKNOWN_STATUS" for other values.
 */
const char *neon_video_status_to_string(neon_status_t status);

/**
 * @brief Short description of a video error.
 * @param[in] error Error.
 * @return Constant string, "unknown error" for other values.
 */
const char *neon_video_error_to_string(neon_video_error_t error);

#ifdef __cplusplus
}
#endif

#endif /* __NEON_VIDEO_H__ */
