/* SPDX-License-Identifier: Apache-2.0
 *
 * On-VP self-test. Freestanding: no libc, no float, no allocation.
 * The float reference lives in the host test (hwsim/host); what runs here is
 * bit-exactness against the generated golden, which is the property the
 * hardware must have.
 */
#include "fx1_hwsim_selftest.h"
#include "fx1_softmax_seq.h"
#include "fx1_softmax_coeffs.h"
#include "fx1_softmax_golden.h"
#include "fx1_layernorm_seq.h"
#include "fx1_layernorm_golden.h"

#include "uart.h"

/* Block instances live in .bss, not on the FreeRTOS task stack: fx1_vlu_t is
 * ~82 KB because the coefficient and table storage is replicated per lane and
 * per set, exactly as the Atlas specifies. A 4 KB task stack cannot hold it. */
static fx1_rdu_t g_rdu;
static fx1_vlu_t g_vlu;
static fx1_vpu_t g_vpu;
static int8_t    g_out[FX1_SM_GOLDEN_LEN];
static int8_t    g_ln_out[FX1_LN_GOLDEN_NUM_ROWS][FX1_LN_GOLDEN_H];

static int g_failures;

static void expect(int cond, const char *what)
{
    if (cond) {
        uart_puts2("[HWSIM] PASS  ", what);
    } else {
        ++g_failures;
        uart_puts2("[HWSIM] FAIL  ", what);
    }
    uart_puts("\r\n");
}

static void zero(void *p, unsigned long n)   /* no <string.h> here */
{
    unsigned char *b = (unsigned char *)p;
    while (n--) *b++ = 0u;
}

static void test_rdu(void)
{
    fx1_rdu_cfg_t c;
    int32_t x[FX1_V], y[FX1_V];
    fx1_dynnorm_bus_t bus;
    uint32_t l;

    bus.clz = 0u; bus.valid = 0u;

    c.cfg_op = FX1_RDU_OP_MAX; c.cfg_axis = FX1_RDU_AXIS_TREE;
    c.cfg_init = -128; c.cfg_active_lanes = FX1_V; c.cfg_bcast = 1u;
    fx1_rdu_configure(&g_rdu, &c);
    for (l = 0u; l < FX1_V; ++l) x[l] = (int32_t)l - 100;
    fx1_rdu_beat(&g_rdu, x, 1u, 0u, y, 0, &bus);
    for (l = 0u; l < FX1_V; ++l) x[l] = (l < 8u) ? (int32_t)(l * 3u) : -128;
    fx1_rdu_set_active_lanes(&g_rdu, 8u);
    fx1_rdu_beat(&g_rdu, x, 0u, 1u, y, 0, &bus);
    expect(y[0] == 21 && y[FX1_V - 1] == 21, "RDU TREE MAX, bcast, active_lanes");

    c.cfg_op = FX1_RDU_OP_SUM; c.cfg_init = 0; c.cfg_bcast = 0u;
    c.cfg_active_lanes = FX1_V;
    fx1_rdu_configure(&g_rdu, &c);
    for (l = 0u; l < FX1_V; ++l) x[l] = 1000;
    bus.valid = 0u;
    fx1_rdu_beat(&g_rdu, x, 1u, 1u, y, 0, &bus);
    expect(y[0] == 32000, "RDU TREE SUM");
    expect(bus.valid == 1u && bus.clz == fx1_clz32(32000u), "RDU y_clz on tlast");

    c.cfg_op = FX1_RDU_OP_SUMSQ;
    fx1_rdu_configure(&g_rdu, &c);
    for (l = 0u; l < FX1_V; ++l) x[l] = 3;
    fx1_rdu_beat(&g_rdu, x, 1u, 1u, y, 0, 0);
    expect(y[0] == 288, "RDU TREE SUMSQ");
}

