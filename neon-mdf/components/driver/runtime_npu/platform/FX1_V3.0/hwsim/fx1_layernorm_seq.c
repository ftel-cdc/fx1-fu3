/* SPDX-License-Identifier: Apache-2.0
 *
 * LayerNorm sequencer model.  Reductions and requant are modelled in C; the
 * 1/sqrt(u) step runs through the real VLU model.
 * Spec: "Full-flow LayerNorm.md" §5-§6; pwl_lut_mapping_en.md Part B - 1/sqrt(x).
 *
 * The affine bias arrives ALREADY DEQUANTIZED as int32 (§4.2.5): the compiler
 * applied R_bias = s_b/s_out, so stage 4 here is a single add.
 */
#include "fx1_layernorm_seq.h"
#include <math.h>
#include <string.h>

#define ALL_LANES 0xFFFFFFFFu

void fx1_layernorm_load_lut(fx1_vlu_t *vlu, const uint16_t lut[512])
{
    uint32_t i;
    for (i = 0u; i < 256u; ++i) {
        fx1_vlu_write_direct(vlu, 0u, (uint16_t)i, (int16_t)lut[i], ALL_LANES);
        fx1_vlu_write_direct(vlu, 1u, (uint16_t)i, (int16_t)lut[256u + i], ALL_LANES);
    }
}

static inline int32_t clamp_8(int64_t v) { return fx1_clamp_i32(v, -128, 127); }

int fx1_layernorm_run(const fx1_layernorm_desc_t *d,
                      const int8_t *src, int8_t *dst,
                      const int8_t *gamma, const int32_t *bias,
                      const uint16_t *lut,
                      fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu)
{
    uint32_t row, j, H;
    fx1_vlu_cfg_t vlu_cfg;
    (void)rdu; (void)vpu;   /* F6: reductions/requant are not yet routed through
                             * the RDU and VPU models.  Tracked separately. */

    /* F1: no dereference of `d` before it has been null-checked. */
    if (!d || !src || !dst || !gamma || !bias || !vlu) return -1;
    H = d->axis_size;
    if (H == 0u || H > FX1_LN_MAX_AXIS) return -1;

    if (lut) fx1_layernorm_load_lut(vlu, lut);

    /* DIRECT + IDX_NORM with k=8, F=8, e_bias=31 gives W = k+F = 16.  Since
     * u <= 255 we have E = 31-clz(u) <= 7 < W, so vlu_split() computes
     *   raw = (u << (16-E)) & 0xFFFF,  seg = raw >> 8,  delta = raw & 0xFF
     * which is exactly §5.2 steps 8-9, and delta is identically 0 (proved
     * exhaustively, §11.2), so the blend is inert.  cfg_table_sel_dyn_en with
     * cfg_table_sel = 0 selects set = E & 1 = parity, matching the set-0 /
     * set-1 split written by fx1_layernorm_load_lut().  Net effect:
     *   y = recip_sqrt_lut[(parity << 8) | sub_idx]. */
    memset(&vlu_cfg, 0, sizeof(vlu_cfg));
    vlu_cfg.cfg_eval_mode        = FX1_VLU_DIRECT;
    vlu_cfg.cfg_idx_mode         = FX1_VLU_IDX_NORM;
    vlu_cfg.cfg_num_segments     = 8;
    vlu_cfg.cfg_seg_shift        = 8;
    vlu_cfg.cfg_e_bias           = 31;
    vlu_cfg.cfg_table_sel_dyn_en = 1;
    fx1_vlu_configure(vlu, &vlu_cfg);

    for (row = 0; row < d->outer_size; ++row) {
        const int8_t *row_src = src + (size_t)row * H;
        int8_t *row_dst = dst + (size_t)row * H;
        int64_t SQ = 0, SD2 = 0;
        double Hf, var, vdq;
        int32_t q_var, q7, u, r, E, E_half;
        fx1_dynnorm_bus_t bus;
        int32_t vlu_in[FX1_V], vlu_out[FX1_V];

        /* P1: SQ = sum q[j] */
        for (j = 0; j < H; ++j) SQ += row_src[j];

        /* P2: SD2 = sum D[j]^2, D[j] = H*q[j] - SQ */
        for (j = 0; j < H; ++j) {
            int64_t dj = (int64_t)H * row_src[j] - SQ;
            SD2 += dj * dj;
        }

        /* F4: llround(), matching LayerNormCPUFallback.cpp.  (int64_t)(x+0.5)
         * double-rounds and disagrees at x = nextafter(0.5, 0). */
        Hf  = (double)H;
        var = d->s_in * d->s_in * (double)SD2 / (Hf * Hf * Hf);
        q_var = clamp_8((int64_t)llround(var / d->s_var) + d->z_var);
        vdq   = d->s_var * (double)(q_var - d->z_var);
        q7    = clamp_8((int64_t)llround((vdq + d->eps) / d->s_7) + d->z_7);
        u     = q7 - d->z_7;

        if (u <= 0) {   /* var + eps quantized to zero: emit Z_out */
            for (j = 0; j < H; ++j) row_dst[j] = (int8_t)clamp_8(d->output_zero_point);
            continue;
        }

        /* P3: VLU rsqrt(u).  F2: every lane initialised; only lane 0 is read. */
        bus.clz   = fx1_clz32((uint32_t)u);
        bus.valid = 1;
        fx1_vlu_latch_dynnorm(vlu, &bus);
        memset(vlu_in,  0, sizeof(vlu_in));
        memset(vlu_out, 0, sizeof(vlu_out));
        vlu_in[0] = u;
        fx1_vlu_beat(vlu, vlu_in, vlu_out);
        r = vlu_out[0];

        E      = 31 - (int32_t)bus.clz;
        E_half = E >> 1;

        /* P4: requant.  F3/F5: fx1_round_shift() is the model set's one
         * rounding primitive (round half away from zero, shift-safe). */
        for (j = 0; j < H; ++j) {
            int64_t dj = (int64_t)H * row_src[j] - SQ;
            int64_t a  = fx1_round_shift(((int64_t)dj * (int64_t)r) * (int64_t)d->m0_div,
                                         d->total_shift_div + E_half);
            int32_t q_div = clamp_8(a + d->z_div);
            int64_t a2 = fx1_round_shift((int64_t)(q_div - d->z_div) * (int64_t)gamma[j]
                                             * (int64_t)d->m0_mul,
                                         d->total_shift_mul);
            int32_t q_mul = clamp_8(a2 + d->z_mul);
            /* Stage 4: plain add.  No multiply, no shift — see §4.2.5. */
            row_dst[j] = (int8_t)clamp_8((int64_t)(q_mul - d->z_mul)
                                         + (int64_t)bias[j]
                                         + (int64_t)d->output_zero_point);
        }
    }
    return 0;
}
