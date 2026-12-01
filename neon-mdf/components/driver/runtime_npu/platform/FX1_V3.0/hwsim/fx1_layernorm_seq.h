/* SPDX-License-Identifier: Apache-2.0
 *
 * LayerNorm, composed from RDU + VLU + VPU.
 * Spec: "Full-flow LayerNorm.md" §5-§6; pwl_lut_mapping_en.md, Part B — 1/√x.
 *
 * The affine bias arrives ALREADY DEQUANTIZED as int32 (§4.2.5): the compiler
 * applied R_bias = s_b/s_out, so stage 4 here is a single add.
 */
#ifndef FX1_LAYERNORM_SEQ_H
#define FX1_LAYERNORM_SEQ_H

#include "fx1_rdu.h"
#include "fx1_vlu.h"
#include "fx1_vpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* acc1 = D[j]*r*M0_div overflows int64 above H = 515; the emitter admits
 * H <= 513 (see "Full-flow LayerNorm.md" §8.1).  Match the emitter so the
 * two sides cannot disagree. */
#define FX1_LN_MAX_AXIS 513

typedef struct {
    uint32_t outer_size;
    uint32_t axis_size;
    double   s_in;
    double   s_var;
    int32_t  z_var;
    double   s_7;
    int32_t  z_7;
    double   eps;
    int32_t  m0_div;
    int32_t  total_shift_div;
    int32_t  z_div;
    int32_t  m0_mul;
    int32_t  total_shift_mul;
    int32_t  z_mul;
    int32_t  output_zero_point;
} fx1_layernorm_desc_t;

/* Load 512-entry rsqrt LUT into VLU (set 0 = [0..255], set 1 = [256..511]). */
void fx1_layernorm_load_lut(fx1_vlu_t *vlu, const uint16_t lut[512]);

int fx1_layernorm_run(const fx1_layernorm_desc_t *d,
                      const int8_t *src, int8_t *dst,
                      const int8_t *gamma, const int32_t *bias,
                      const uint16_t *lut,
                      fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu);

#ifdef __cplusplus
}
#endif
#endif /* FX1_LAYERNORM_SEQ_H */