static void test_vlu(void)
{
    fx1_vlu_cfg_t c;
    int32_t x[FX1_V], y[FX1_V];
    uint32_t i, l;
    int ok;

    c.cfg_eval_mode = FX1_VLU_DIRECT; c.cfg_idx_mode = FX1_VLU_IDX_RAW8;
    c.cfg_fmt = FX1_VLU_FMT_I8; c.cfg_base = 0; c.cfg_table_sel = 2u;
    c.cfg_poly_deg = FX1_VLU_DEG2; c.cfg_num_segments = 4u; c.cfg_seg_shift = 4u;
    c.cfg_coeff_base = 0u; c.cfg_e_bias = 31u; c.cfg_table_sel_dyn_en = 0u;
    fx1_vlu_configure(&g_vlu, &c);
    for (i = 0u; i < 256u; ++i) {
        fx1_vlu_write_direct(&g_vlu, 2u, (uint16_t)i,
                             (int16_t)((int8_t)(i ^ 0x80u)), 0xFFFFFFFFu);
    }
    ok = 1;
    for (i = 0u; i < 256u; ++i) {
        int32_t q = (int32_t)(int8_t)i;
        for (l = 0u; l < FX1_V; ++l) x[l] = q;
        fx1_vlu_beat(&g_vlu, x, y);
        if (y[0] != q) ok = 0;
    }
    expect(ok, "VLU DIRECT exact over all 256 INT8 codes");

    fx1_vlu_write_direct(&g_vlu, 2u, 0x80u, (int16_t)42, 1u << 7);
    for (l = 0u; l < FX1_V; ++l) x[l] = 0;
    fx1_vlu_beat(&g_vlu, x, y);
    expect(y[7] == 42 && y[0] == 0, "VLU per-lane table replication");

    /* POLY exp: the two endpoints are known exactly.
     * 255*exp(0) = 255 at k = 0; the tail segments are fitted to zero.
     *
     * fx1_softmax_load_banks() loads the degree-2 exp bank into
     * FX1_SM_EXP_SET (that is what the mode-select feature's POLY2 path
     * actually reads) -- the Atlas's production degree-3 bank
     * (fx1_sm_exp_coeff) is a separate array it never writes, so this
     * degree-3 check loads it directly rather than assuming it is already
     * resident. */
    fx1_softmax_load_banks(&g_vlu);
    {
        uint32_t seg, k;
        for (seg = 0u; seg < FX1_SM_NSEG; ++seg) {
            for (k = 0u; k <= FX1_SM_EXP_DEG; ++k) {
                fx1_vlu_write_coeff(&g_vlu, FX1_SM_EXP_SET, (uint8_t)seg, (uint8_t)k,
                                    fx1_sm_exp_coeff[seg][k], 0xFFFFFFFFu);
            }
            fx1_vlu_write_sout(&g_vlu, FX1_SM_EXP_SET, (uint8_t)seg,
                               fx1_sm_exp_sout[seg], 0xFFFFFFFFu);
        }
    }
    c.cfg_eval_mode = FX1_VLU_POLY; c.cfg_idx_mode = FX1_VLU_IDX_OFFSET;
    c.cfg_base = 0; c.cfg_table_sel = FX1_SM_EXP_SET;
    c.cfg_poly_deg = FX1_VLU_DEG3; c.cfg_seg_shift = FX1_SM_EXP_F;
    c.cfg_num_segments = 4u; c.cfg_coeff_base = 0u;
    fx1_vlu_configure(&g_vlu, &c);
    for (l = 0u; l < FX1_V; ++l) x[l] = 0;
    fx1_vlu_beat(&g_vlu, x, y);
    expect(y[0] >= 253 && y[0] <= 255, "VLU POLY deg3 exp(0) = 255 +/- 2");
    for (l = 0u; l < FX1_V; ++l) x[l] = -200;
    fx1_vlu_beat(&g_vlu, x, y);
    expect(y[0] == 0, "VLU POLY deg3 exp tail is exactly zero");

    /* DIRECT + IDX_NORM: the "1st-order" reciprocal path's own domain edge
     * (D_norm -> 1.0, idx=0) -- the full sweep and the idx=255 boundary
     * case are covered thoroughly on host (hwsim/host/test_hwsim_softmax.c,
     * same underlying vlu_split()); this is a cheap on-target confirmation
     * that the two representations (POLY2's coeff[] and DIRECT's direct[])
     * are BOTH correctly resident after one fx1_softmax_load_banks() call,
     * not an alternative to the host sweep. */
    fx1_softmax_load_banks(&g_vlu);   /* restore: the deg3 overwrite above only
                                       * touched FX1_SM_EXP_SET's coeff[], but
                                       * reload for a clean, documented state */
    c.cfg_eval_mode = FX1_VLU_DIRECT; c.cfg_idx_mode = FX1_VLU_IDX_NORM;
    c.cfg_table_sel = FX1_SM_RECIP_SET; c.cfg_fmt = FX1_VLU_FMT_U16;
    c.cfg_num_segments = FX1_SM_DIRECT_K; c.cfg_seg_shift = FX1_SM_DIRECT_F;
    fx1_vlu_configure(&g_vlu, &c);
    {
        fx1_dynnorm_bus_t bus;
        uint32_t v_lo = 0x80000000u;   /* mantissa -> 1.0, idx=0 */
        bus.clz = fx1_clz32(v_lo); bus.valid = 1u;
        fx1_vlu_latch_dynnorm(&g_vlu, &bus);
        for (l = 0u; l < FX1_V; ++l) x[l] = (int32_t)v_lo;
        fx1_vlu_beat(&g_vlu, x, y);
        expect(y[0] >= 32760 && y[0] <= 32768,
              "VLU DIRECT+IDX_NORM recip at D_norm -> 1.0");
    }
}

