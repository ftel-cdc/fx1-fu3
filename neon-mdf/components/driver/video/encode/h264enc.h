/*
 * h264enc.h - driver for the SISLAB H.264 hardware encoder (release 2.4.0).
 *
 * Main profile, CAVLC, progressive YUV 4:2:0 8-bit input (I420 planar),
 * Annex-B output. The driver runs the encoder in frame-by-frame mode: one
 * activation per frame, the caller points CMB at the source frame of each
 * activation (encode order) and NAL at the output buffer.
 *
 * Call sequence (see README.md for a full example):
 *
 *   h264enc_init(&ctx, &hal);                 once, after the HAL is set up
 *   h264enc_cfg_init(&cfg, 1920, 1080);       defaults; then edit cfg
 *   h264enc_config(&ctx, &cfg);               validates
 *   h264enc_start(&ctx, refm_addr);           per sequence (soft reset, REFM clear)
 *   while (h264enc_next_frame(&ctx, &fi) == H264ENC_OK) {
 *       cmb = slot_of(fi.display);            source frame in display order
 *       h264enc_encode_frame(&ctx, cmb, nal, nal_cap, fi.final, &st);
 *       ... st.nal_bytes bytes of Annex-B data are at nal ...
 *       ... feed them to the WA1 repair (h264enc_workaround.h) before decoding ...
 *   }
 *   h264enc_stop(&ctx);
 *
 * The core has no dynamic memory, no libc I/O and no OS calls; all state is
 * in struct h264enc_ctx, which the caller allocates. It builds freestanding
 * (bare-metal RV32). GCC may still emit calls to memcpy/memset, which every
 * freestanding environment must provide.
 *
 * Known hardware issues and their software fixes are in h264enc_workaround.h;
 * checks, decoders and dumps are in h264enc_debug.h.
 */
#ifndef H264ENC_H
#define H264ENC_H

#include <stdint.h>

#include "h264enc_hal.h"
#include "h264enc_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define H264ENC_VERSION_MAJOR 1
#define H264ENC_VERSION_MINOR 0
#define H264ENC_VERSION_PATCH 0
#define H264ENC_VERSION ((H264ENC_VERSION_MAJOR << 16) | (H264ENC_VERSION_MINOR << 8) | H264ENC_VERSION_PATCH)

/* ---- Error codes (all API functions: 0 = OK, < 0 = error) ----------- */
enum h264enc_err {
    H264ENC_OK              = 0,
    H264ENC_ERR_PARAM       = -1,   /* NULL pointer or invalid argument */
    H264ENC_ERR_HAL         = -2,   /* a required HAL function is missing */
    H264ENC_ERR_CFG         = -3,   /* invalid configuration (h264enc_cfg_check) */
    H264ENC_ERR_STATE       = -4,   /* call not allowed in the current state */
    H264ENC_ERR_ALIGN       = -5,   /* DMA address not aligned */
    H264ENC_ERR_BUSY_STUCK  = -6,   /* STAT.BUSY did not clear after SCON = 0 */
    H264ENC_ERR_RESET       = -7,   /* STAT != 1 after the idle soft reset */
    H264ENC_ERR_STAT        = -8,   /* STAT.ERROR set by the encoder */
    H264ENC_ERR_TIMEOUT     = -9,   /* no completion within cfg.timeout_us */
    H264ENC_ERR_NAL_LEN     = -10,  /* STM_LEN is 0 or larger than the NAL buffer */
    H264ENC_ERR_IRQ         = -11,  /* irq_arm / irq_wait failed */
    H264ENC_ERR_MEM         = -12,  /* HAL memory access failed (out of region) */
    H264ENC_ERR_NOSPACE     = -13,  /* caller buffer too small (h264enc_workaround.h WA1) */
    H264ENC_ERR_DONE        = -14   /* sequence complete: no more frames */
};

/* ---- Configuration ---------------------------------------------------- */
struct h264enc_cfg {
    uint32_t width;         /* coded width, multiple of 16, 48..2032 */
    uint32_t height;        /* coded height, multiple of 16, 48..2032 */
    uint32_t crop_bottom;   /* SPS frame_crop_bottom in 2-row units (0..7);
                               e.g. 1080p: height 1088, crop_bottom 4 */
    uint32_t qp;            /* 0..51 (FX1 board runs: 28) */
    uint32_t gop_m;         /* I-to-I distance: 1 = I-only, 2..15 */
    uint32_t gop_n;         /* reference spacing: 1 with M = 1, else 2 */
    uint32_t frames;        /* sequence length (SPARA1.fmenc), 1..65535 */
    uint32_t dfcon;         /* DFCON register value (1 = deblocking on) */
    uint32_t use_irq;       /* 1 = wait for the interrupt (HAL irq_*), 0 = poll */
    uint32_t timeout_us;    /* per-frame completion timeout, 0 = 2 s */
    uint32_t slice_qp_delta;/* SPARA2 slice_qp_delta field (0..63, normally 0) */
};

