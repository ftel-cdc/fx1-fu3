/*
 * h264enc_regs.h - register map of the SISLAB H.264 encoder (release 2.4.0).
 *
 * The encoder (h264_axi_bd_wrapper) has a 64 KiB AXI4-Lite register window,
 * 32-bit registers. Offsets and bit fields follow the SISLAB encoder
 * programming guide (docs/encoder_programming_guide.md of the release).
 *
 * Reading STAT or STM_LEN clears the (level) interrupt line.
 */
#ifndef H264ENC_REGS_H
#define H264ENC_REGS_H

#include <stdint.h>

#define H264ENC_REG_WINDOW          0x10000u   /* register window size */

/* ---- Offsets -------------------------------------------------------- */
#define H264ENC_REG_SCON            0x00u  /* system control              R/W */
#define H264ENC_REG_STAT            0x04u  /* status                      R   */
#define H264ENC_REG_FMSIZE          0x08u  /* frame size                  R/W */
#define H264ENC_REG_DFCON           0x0Cu  /* deblocking control          R/W */
#define H264ENC_REG_SPARA0          0x10u  /* QP, mode, GOP               R/W */
#define H264ENC_REG_SPARA1          0x14u  /* batch, log2 fields, fmenc   R/W */
#define H264ENC_REG_SPARA2          0x18u  /* crop, slice QP delta        R/W */
#define H264ENC_REG_REFM            0x1Cu  /* reference memory base       R/W */
#define H264ENC_REG_NAL             0x20u  /* output stream base          R/W */
#define H264ENC_REG_CMB             0x24u  /* input frame base            R/W */
#define H264ENC_REG_STM_LEN         0x28u  /* 32-bit words written        R   */
#define H264ENC_REG_PERF_STATUS     0x2Cu  /* PERF snapshot status/clear  R/W */
#define H264ENC_REG_PERF_CYCLES     0x30u  /* active cycles, last frame   R   */
#define H264ENC_REG_PERF_MEM_WAIT   0x34u  /* AXI wait cycles, last frame R   */
#define H264ENC_REG_PERF_RD_BYTES   0x38u  /* AXI read bytes, last frame  R   */
#define H264ENC_REG_PERF_WR_BYTES   0x3Cu  /* AXI write bytes, last frame R   */
#define H264ENC_REG_COUNT           16u    /* registers 0x00..0x3C */

/* ---- SCON ------------------------------------------------------------ */
#define H264ENC_SCON_ECE            (1u << 0)  /* encoder enable (start/reactivate) */
#define H264ENC_SCON_GIE            (1u << 1)  /* completion/error interrupt enable */
#define H264ENC_SCON_STOP           (1u << 2)  /* last activation: append EOS NAL */
#define H264ENC_SCON_SRST           (1u << 7)  /* soft reset, write only while idle */

/* ---- STAT ------------------------------------------------------------ */
#define H264ENC_STAT_FMCNT(s)       ((uint32_t)(s) & 0xFFFFu)  /* frames done + 1 */
#define H264ENC_STAT_BUSY           (1u << 16)
#define H264ENC_STAT_ERROR          (1u << 17)
#define H264ENC_STAT_NORMAL         (1u << 18)
#define H264ENC_STAT_AFTER_RESET    0x00000001u  /* STAT after a successful SRST */

/* ---- FMSIZE: width 26:16, height 10:0 (multiples of 16) -------------- */
#define H264ENC_FMSIZE(w, h)        ((((uint32_t)(w) & 0x7FFu) << 16) | ((uint32_t)(h) & 0x7FFu))
#define H264ENC_FMSIZE_W(v)         (((uint32_t)(v) >> 16) & 0x7FFu)
#define H264ENC_FMSIZE_H(v)         ((uint32_t)(v) & 0x7FFu)