static void test_vpu(void)
{
    fx1_vpu_cfg_t c;
    fx1_dynnorm_bus_t bus;
    int32_t a[FX1_V], b[FX1_V], y[FX1_V];
    uint32_t l;

    c.cfg_za = 5; c.cfg_zb = 0; c.cfg_zo = -3;
    c.cfg_m1_sel = 0u; c.cfg_ma = 1; c.cfg_sb = 0; c.cfg_comb = FX1_VPU_PASS_P;
    c.cfg_general_rescale = 0u; c.cfg_act = FX1_VPU_ACT_BYPASS;
    c.cfg_lo = -128; c.cfg_hi = 127; c.cfg_out_bytes = 1u;
    c.cfg_param_idx_level = 0u; c.cfg_shift_src = FX1_VPU_SHIFT_PB;
    c.cfg_shift_bias = 0u; c.cfg_shift_halve = 0u;
    fx1_vpu_configure(&g_vpu, &c);
    fx1_vpu_write_pb(&g_vpu, 0u, 1073741824, 31, 0);
    for (l = 0u; l < FX1_V; ++l) a[l] = 8;
    fx1_vpu_beat(&g_vpu, a, 0, 0u, y);
    expect(y[0] == -1, "VPU requant, +half away from zero");
    for (l = 0u; l < FX1_V; ++l) a[l] = 2;
    fx1_vpu_beat(&g_vpu, a, 0, 0u, y);
    expect(y[0] == -5, "VPU requant, -half away from zero");

    fx1_vpu_write_pb(&g_vpu, 0u, 1073741824, 31, 10);
    fx1_vpu_beat(&g_vpu, a, 0, 0u, y);
    expect(y[0] == 5, "VPU per-channel additive term b_o[c]");
    fx1_vpu_write_pb(&g_vpu, 0u, 1, 0, 0);

    c.cfg_za = 0; c.cfg_zo = 0; c.cfg_m1_sel = 1u; c.cfg_out_bytes = 4u;
    c.cfg_shift_src = FX1_VPU_SHIFT_DYNAMIC; c.cfg_shift_bias = 31u;
    fx1_vpu_configure(&g_vpu, &c);
    bus.clz = 19u; bus.valid = 1u;                     /* E = 12 */
    fx1_vpu_latch_dynnorm(&g_vpu, &bus);
    for (l = 0u; l < FX1_V; ++l) { a[l] = 200; b[l] = 30000; }
    fx1_vpu_beat(&g_vpu, a, b, 0u, y);
    expect(y[0] == (int32_t)fx1_round_shift(6000000LL, 12),
           "VPU M1 a*b with cfg_shift_src = DYNAMIC");

    c.cfg_shift_halve = 1u;
    fx1_vpu_configure(&g_vpu, &c);
    fx1_vpu_latch_dynnorm(&g_vpu, &bus);
    fx1_vpu_beat(&g_vpu, a, b, 0u, y);
    expect(y[0] == (int32_t)fx1_round_shift(6000000LL, 6),
           "VPU cfg_shift_halve applies floor(E/2)");
}

/* Runs the golden set through ONE vlu_mode. label is a short, fixed-width
 * tag ("DIRECT" / "POLY2 ") so the two UART blocks line up when read
 * side by side -- that comparison is the point of this option. */