/* Common GOP presets (gop_m, gop_n). */
#define H264ENC_GOP_IONLY_M 1u   /* I I I ...            */
#define H264ENC_GOP_IONLY_N 1u
#define H264ENC_GOP_IP_M    2u   /* I P I P ...          */
#define H264ENC_GOP_IP_N    2u
#define H264ENC_GOP_IPB_M   4u   /* I P B P I ... (M4/N2) */
#define H264ENC_GOP_IPB_N   2u
#define H264ENC_GOP_IPB8_M  8u   /* M8/N2                */
#define H264ENC_GOP_IPB8_N  2u

/* Reasons returned by h264enc_cfg_check() (text in h264enc_debug.h). */
enum h264enc_cfg_reason {
    H264ENC_CFG_OK = 0,
    H264ENC_CFG_SIZE_ALIGN,     /* width/height not a multiple of 16 */
    H264ENC_CFG_SIZE_MIN,       /* width/height below 48 */
    H264ENC_CFG_SIZE_MAX,       /* width/height above 2032 (11-bit FMSIZE fields) */
    H264ENC_CFG_QP,             /* qp > 51 */
    H264ENC_CFG_FRAMES,         /* frames not in 1..65535 */
    H264ENC_CFG_GOP,            /* GOP is not M=N=1 or M in 2..15 with N=2 */
    H264ENC_CFG_CROP,           /* crop removes 16 rows or more */
    H264ENC_CFG_DFCON,          /* DFCON bits above 10 set */
    H264ENC_CFG_SLICE_QP,       /* slice_qp_delta > 63 (6-bit field) */
    H264ENC_CFG_NO_IRQ_HAL,     /* use_irq without HAL irq_arm/irq_wait */
    H264ENC_CFG_REASON_COUNT
};

/* ---- Frame order (closed GOP, as the RTL GOP counters run) ------------ */
struct h264enc_frame_info {
    uint32_t index;     /* activation (encode-order) index, 0-based */
    uint32_t display;   /* display index of the source frame to encode */
    char type;          /* 'I', 'P' or 'B' */
    uint8_t final;      /* 1 = last frame of the sequence (pass as `final`) */
};

/* Iterator over the encode order; O(1) per frame, no table needed. */
struct h264enc_gop_iter {
    uint32_t m, n, total, next;   /* next = index of the next entry */
    uint32_t gop_im, gop_in, i_poc, i_poc_next, gop_start;
};

/* ---- Per-frame results ----------------------------------------------- */
struct h264enc_frame_stats {
    uint32_t index;         /* activation index of this frame */
    uint32_t display;       /* display index (from the GOP order) */
    char type;              /* 'I', 'P', 'B' */
    uint32_t stat;          /* STAT at completion (or at the error) */
    uint32_t nal_bytes;     /* bytes written at nal_addr (STM_LEN * 4) */
    uint32_t perf_status;   /* PERF_STATUS at the snapshot */
    uint32_t perf_valid;    /* 1 = snapshot handshake succeeded */
    uint32_t cycles;        /* PERF_FRAME_CYCLES: encoder active cycles */
    uint32_t mem_wait;      /* PERF_MEM_WAIT: AXI wait cycles */
    uint32_t rd_bytes;      /* PERF_READ_BYTES */
    uint32_t wr_bytes;      /* PERF_WRITE_BYTES */
    uint32_t irqs;          /* interrupts taken (use_irq) */
    uint32_t flags;         /* H264ENC_FRAME_* */
};

/* h264enc_frame_stats.flags */
#define H264ENC_FRAME_SLACK_LOW  (1u << 0)  /* nal_bytes + H264ENC_NAL_SLACK > nal_cap:
                                               a NAL DMA overrun (WA3) may have written
                                               past the buffer */

/* ---- Driver context (caller-allocated, opaque in practice) ----------- */
enum h264enc_state {
    H264ENC_STATE_NONE = 0,     /* not initialized */
    H264ENC_STATE_INIT,         /* h264enc_init done */
    H264ENC_STATE_CONFIGURED,   /* valid configuration, encoder idle */
    H264ENC_STATE_RUNNING,      /* sequence started, frames pending */
    H264ENC_STATE_DONE,         /* final frame encoded */
    H264ENC_STATE_ERROR         /* an activation failed; h264enc_start again */
};

struct h264enc_ctx {
    const struct h264enc_hal *hal;
    struct h264enc_cfg cfg;
    uint32_t state;         /* enum h264enc_state */
    uint32_t wa_mask;       /* enabled workarounds, H264ENC_WA_* (h264enc_workaround.h) */
    uint32_t refm;          /* REFM DMA address of the running sequence */
    uint32_t next_index;    /* activation index of the next encode_frame call */
    uint32_t last_stat;     /* STAT seen last (diagnosis) */
    uint32_t perf_lag;      /* activations of the running sequence that the PERF block did not count */
    struct h264enc_gop_iter gop;   /* cache for h264enc_frame_info() */
    struct h264enc_frame_info gop_last;
    uint32_t gop_last_valid;
};

/* Buffer alignment the driver checks (bytes). Recommended: 4 KiB for CMB
 * slots and REFM, 64 bytes for NAL. */
#define H264ENC_CMB_ALIGN   16u
#define H264ENC_REFM_ALIGN  16u
#define H264ENC_NAL_ALIGN   4u

