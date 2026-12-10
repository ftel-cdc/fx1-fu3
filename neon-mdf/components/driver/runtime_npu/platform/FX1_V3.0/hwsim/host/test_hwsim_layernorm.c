/* SPDX-License-Identifier: Apache-2.0
 *
 * Host unit test for the FX1 LayerNorm behavioural model (fx1_layernorm_seq).
 * Closes defect F7 and tests F1-F5, F8 regression fixes.
 *
 *   make -C hwsim/host run
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../fx1_layernorm_golden.h"
#include "../fx1_layernorm_seq.h"
#include "../fx1_hw_common.h"

static int failures = 0;

static void check(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "PASS" : "FAIL");
    if (!cond)
        ++failures;
}

static inline int32_t clamp8_fallback(int64_t v) {
    return v < -128 ? -128 : (v > 127 ? 127 : (int32_t)v);
}

static inline int64_t round_shift_fallback(int64_t x, int32_t s) {
    if (s <= 0) return (int64_t)((uint64_t)x << (uint32_t)(-s));
    return (x + (1LL << (s - 1))) >> s;
}

/* Fallback reference arithmetic matching LayerNormCPUFallback.cpp */
static void run_cpu_fallback_ref(const fx1_layernorm_desc_t *d,
                                 const int8_t *src, int8_t *dst,
                                 const int8_t *gamma, const int32_t *bias,
                                 const uint16_t *lut)
{
    const uint32_t H = d->axis_size;
    for (uint32_t row = 0; row < d->outer_size; ++row) {
        const int8_t *row_src = src + (size_t)row * H;
        int8_t *row_dst = dst + (size_t)row * H;

        int64_t SQ = 0;
        for (uint32_t j = 0; j < H; ++j) SQ += row_src[j];

        int64_t SD2 = 0;
        for (uint32_t j = 0; j < H; ++j) {
            int64_t dj = (int64_t)H * row_src[j] - SQ;
            SD2 += dj * dj;
        }

        double Hf = (double)H;
        double var = d->s_in * d->s_in * (double)SD2 / (Hf * Hf * Hf);
        int32_t q_var = clamp8_fallback((int64_t)llround(var / d->s_var) + d->z_var);
        double vdq = d->s_var * (double)(q_var - d->z_var);
        int32_t q7 = clamp8_fallback((int64_t)llround((vdq + d->eps) / d->s_7) + d->z_7);
        int32_t u = q7 - d->z_7;

        if (u <= 0) {
            for (uint32_t j = 0; j < H; ++j) row_dst[j] = (int8_t)clamp8_fallback(d->output_zero_point);
            continue;
        }

        int32_t E = 31 - (int32_t)__builtin_clz((uint32_t)u);
        int32_t parity = E & 1, E_half = E >> 1;
        uint32_t raw = (E < 16) ? (((uint32_t)u << (16 - E)) & 0xFFFFu)
                                : (((uint32_t)u >> (E - 16)) & 0xFFFFu);
        uint32_t sub_idx = raw >> 8;
        uint32_t addr = ((uint32_t)parity << 8) | sub_idx;
        const int32_t r = lut[addr];

        for (uint32_t j = 0; j < H; ++j) {
            int64_t dj = (int64_t)H * row_src[j] - SQ;
            int64_t a = round_shift_fallback(((int64_t)dj * (int64_t)r) * (int64_t)d->m0_div,
                                             d->total_shift_div + E_half);
            int32_t q_div = clamp8_fallback(a + d->z_div);
            int64_t a2 = round_shift_fallback((int64_t)(q_div - d->z_div) * (int64_t)gamma[j] * (int64_t)d->m0_mul,
                                              d->total_shift_mul);
            int32_t q_mul = clamp8_fallback(a2 + d->z_mul);
            row_dst[j] = (int8_t)clamp8_fallback((int64_t)(q_mul - d->z_mul)
                                                 + (int64_t)bias[j]
                                                 + (int64_t)d->output_zero_point);
        }
    }
}