static void test_softmax_mode(fx1_softmax_vlu_mode_t mode, const char *label,
                              const int8_t golden_out[FX1_SM_GOLDEN_ROWS][FX1_SM_GOLDEN_LEN],
                              uint32_t golden_checksum)
{
    fx1_softmax_desc_t d;
    fx1_softmax_stats_t st;
    uint32_t r, i, chk = 0u;
    int bitexact = 1;

    fx1_softmax_load_banks(&g_vlu);   /* loads BOTH representations; mode picks which is read */
    d.outer_size = 1u; d.axis_size = FX1_SM_GOLDEN_LEN; d.inner_size = 1u;
    d.output_zero_point = FX1_SM_Z_Y;
    d.m0_out = FX1_SM_M0_OUT; d.n_out = FX1_SM_N_OUT;
    d.vlu_mode = mode;

    for (r = 0u; r < FX1_SM_GOLDEN_ROWS; ++r) {
        if (fx1_softmax_run(&d, fx1_sm_golden_in[r], g_out,
                            &g_rdu, &g_vlu, &g_vpu, &st) != 0) {
            uart_puts2("[HWSIM] FAIL  fx1_softmax_run returned an error, mode=", label);
            uart_puts("\r\n");
            return;
        }
        for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
            if (g_out[i] != golden_out[r][i]) bitexact = 0;
            chk = (chk * 31u + (uint32_t)(uint8_t)g_out[i]) & 0xFFFFFFFFu;
        }
    }
    uart_puts2("[HWSIM] ---- vlu_mode = ", label);
    uart_puts(" ----\r\n");
    if (bitexact) {
        uart_puts("[HWSIM] PASS  Softmax bit-exact against its golden vectors\r\n");
    } else {
        ++g_failures;
        uart_puts("[HWSIM] FAIL  Softmax bit-exact against its golden vectors\r\n");
    }
    if (chk == golden_checksum) {
        uart_puts("[HWSIM] PASS  Softmax output checksum\r\n");
    } else {
        ++g_failures;
        uart_puts("[HWSIM] FAIL  Softmax output checksum\r\n");
    }
    uart_put_hex32("[HWSIM] checksum = ", chk, "\r\n");
    uart_put_u32("[HWSIM] perf_sat_cnt = ", st.sat_count, "\r\n");
    uart_put_u32("[HWSIM] err_ovf = ", (uint32_t)st.err_ovf, "\r\n");
}

static void test_softmax(void)
{
    test_softmax_mode(FX1_SM_VLU_DIRECT, "DIRECT",
                      fx1_sm_golden_out_direct, FX1_SM_GOLDEN_CHECKSUM_DIRECT);
    test_softmax_mode(FX1_SM_VLU_POLY2, "POLY2 ",
                      fx1_sm_golden_out_poly2, FX1_SM_GOLDEN_CHECKSUM_POLY2);
}

static void test_layernorm(void)
{
    int ret = fx1_layernorm_run(&fx1_ln_golden_desc,
                                (const int8_t *)fx1_ln_golden_in,
                                (int8_t *)g_ln_out,
                                fx1_ln_golden_gamma,
                                fx1_ln_golden_bias,
                                fx1_ln_golden_rsqrt_lut,
                                &g_rdu, &g_vlu, &g_vpu);
    expect(ret == 0, "LayerNorm fx1_layernorm_run execution");

    int bitexact = 1;
    uint32_t chk = 0;
    for (uint32_t r = 0; r < FX1_LN_GOLDEN_NUM_ROWS; ++r) {
        for (uint32_t c = 0; c < FX1_LN_GOLDEN_H; ++c) {
            if (g_ln_out[r][c] != fx1_ln_golden_out[r][c]) bitexact = 0;
            chk = (chk * 31u + (uint32_t)(uint8_t)g_ln_out[r][c]) & 0xFFFFFFFFu;
        }
    }
    expect(bitexact, "LayerNorm bit-exact against golden vectors");
    uart_put_hex32("[HWSIM] LayerNorm checksum = ", chk, "\r\n");
}

int fx1_hwsim_selftest(void)
{
    g_failures = 0;
    zero(&g_rdu, sizeof(g_rdu));
    zero(&g_vlu, sizeof(g_vlu));
    zero(&g_vpu, sizeof(g_vpu));

    uart_puts("=======================================================\r\n");
    uart_puts("[HWSIM] FX1 RDU / VLU / VPU model self-test\r\n");
    uart_puts("=======================================================\r\n");

    test_rdu();
    test_vlu();
    test_vpu();
    test_softmax();
    test_layernorm();

    if (g_failures == 0) {
        uart_puts("[HWSIM] RESULT: PASS\r\n");
    } else {
        uart_put_u32("[HWSIM] RESULT: FAIL failures=", (uint32_t)g_failures, "\r\n");
    }
    return g_failures;
}