/* ---- DFCON: alpha 10:6, beta 5:1, enable 0 ---------------------------- */
#define H264ENC_DFCON_ENABLE        (1u << 0)
#define H264ENC_DFCON(en, alpha, beta) \
    ((((uint32_t)(alpha) & 0x1Fu) << 6) | (((uint32_t)(beta) & 0x1Fu) << 1) | ((en) ? 1u : 0u))
#define H264ENC_DFCON_MASK          0x7FFu

/* ---- SPARA0 ------------------------------------------------------------
 * 26:21 init_qp, 20:12 pkfm (0), 10 open_gop, 9 cmb_frame_mode,
 * 8 fixed 1, 7:4 gop_n, 3:0 gop_m. */
#define H264ENC_SPARA0_QP(qp)       (((uint32_t)(qp) & 0x3Fu) << 21)
#define H264ENC_SPARA0_OPEN_GOP     (1u << 10)
#define H264ENC_SPARA0_FRAME_MODE   (1u << 9)   /* 1 = frame-by-frame CMB addressing */
#define H264ENC_SPARA0_FIXED1       (1u << 8)
#define H264ENC_SPARA0_GOP_N(n)     (((uint32_t)(n) & 0xFu) << 4)
#define H264ENC_SPARA0_GOP_M(m)     ((uint32_t)(m) & 0xFu)
/* Closed GOP, frame-by-frame mode: the only mode this driver programs. */
#define H264ENC_SPARA0(qp, gop_n, gop_m) \
    (H264ENC_SPARA0_QP(qp) | H264ENC_SPARA0_FRAME_MODE | H264ENC_SPARA0_FIXED1 | \
     H264ENC_SPARA0_GOP_N(gop_n) | H264ENC_SPARA0_GOP_M(gop_m))

/* ---- SPARA1 ------------------------------------------------------------
 * 31:25 cmb_on_mem (frames per activation), 24 log2_fg, 23:20 log2_fn,
 * 19:16 log2_poc, 15:0 fmenc (total sequence length). */
#define H264ENC_SPARA1_CMB_ON_MEM(n) (((uint32_t)(n) & 0x7Fu) << 25)
#define H264ENC_SPARA1_LOG2_FG      (1u << 24)
#define H264ENC_SPARA1_LOG2_FN(v)   (((uint32_t)(v) & 0xFu) << 20)
#define H264ENC_SPARA1_LOG2_POC(v)  (((uint32_t)(v) & 0xFu) << 16)
#define H264ENC_SPARA1_FMENC(n)     ((uint32_t)(n) & 0xFFFFu)
/* One frame per activation, default log2 fields (as the FX1 board runs). */
#define H264ENC_SPARA1(frames)      (H264ENC_SPARA1_CMB_ON_MEM(1) | H264ENC_SPARA1_FMENC(frames))

/* ---- SPARA2: 16:6 frame_crop_bottom (2-row units), 5:0 slice_qp_delta -- */
#define H264ENC_SPARA2(crop, slice_qp_delta) \
    ((((uint32_t)(crop) & 0x7FFu) << 6) | ((uint32_t)(slice_qp_delta) & 0x3Fu))

/* ---- PERF_STATUS -------------------------------------------------------
 * 31:16 completed frame ordinal (1 = first frame of the sequence),
 * 4..1 overflow flags (write, read, mem wait, cycles), 0 snapshot valid.
 * Writing bit 0 clears the counters, the snapshot and the ordinal. */
#define H264ENC_PERF_VALID          (1u << 0)
#define H264ENC_PERF_OVF_CYCLES     (1u << 1)
#define H264ENC_PERF_OVF_MEM_WAIT   (1u << 2)
#define H264ENC_PERF_OVF_RD         (1u << 3)
#define H264ENC_PERF_OVF_WR         (1u << 4)
#define H264ENC_PERF_ORDINAL(p)     (((uint32_t)(p) >> 16) & 0xFFFFu)

#endif /* H264ENC_REGS_H */