/* 1. Golden distributions test */
static void test_golden_distributions(fx1_vlu_t *vlu) {
    int8_t out[FX1_LN_GOLDEN_NUM_ROWS][FX1_LN_GOLDEN_H];
    int ret;
    int bit_exact = 1;

    ret = fx1_layernorm_run(&fx1_ln_golden_desc,
                            (const int8_t *)fx1_ln_golden_in,
                            (int8_t *)out,
                            fx1_ln_golden_gamma,
                            fx1_ln_golden_bias,
                            fx1_ln_golden_rsqrt_lut,
                            NULL, vlu, NULL);
    check(ret == 0, "LayerNorm fx1_layernorm_run execution");

    for (uint32_t r = 0; r < FX1_LN_GOLDEN_NUM_ROWS; ++r) {
        for (uint32_t c = 0; c < FX1_LN_GOLDEN_H; ++c) {
            if (out[r][c] != fx1_ln_golden_out[r][c]) {
                bit_exact = 0;
            }
        }
    }
    check(bit_exact, "LayerNorm 4 distributions bit-exact against golden vectors");
}

/* 2. Degenerate row test (u <= 0, var + eps = 0) */
static void test_degenerate_row(fx1_vlu_t *vlu) {
    fx1_layernorm_desc_t d = fx1_ln_golden_desc;
    d.outer_size = 1;
    d.eps = 0.0; // var + eps == 0 -> u <= 0
    int8_t in_row[FX1_LN_GOLDEN_H];
    int8_t out_row[FX1_LN_GOLDEN_H];
    int all_z_out = 1;

    for (uint32_t i = 0; i < FX1_LN_GOLDEN_H; ++i) {
        in_row[i] = (int8_t)d.z_var; // zero variance
    }

    int ret = fx1_layernorm_run(&d, in_row, out_row,
                                fx1_ln_golden_gamma,
                                fx1_ln_golden_bias,
                                fx1_ln_golden_rsqrt_lut,
                                NULL, vlu, NULL);
    check(ret == 0, "LayerNorm degenerate row run");

    int8_t exp_val = (int8_t)fx1_clamp_i32(d.output_zero_point, -128, 127);
    for (uint32_t i = 0; i < FX1_LN_GOLDEN_H; ++i) {
        if (out_row[i] != exp_val) {
            all_z_out = 0;
        }
    }
    check(all_z_out, "LayerNorm degenerate row outputs clamp8(z_out)");
}

/* 3. Shape boundary checks */
static void test_shape_boundaries(fx1_vlu_t *vlu) {
    fx1_layernorm_desc_t d = fx1_ln_golden_desc;
    d.outer_size = 1;
    int8_t in_buf[1024];
    int8_t out_buf[1024];
    int8_t gamma_buf[1024];
    int32_t bias_buf[1024];
    memset(in_buf, 0, sizeof(in_buf));
    memset(out_buf, 0, sizeof(out_buf));
    memset(gamma_buf, 1, sizeof(gamma_buf));
    memset(bias_buf, 0, sizeof(bias_buf));

    /* H = 1: valid boundary */
    d.axis_size = 1;
    int ret1 = fx1_layernorm_run(&d, in_buf, out_buf, gamma_buf, bias_buf,
                                 fx1_ln_golden_rsqrt_lut, NULL, vlu, NULL);
    check(ret1 == 0, "LayerNorm H = 1 valid boundary check");

    /* H = 513: valid upper boundary */
    d.axis_size = 513;
    int ret513 = fx1_layernorm_run(&d, in_buf, out_buf, gamma_buf, bias_buf,
                                   fx1_ln_golden_rsqrt_lut, NULL, vlu, NULL);
    check(ret513 == 0, "LayerNorm H = 513 valid upper boundary check");

    /* H = 0: invalid */
    d.axis_size = 0;
    int ret0 = fx1_layernorm_run(&d, in_buf, out_buf, gamma_buf, bias_buf,
                                 fx1_ln_golden_rsqrt_lut, NULL, vlu, NULL);
    check(ret0 == -1, "LayerNorm H = 0 invalid rejected (-1)");

    /* H = 514: invalid upper bound (exceeds FX1_LN_MAX_AXIS) */
    d.axis_size = 514;
    int ret514 = fx1_layernorm_run(&d, in_buf, out_buf, gamma_buf, bias_buf,
                                   fx1_ln_golden_rsqrt_lut, NULL, vlu, NULL);
    check(ret514 == -1, "LayerNorm H = 514 rejected (-1, F8 fix)");
}