/* nal_addr value for h264enc_encode_frame(): do not rewrite the NAL
 * register; the encoder continues at its own write pointer. Only meaningful
 * after a first activation with a real address (FX1 test app "keep" NAL
 * mode); normal use passes an address every time. */
#define H264ENC_NAL_KEEP    0xFFFFFFFFu

/* Free bytes every NAL destination needs after its data (WA3, NAL DMA
 * overrun after a broken activation; h264enc_workaround.h). One maximum AXI4 burst. */
#define H264ENC_NAL_SLACK   1024u

/* ---- API --------------------------------------------------------------- */
uint32_t h264enc_version(void);

/* Binds the HAL; checks the required HAL functions. Enables the default
 * workarounds (H264ENC_WA_DEFAULT). Does not touch the hardware. */
int h264enc_init(struct h264enc_ctx *ctx, const struct h264enc_hal *hal);

/* Defaults for a visible size: coded height rounded up to 16 with the
 * bottom crop set, QP 28, I-only, 1 frame, deblocking on, polling, 2 s. */
void h264enc_cfg_init(struct h264enc_cfg *cfg, uint32_t width, uint32_t visible_height);

/* Returns H264ENC_CFG_OK or the first reason the configuration is invalid
 * (independent of the HAL; NO_IRQ_HAL is checked by h264enc_config). */
int h264enc_cfg_check(const struct h264enc_cfg *cfg);

/* Validates and stores the configuration (not while a sequence runs). */
int h264enc_config(struct h264enc_ctx *ctx, const struct h264enc_cfg *cfg);

/* Starts a sequence: idle soft reset (WA2), clears PERF, zeroes the three
 * REFM frames (3 * frame bytes at refm_addr), writes the sequence registers.
 * Also used to restart after an error. */
int h264enc_start(struct h264enc_ctx *ctx, uint32_t refm_addr);

/* Frame order info of the next activation (index, display, type, final).
 * Returns H264ENC_ERR_DONE when the sequence is complete. */
int h264enc_next_frame(struct h264enc_ctx *ctx, struct h264enc_frame_info *fi);

/* One activation: encodes the next frame (encode order) from cmb_addr into
 * nal_addr. nal_cap = bytes available at nal_addr (the encoder does not
 * know it: use h264enc_nal_cap_bytes() or more). final != 0 sets SCON.STOP:
 * the encoder appends the end-of-stream NAL; pass fi.final. Waits for the
 * completion (IRQ or polling), disables the encoder, waits for BUSY = 0,
 * reads STM_LEN and the PERF snapshot. st may be NULL. */
int h264enc_encode_frame(struct h264enc_ctx *ctx, uint32_t cmb_addr, uint32_t nal_addr,
                         uint32_t nal_cap, int final, struct h264enc_frame_stats *st);

/* Disables the encoder (SCON = 0) and waits for BUSY = 0. Safe in any
 * state after init. The context returns to CONFIGURED. */
int h264enc_stop(struct h264enc_ctx *ctx);

/* Waits until STAT.BUSY = 0 (encoder idle). */
int h264enc_wait_idle(const struct h264enc_hal *hal, uint32_t timeout_us);

/* Reads one register (diagnosis; h264enc_debug.h uses it for dumps). */
uint32_t h264enc_read_reg(const struct h264enc_ctx *ctx, uint32_t off);

/* ---- Frame order ------------------------------------------------------- */
/* Encode-order entry `encode_idx` of the configured sequence. Sequential
 * calls are O(1); random access restarts the iteration (O(index)). */
int h264enc_frame_info(struct h264enc_ctx *ctx, uint32_t encode_idx, struct h264enc_frame_info *fi);
char h264enc_frame_type(struct h264enc_ctx *ctx, uint32_t encode_idx);       /* 0 if invalid */
uint32_t h264enc_frame_display(struct h264enc_ctx *ctx, uint32_t encode_idx); /* ~0 if invalid */

/* Standalone helpers (no context). */
int h264enc_gop_valid(uint32_t gop_m, uint32_t gop_n);
int h264enc_gop_iter_init(struct h264enc_gop_iter *it, uint32_t gop_m, uint32_t gop_n, uint32_t total);
int h264enc_gop_iter_next(struct h264enc_gop_iter *it, struct h264enc_frame_info *fi);
/* Fills order[0..total-1]. */
int h264enc_gop_order(uint32_t gop_m, uint32_t gop_n, uint32_t total, struct h264enc_frame_info *order);

/* ---- Buffer sizes (bytes) ---------------------------------------------- */
uint32_t h264enc_frame_bytes(uint32_t width, uint32_t height);   /* w * h * 3 / 2 (I420) */
uint32_t h264enc_refm_bytes(uint32_t width, uint32_t height);    /* 3 frames */
uint32_t h264enc_nal_cap_bytes(uint32_t width, uint32_t height); /* 4 frames + H264ENC_NAL_SLACK */
uint32_t h264enc_cmb_stride(uint32_t width, uint32_t height);    /* frame rounded up to 4 KiB */

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_H */
