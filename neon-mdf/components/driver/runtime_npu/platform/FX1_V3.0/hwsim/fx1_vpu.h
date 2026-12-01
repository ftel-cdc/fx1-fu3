/* SPDX-License-Identifier: Apache-2.0
 *
 * VPU -- Vector lane unit.
 * Spec: FX1_Quantized_Operator_Atlas.md, "Part 3 -- VPU", plus the two
 *       dynnorm additions (dynamic shift on M2, per-channel additive term).
 *
 *   y[l] = clamp( ( ((a-z_a) (+) (b-z_b)) * m_o >> n_o ) + z_o + b_o[c], lo, hi )
 */
#ifndef FX1_VPU_H
#define FX1_VPU_H

#include "fx1_hw_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build-time parameters (Atlas: VPU build-time parameter table).
 * PB_DEPTH is reduced from the spec's 4096 to 512 here purely to keep the
 * model's .bss small; the Softmax bring-up is per-tensor and uses channel 0
 * only. Raise it when a per-channel operator (LayerNorm) is brought up. */
#define FX1_VPU_PB_DEPTH 512

/* cfg_comb, 3 b */
typedef enum {
    FX1_VPU_ADD    = 0,
    FX1_VPU_SUB    = 1,
    FX1_VPU_MAX    = 2,
    FX1_VPU_MIN    = 3,
    FX1_VPU_PASS_P = 4,
    FX1_VPU_PASS_Q = 5
} fx1_vpu_comb_t;

/* cfg_act, 2 b */
typedef enum {
    FX1_VPU_ACT_BYPASS = 0,
    FX1_VPU_ACT_CLAMP  = 1,
    FX1_VPU_ACT_LUT    = 2
} fx1_vpu_act_t;

/* cfg_shift_src, 1 b -- the dynnorm addition. */
typedef enum {
    FX1_VPU_SHIFT_PB      = 0,  /* parameter bank n_o[c]; every other operator */
    FX1_VPU_SHIFT_DYNAMIC = 1
} fx1_vpu_shift_src_t;

/* Parameter bank entry: {m_o[c] 32 b, n_o[c] 6 b, b_o[c] 32 b signed}. */
typedef struct {
    int32_t m_o;
    int8_t  n_o;
    int32_t b_o;
} fx1_vpu_pb_entry_t;

typedef struct {
    int32_t             cfg_za, cfg_zb, cfg_zo;  /* 9 b signed each */
    uint8_t             cfg_m1_sel;              /* 0: cfg_ma, 1: operand b */
    int32_t             cfg_ma;                  /* M1 constant multiplier; 1 = pass */
    int8_t              cfg_sb;                  /* 7 b signed barrel shift, +/-63 */
    fx1_vpu_comb_t      cfg_comb;
    uint8_t             cfg_general_rescale;
    fx1_vpu_act_t       cfg_act;
    int32_t             cfg_lo, cfg_hi;
    uint8_t             cfg_out_bytes;           /* 1 = INT8, 4 = INT32 */
    uint8_t             cfg_param_idx_level;
    /* dynnorm additions */
    fx1_vpu_shift_src_t cfg_shift_src;
    uint8_t             cfg_shift_bias;          /* 6 b */
    uint8_t             cfg_shift_halve;         /* 1 b */
} fx1_vpu_cfg_t;

typedef struct {
    fx1_vpu_cfg_t      cfg;
    fx1_vpu_pb_entry_t pb[FX1_VPU_PB_DEPTH];
    uint32_t           clz_latched;
    uint8_t            clz_seen;
    fx1_status_t       status;
} fx1_vpu_t;

void fx1_vpu_configure(fx1_vpu_t *vpu, const fx1_vpu_cfg_t *cfg);
void fx1_vpu_write_pb(fx1_vpu_t *vpu, uint32_t ch, int32_t m_o, int8_t n_o, int32_t b_o);
void fx1_vpu_latch_dynnorm(fx1_vpu_t *vpu, const fx1_dynnorm_bus_t *bus);

/* One beat: two operand streams in, V lanes out.
 * ch is the parameter-bank index carried by a_tiv; pass 0 for a per-tensor pass.
 * b may be NULL when cfg_comb is PASS_P and cfg_m1_sel is 0. */
void fx1_vpu_beat(fx1_vpu_t *vpu, const int32_t a[FX1_V], const int32_t b[FX1_V],
                  uint32_t ch, int32_t y[FX1_V]);

#ifdef __cplusplus
}
#endif
#endif /* FX1_VPU_H */
