/* SPDX-License-Identifier: Apache-2.0
 *
 * Softmax, composed from RDU + VLU + VPU only.
 * Spec: FX1_Quantized_Operator_Atlas.md, "Part 1 -- Softmax", four passes.
 *
 * Everything this file does that is NOT one of the three blocks is beat
 * assembly -- the job of BUF and AGU, which are out of scope for this phase.
 * Every such place is marked MODELLED BY DRIVER.
 */
#ifndef FX1_SOFTMAX_SEQ_H
#define FX1_SOFTMAX_SEQ_H

#include "fx1_rdu.h"
#include "fx1_vlu.h"
#include "fx1_vpu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bounds the per-row scratch. Matches the existing NeonCPUFallbackSoftmaxInstr
 * contract ("axis_size must be <= 256"), so the two paths reject the same
 * shapes rather than diverging. */
#define FX1_SM_MAX_AXIS 256

/* VLU testing option -- selects how BOTH P2 (exp) and P3 (reciprocal) are
 * evaluated, for a clean order-vs-order A/B comparison:
 *
 *   DIRECT : "1st-order" LUT. P2 reads an exact 256-entry exp table (no
 *            interpolation needed -- its argument is already an exact 8-bit
 *            code, so DIRECT is already the zero-error case, per the Atlas's
 *            own "Discrete INT8 code -> DIRECT, mandatory" row). P3 reads a
 *            256-entry reciprocal table over the mantissa, through
 *            IDX_NORM + linear interpolation between adjacent entries --
 *            this is the genuinely "1st-order" part, and the only place the
 *            two modes actually differ in behaviour.
 *   POLY2  : "2nd-order" LUT. Both P2 and P3 evaluate a 16-segment fitted
 *            quadratic (degree 2) via VLU's Horner engine. Note this is NOT
 *            the Atlas's production default for P2 -- the Atlas recommends
 *            degree 3 for exp specifically (measured 1.09/255 vs 7.0/255
 *            LSB at degree 2) because forcing P2 to degree 3 while P3 stays
 *            degree 2 would confound this comparison with a mixed order.
 *            A production-accuracy "POLY3 exp" path is deliberately not
 *            added here; see hwsim/README.md.
 *   PE_FLAT: Flat "priority-encoder" LUT for P3 only. idx = E = position of the
 *            accumulator's most significant bit (RDU's existing priority
 *            encoder / clz, already exported for dynnorm) drives a flat
 *            32-entry table read -- no mantissa extraction, no
 *            interpolation. P2 (exp) is left at the same exact DIRECT
 *            table.
 *   PE_LOG : Log-scale "priority-encoder" LUT for P3 only. idx = [coarse
 *            E | fine mantissa bits]. E is the accumulator's leading-bit
 *            position (RDU's existing CLZ); fine field is the top
 *            FX1_SM_PE_FINE_BITS bits of the mantissa immediately below it,
 *            reusing VLU's existing vlu_split(). One flat 256-entry table read.
 *   PE     : Alias to PE_LOG.
 */
typedef enum {
    FX1_SM_VLU_DIRECT  = 0,
    FX1_SM_VLU_POLY2   = 1,
    FX1_SM_VLU_POLY1   = 2,
    FX1_SM_VLU_POLY3   = 3,
    FX1_SM_VLU_PE_FLAT = 4,
    FX1_SM_VLU_PE_LOG  = 5,
    FX1_SM_VLU_PE      = 5   /* default / alias to PE_LOG */
} fx1_softmax_vlu_mode_t;

typedef struct {
    uint32_t outer_size;         /* product of dims before axis            */
    uint32_t axis_size;          /* size of the reduction axis, <= 256     */
    uint32_t inner_size;         /* product of dims after axis             */
    int32_t  output_zero_point;  /* Z_y                                    */
    int32_t  m0_out;             /* M_out = 1 / (2^15 * S_y), Q31-encoded  */
    int32_t  n_out;              /* its total shift                        */
    fx1_softmax_vlu_mode_t vlu_mode;  /* DIRECT, POLY1, POLY2, or POLY3    */
} fx1_softmax_desc_t;

typedef struct {
    uint32_t rows;         /* rows processed                                */
    uint32_t sat_count;    /* VPU perf_sat_cnt at the end                   */
    uint8_t  err_ovf;      /* VPU err_ovf, sticky                           */
    uint32_t last_clz;     /* VLU's latched clz after the final row         */
    int32_t  last_sum;     /* Sigma of the final row -- self-test hook      */
    int32_t  last_recip;   /* r of the final row -- self-test hook          */
} fx1_softmax_stats_t;

/* Load default banks (POLY2 + DIRECT) into VLU. Call once. */
void fx1_softmax_load_banks(fx1_vlu_t *vlu);

/* Load banks specific to a given VLU mode into VLU. */
void fx1_softmax_load_banks_mode(fx1_vlu_t *vlu, fx1_softmax_vlu_mode_t mode);

/* Run every row. Returns 0 on success, negative on a rejected descriptor. */
int fx1_softmax_run(const fx1_softmax_desc_t *d,
                    const int8_t *src, int8_t *dst,
                    fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu,
                    fx1_softmax_stats_t *st);

#ifdef __cplusplus
}
#endif
#endif /* FX1_SOFTMAX_SEQ_H */
