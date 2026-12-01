/* SPDX-License-Identifier: Apache-2.0
 *
 * VLU -- Lookup unit, dual mode.
 * Spec: FX1_Quantized_Operator_Atlas.md, "Part 3 -- VLU" and
 *       "Part 3 -- Cross-block extension -- dynamic range normalization".
 *
 *   DIRECT: y[l] = T[set][l][ idx(x[l]) ]
 *   POLY  : y[l] = Horner( c[set][l][ i(x[l]) ], Delta(x[l]) )
 */
#ifndef FX1_VLU_H
#define FX1_VLU_H

#include "fx1_hw_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build-time parameters (Atlas: VLU build-time parameter table). */
#define FX1_LUT_DEPTH     256
#define FX1_LUT_DEPTH_LOG2  8   /* log2(FX1_LUT_DEPTH); IDX_PE_LOG's coarse-bit budget is this
                                 * minus cfg_num_segments (the fine-bit count) */
#define FX1_LUT_SETS      4
#define FX1_ENTRY_W       16   /* also COEFF_W */
#define FX1_POLY_SEGS     16
#define FX1_POLY_DEG_MAX  3
#define FX1_DELTA_W       12

/* cfg_eval_mode, 1 b */
typedef enum { FX1_VLU_DIRECT = 0, FX1_VLU_POLY = 1 } fx1_vlu_eval_mode_t;

/* cfg_idx_mode -- Stage 1 argument resolution. Composes freely with
 * cfg_eval_mode; it is NOT exclusive to either. IDX_NORM is the dynnorm
 * addition.
 * IDX_PE_FLAT is Softmax's flat reciprocal path: 32-entry table indexed
 * directly by E = cfg_e_bias - clz.
 * IDX_PE_LOG (and alias IDX_PE) is Softmax's log-scale reciprocal path:
 * a combined index (E - cfg_base) << k | fine_mantissa(k) addressing a
 * 256-entry table without interpolation -- see fx1_softmax_seq.c and
 * tools/fit_softmax_poly.py. */
typedef enum {
    FX1_VLU_IDX_RAW8    = 0,  /* x' = x                                   */
    FX1_VLU_IDX_OFFSET  = 1,  /* x' = clamp(cfg_base - x, 0, 255)         */
    FX1_VLU_IDX_INTERP  = 2,  /* INT16 split, DIRECT only                 */
    FX1_VLU_IDX_NORM    = 3,  /* dynnorm: normalize by E = e_bias - clz   */
    FX1_VLU_IDX_PE_FLAT = 4,  /* dynnorm: idx = E directly, no split      */
    FX1_VLU_IDX_PE_LOG  = 5,  /* dynnorm: idx = (E-cfg_base)<<k | fine(k) */
    FX1_VLU_IDX_PE      = 5   /* alias to IDX_PE_LOG                      */
} fx1_vlu_idx_mode_t;

/* cfg_fmt, 2 b -- DIRECT read width only. */
typedef enum {
    FX1_VLU_FMT_I8  = 0,
    FX1_VLU_FMT_U8  = 1,
    FX1_VLU_FMT_U16 = 2
} fx1_vlu_fmt_t;

/* cfg_poly_deg: Horner degree 1, 2, or 3 */
typedef enum { FX1_VLU_DEG1 = 1, FX1_VLU_DEG2 = 2, FX1_VLU_DEG3 = 3 } fx1_vlu_deg_t;

typedef struct {
    fx1_vlu_eval_mode_t cfg_eval_mode;
    fx1_vlu_idx_mode_t  cfg_idx_mode;
    fx1_vlu_fmt_t       cfg_fmt;
    int32_t             cfg_base;             /* 16 b, OFFSET base; also IDX_PE_LOG's
                                               * E-bias offset (coarse index = E - cfg_base) --
                                               * reused since OFFSET and IDX_PE_LOG are
                                               * mutually exclusive idx modes          */
    uint8_t             cfg_table_sel;        /* 2 b                     */
    fx1_vlu_deg_t       cfg_poly_deg;         /* POLY only               */
    uint8_t             cfg_num_segments;     /* 4 b: k, index bit width.
                                               * Widened from 3 b to 4 b by
                                               * the DIRECT+IDX_NORM lerp
                                               * addition below, which needs
                                               * k=8 for a 256-entry table --
                                               * one bit more than POLY_SEGS=16
                                               * (k<=4) ever needed. Atlas
                                               * Part 3 VLU's Interface table
                                               * needs a matching edit if this
                                               * combination is upstreamed. */
    uint8_t             cfg_seg_shift;        /* 5 b: F, fraction width  */
    uint16_t            cfg_coeff_base;       /* 10 b (unused: banks are
                                               * addressed by set here)  */
    /* dynnorm additions */
    uint8_t             cfg_e_bias;           /* 6 b, 31 for a 32 b acc  */
    uint8_t             cfg_table_sel_dyn_en; /* 1 b, parity -> sel[0]   */
} fx1_vlu_cfg_t;

typedef struct {
    fx1_vlu_cfg_t cfg;

    /* Storage: register file, not a compiled macro -- replicated per lane and
     * per set, which is what allows each lane to hold a different table or
     * coefficient set. Modelled literally so a per-lane test is possible. */
    int16_t direct[FX1_LUT_SETS][FX1_V][FX1_LUT_DEPTH];
    int16_t coeff [FX1_LUT_SETS][FX1_V][FX1_POLY_SEGS][FX1_POLY_DEG_MAX + 1];
    int8_t  s_out [FX1_LUT_SETS][FX1_V][FX1_POLY_SEGS];

    /* Latched dynnorm state (latched on rdu_clz_tvalid, held). */
    uint32_t clz_latched;
    uint8_t  clz_seen;
} fx1_vlu_t;

void fx1_vlu_configure(fx1_vlu_t *vlu, const fx1_vlu_cfg_t *cfg);

/* Table / coefficient load port (twr_en, twr_addr, twr_data, twr_lane_mask).
 * lane_mask == 0xFFFFFFFF broadcasts one table or set to every lane. */
void fx1_vlu_write_direct(fx1_vlu_t *vlu, uint8_t set, uint16_t entry,
                          int16_t data, uint32_t lane_mask);
void fx1_vlu_write_coeff (fx1_vlu_t *vlu, uint8_t set, uint8_t seg,
                          uint8_t idx, int16_t data, uint32_t lane_mask);
void fx1_vlu_write_sout  (fx1_vlu_t *vlu, uint8_t set, uint8_t seg,
                          int8_t sout, uint32_t lane_mask);

/* Latch the dynnorm bus (RDU -> VLU point-to-point link). */
void fx1_vlu_latch_dynnorm(fx1_vlu_t *vlu, const fx1_dynnorm_bus_t *bus);

/* One beat: V lanes in, V lanes out. */
void fx1_vlu_beat(fx1_vlu_t *vlu, const int32_t x[FX1_V], int32_t y[FX1_V]);

#ifdef __cplusplus
}
#endif
#endif /* FX1_VLU_H */