/* 4. Null pointer regression test (F1 fix) */
static void test_null_guards(fx1_vlu_t *vlu) {
    int8_t dummy[16] = {0};
    int32_t dummy32[16] = {0};

    check(fx1_layernorm_run(NULL, dummy, dummy, dummy, dummy32, NULL, NULL, vlu, NULL) == -1,
          "LayerNorm NULL descriptor returns -1 (no crash, F1 fix)");
    check(fx1_layernorm_run(&fx1_ln_golden_desc, NULL, dummy, dummy, dummy32, NULL, NULL, vlu, NULL) == -1,
          "LayerNorm NULL src returns -1");
    check(fx1_layernorm_run(&fx1_ln_golden_desc, dummy, NULL, dummy, dummy32, NULL, NULL, vlu, NULL) == -1,
          "LayerNorm NULL dst returns -1");
    check(fx1_layernorm_run(&fx1_ln_golden_desc, dummy, dummy, NULL, dummy32, NULL, NULL, vlu, NULL) == -1,
          "LayerNorm NULL gamma returns -1");
    check(fx1_layernorm_run(&fx1_ln_golden_desc, dummy, dummy, dummy, NULL, NULL, NULL, vlu, NULL) == -1,
          "LayerNorm NULL bias returns -1");
    check(fx1_layernorm_run(&fx1_ln_golden_desc, dummy, dummy, dummy, dummy32, NULL, NULL, NULL, NULL) == -1,
          "LayerNorm NULL vlu returns -1");
}

/* 5. Degenerate Interpolation Theorem assertion: frac == 0 for all u in [1, 255] */
static void test_degenerate_interpolation_theorem(void) {
    int frac_all_zero = 1;
    int sub_idx_in_bound = 1;

    for (uint32_t u = 1; u <= 255; ++u) {
        uint32_t clz = fx1_clz32(u);
        int32_t E = 31 - (int32_t)clz;
        uint32_t raw = (E < 16) ? (((uint32_t)u << (16 - E)) & 0xFFFFu)
                                : (((uint32_t)u >> (E - 16)) & 0xFFFFu);
        uint32_t sub_idx = raw >> 8;
        uint32_t frac = raw & 0xFFu;

        if (frac != 0) {
            frac_all_zero = 0;
        }
        if (sub_idx > 254) {
            sub_idx_in_bound = 0;
        }
    }
    check(frac_all_zero, "Degenerate interpolation theorem: frac == 0 for all u in [1,255]");
    check(sub_idx_in_bound, "LUT reachable addresses: sub_idx <= 254 for all u in [1,255]");
}

/* 6. Cross-check against CPU fallback implementation */
static void test_cross_check_cpu_fallback(fx1_vlu_t *vlu) {
    int8_t out_hwsim[FX1_LN_GOLDEN_NUM_ROWS][FX1_LN_GOLDEN_H];
    int8_t out_fallback[FX1_LN_GOLDEN_NUM_ROWS][FX1_LN_GOLDEN_H];

    fx1_layernorm_run(&fx1_ln_golden_desc,
                      (const int8_t *)fx1_ln_golden_in,
                      (int8_t *)out_hwsim,
                      fx1_ln_golden_gamma,
                      fx1_ln_golden_bias,
                      fx1_ln_golden_rsqrt_lut,
                      NULL, vlu, NULL);

    run_cpu_fallback_ref(&fx1_ln_golden_desc,
                         (const int8_t *)fx1_ln_golden_in,
                         (int8_t *)out_fallback,
                         fx1_ln_golden_gamma,
                         fx1_ln_golden_bias,
                         fx1_ln_golden_rsqrt_lut);

    int byte_identical = (memcmp(out_hwsim, out_fallback, sizeof(out_hwsim)) == 0);
    check(byte_identical, "hwsim output byte-identical to CPU fallback on reference layer");
}

int main(void) {
    printf("=== FX1 hwsim: LayerNorm Sequencer & CPU Fallback Unit Test ===\n");
    fx1_vlu_t vlu;
    memset(&vlu, 0, sizeof(vlu));

    test_golden_distributions(&vlu);
    test_degenerate_row(&vlu);
    test_shape_boundaries(&vlu);
    test_null_guards(&vlu);
    test_degenerate_interpolation_theorem();
    test_cross_check_cpu_fallback(&vlu);

    if (failures == 0) {
        printf("=== PASS (0 failures) ===\n");
        return 0;
    } else {
        printf("=== FAIL (%d failures) ===\n", failures);
        return 1;
    }
}
