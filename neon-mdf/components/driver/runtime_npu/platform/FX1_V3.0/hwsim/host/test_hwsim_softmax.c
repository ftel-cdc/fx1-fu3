/* SPDX-License-Identifier: Apache-2.0
 *
 * Host unit test for the FX1 RDU / VLU / VPU behavioural models.
 *
 * Runs the same block models the firmware runs, and adds the one check the
 * freestanding firmware cannot make: a float reference. Build and run with
 *   make -C hwsim/host run
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../fx1_softmax_coeffs.h"
#include "../fx1_softmax_golden.h"
#include "../fx1_softmax_seq.h"

#define S_X 0.14247316122055054
#define S_Y (1.0 / 256.0)

static int failures = 0;

static void check(int cond, const char *what) {
  printf("%-58s %s\n", what, cond ? "PASS" : "FAIL");
  if (!cond)
    ++failures;
}

/* ---- block-level unit checks -------------------------------------------- */

static void test_rdu(void) {
  fx1_rdu_t rdu;
  fx1_rdu_cfg_t c;
  int32_t x[FX1_V], y[FX1_V];
  fx1_dynnorm_bus_t bus = {0u, 0u};
  uint32_t l;

  /* TREE MAX over 40 elements: 2 beats, second beat 8 active lanes. */
  c.cfg_op = FX1_RDU_OP_MAX;
  c.cfg_axis = FX1_RDU_AXIS_TREE;
  c.cfg_init = -128;
  c.cfg_active_lanes = FX1_V;
  c.cfg_bcast = 1u;
  fx1_rdu_configure(&rdu, &c);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = (int32_t)l - 100;
  fx1_rdu_beat(&rdu, x, 1u, 0u, y, 0, &bus);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = (l < 8u) ? (int32_t)(l * 3) : -128;
  fx1_rdu_set_active_lanes(&rdu, 8u);
  fx1_rdu_beat(&rdu, x, 0u, 1u, y, 0, &bus);
  check(y[0] == 21 && y[FX1_V - 1] == 21,
        "RDU TREE MAX + cfg_bcast + active_lanes");

  /* TREE SUM and the y_clz export that dynnorm depends on. */
  c.cfg_op = FX1_RDU_OP_SUM;
  c.cfg_init = 0;
  c.cfg_bcast = 0u;
  c.cfg_active_lanes = FX1_V;
  fx1_rdu_configure(&rdu, &c);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = 1000;
  bus.valid = 0u;
  fx1_rdu_beat(&rdu, x, 1u, 1u, y, 0, &bus);
  check(y[0] == 32000, "RDU TREE SUM");
  check(bus.valid == 1u && bus.clz == fx1_clz32(32000u),
        "RDU y_clz export on tlast");

  /* LANE MAX: V independent reductions, no tree. */
  c.cfg_op = FX1_RDU_OP_MAX;
  c.cfg_axis = FX1_RDU_AXIS_LANE;
  c.cfg_init = -128;
  fx1_rdu_configure(&rdu, &c);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = (int32_t)l;
  fx1_rdu_beat(&rdu, x, 1u, 0u, y, 0, 0);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = (int32_t)(FX1_V - l);
  fx1_rdu_beat(&rdu, x, 0u, 1u, y, 0, 0);
  check(y[0] == 32 && y[31] == 31, "RDU LANE MAX, per-channel");

  /* SUMSQ: the squarer sits in front of the adder tree. */
  c.cfg_op = FX1_RDU_OP_SUMSQ;
  c.cfg_axis = FX1_RDU_AXIS_TREE;
  c.cfg_init = 0;
  fx1_rdu_configure(&rdu, &c);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = 3;
  fx1_rdu_beat(&rdu, x, 1u, 1u, y, 0, 0);
  check(y[0] == 32 * 9, "RDU TREE SUMSQ");
}

static void test_vlu(void) {
  static fx1_vlu_t vlu;
  fx1_vlu_cfg_t c;
  fx1_dynnorm_bus_t bus;
  int32_t x[FX1_V], y[FX1_V];
  uint32_t i, l;
  double worst;

  memset(&vlu, 0, sizeof(vlu));

  /* DIRECT is exact by construction over an 8-bit code: store f(q), read
   * it back for every one of the 256 values q can take. */
  c.cfg_eval_mode = FX1_VLU_DIRECT;
  c.cfg_idx_mode = FX1_VLU_IDX_RAW8;
  c.cfg_fmt = FX1_VLU_FMT_I8;
  c.cfg_base = 0;
  c.cfg_table_sel = 2u;
  c.cfg_poly_deg = FX1_VLU_DEG2;
  c.cfg_num_segments = 4u;
  c.cfg_seg_shift = 4u;
  c.cfg_coeff_base = 0u;
  c.cfg_e_bias = 31u;
  c.cfg_table_sel_dyn_en = 0u;
  fx1_vlu_configure(&vlu, &c);
  for (i = 0u; i < 256u; ++i) {
    fx1_vlu_write_direct(&vlu, 2u, (uint16_t)i, (int16_t)((int8_t)(i ^ 0x80u)),
                         0xFFFFFFFFu);
  }
  {
    int ok = 1;
    for (i = 0u; i < 256u; ++i) {
      int32_t q = (int32_t)(int8_t)i;
      for (l = 0u; l < FX1_V; ++l)
        x[l] = q;
      fx1_vlu_beat(&vlu, x, y);
      if (y[0] != q)
        ok = 0;
    }
    check(ok, "VLU DIRECT is exact over all 256 INT8 codes");
  }

  /* Per-lane replication: lane 7 holds a different table from the rest. */
  fx1_vlu_write_direct(&vlu, 2u, 0x80u, (int16_t)42, 1u << 7);
  for (l = 0u; l < FX1_V; ++l)
    x[l] = 0;
  fx1_vlu_beat(&vlu, x, y);
  check(y[7] == 42 && y[0] == 0, "VLU per-lane table replication");

  /* POLY, exp bank, OFFSET stage 1: worst absolute error over the whole
   * 8-bit argument domain, against the float function itself.
   *
   * This checks the RAW degree-3 Horner engine's accuracy against the
   * Atlas's production coefficients (fx1_sm_exp_coeff) -- independent of
   * fx1_softmax_seq.c's own wiring. fx1_softmax_load_banks() loads only
   * what the two ACTUAL vlu_mode paths need into FX1_SM_EXP_SET (POLY2's
   * degree-2 fit), never the degree-3 one, since forcing exp to degree 3
   * while the reciprocal stays degree 2 is deliberately excluded from
   * this option (see fx1_softmax_seq.h). So this test loads the degree-3
   * bank itself, directly, rather than assuming load_banks() put it
   * there -- an assumption that silently broke this exact check when
   * load_banks() changed to serve the mode-select feature (it was
   * reading degree-3 config against a degree-2-loaded bank and passed by
   * coincidence at 7.0 LSB < the old, looser tolerance; tightening the
   * check surfaced it). */
  fx1_softmax_load_banks(
      &vlu); /* recip POLY2 bank + both DIRECT tables + exp POLY2 bank */
  {
    uint32_t seg, k;
    for (seg = 0u; seg < FX1_SM_NSEG; ++seg) {
      for (k = 0u; k <= FX1_SM_EXP_DEG; ++k) {
        fx1_vlu_write_coeff(&vlu, FX1_SM_EXP_SET, (uint8_t)seg, (uint8_t)k,
                            fx1_sm_exp_coeff[seg][k], 0xFFFFFFFFu);
      }
      fx1_vlu_write_sout(&vlu, FX1_SM_EXP_SET, (uint8_t)seg,
                         fx1_sm_exp_sout[seg], 0xFFFFFFFFu);
    }
  }
  c.cfg_eval_mode = FX1_VLU_POLY;
  c.cfg_idx_mode = FX1_VLU_IDX_OFFSET;
  c.cfg_base = 0;
  c.cfg_table_sel = FX1_SM_EXP_SET;
  c.cfg_poly_deg = FX1_VLU_DEG3;
  c.cfg_num_segments = 4u;
  c.cfg_seg_shift = FX1_SM_EXP_F;
  fx1_vlu_configure(&vlu, &c);
  worst = 0.0;
  for (i = 0u; i < 256u; ++i) {
    double ref = 255.0 * exp(-S_X * (double)i);
    for (l = 0u; l < FX1_V; ++l)
      x[l] = -(int32_t)i; /* cfg_base - x = i */
    fx1_vlu_beat(&vlu, x, y);
    if (fabs((double)y[0] - ref) > worst)
      worst = fabs((double)y[0] - ref);
  }
  printf("  VLU POLY deg3 exp worst = %.3f / 255 LSB\n", worst);
  check(worst <= 2.0, "VLU POLY deg3 exp within 2 LSB");

  /* POLY, reciprocal bank, IDX_NORM stage 1 driven by a synthetic clz. */
  c.cfg_idx_mode = FX1_VLU_IDX_NORM;
  c.cfg_table_sel = FX1_SM_RECIP_SET;
  c.cfg_poly_deg = FX1_VLU_DEG2;
  c.cfg_seg_shift = FX1_SM_REC_F;
  fx1_vlu_configure(&vlu, &c);
  worst = 0.0;
  for (i = 1u; i < 65536u; i += 7u) {
    uint32_t v = i << 8; /* an arbitrary wide accumulator */
    double ref;
    bus.clz = fx1_clz32(v);
    bus.valid = 1u;
    fx1_vlu_latch_dynnorm(&vlu, &bus);
    for (l = 0u; l < FX1_V; ++l)
      x[l] = (int32_t)v;
    fx1_vlu_beat(&vlu, x, y);
    {
      int32_t E = 31 - (int32_t)bus.clz;
      double mant = (double)v / pow(2.0, (double)E); /* in [1,2) */
      ref = 32768.0 / mant;
    }
    if (fabs((double)y[0] - ref) / ref > worst)
      worst = fabs((double)y[0] - ref) / ref;
  }
  printf("  VLU POLY deg2 recip worst = %.4f %%\n", worst * 100.0);
  check(worst <= 5e-4, "VLU POLY deg2 reciprocal within 0.05%");

  /* DIRECT, reciprocal table, IDX_NORM stage 1 + linear interpolation --
   * the "1st-order" counterpart to the POLY deg2 test just above, same
   * synthetic-clz drive, same target function, only the evaluator (table
   * lerp instead of Horner) and the (k,F) split (8,8 instead of 4,12)
   * differ. */
  c.cfg_eval_mode = FX1_VLU_DIRECT;
  c.cfg_idx_mode = FX1_VLU_IDX_NORM;
  c.cfg_table_sel = FX1_SM_RECIP_SET;
  c.cfg_fmt = FX1_VLU_FMT_U16;
  c.cfg_num_segments = FX1_SM_DIRECT_K;
  c.cfg_seg_shift = FX1_SM_DIRECT_F;
  fx1_vlu_configure(&vlu, &c);
  /* Segment 255 (mantissa in [1+255/256, 2)) has no idx=256 anchor within
   * a 256-entry table, so fx1_vlu.c saturates to a flat value there
   * instead of interpolating -- a real, honest ~0.19% error confined to
   * that ONE of 256 segments, not a regression across the table (see
   * fx1_vlu.c's IDX_NORM+DIRECT branch and fit_softmax_poly.py's
   * measure_direct_recip_error, which report the same split). Folding it
   * into one "worst" number would either hide it beneath the other 255
   * segments' ~0.008% or look like every segment regressed to ~0.19% --
   * both wrong, so it is measured and asserted separately. */
  worst = 0.0;
  {
    double worst_boundary = 0.0;
    for (i = 1u; i < 65536u; i += 7u) {
      uint32_t v = i << 8;
      double ref, err;
      int32_t E, idx;
      bus.clz = fx1_clz32(v);
      bus.valid = 1u;
      fx1_vlu_latch_dynnorm(&vlu, &bus);
      for (l = 0u; l < FX1_V; ++l)
        x[l] = (int32_t)v;
      fx1_vlu_beat(&vlu, x, y);
      E = 31 - (int32_t)bus.clz;
      {
        double mant = (double)v / pow(2.0, (double)E);
        ref = 32768.0 / mant;
      }
      err = fabs((double)y[0] - ref) / ref;
      idx = (E >= 16) ? (int32_t)((v >> (E - 16)) >> 8) & 0xFF
                      : (int32_t)((v << (16 - E)) >> 8) & 0xFF;
      if (idx >= 255) {
        if (err > worst_boundary)
          worst_boundary = err;
      } else {
        if (err > worst)
          worst = err;
      }
    }
    printf("  VLU DIRECT+IDX_NORM recip (lerp) worst = %.4f %% typical, %.4f "
           "%% at "
           "the last segment (idx=255)\n",
           worst * 100.0, worst_boundary * 100.0);
    /* Typical: a 256-point table with linear interpolation is a
     * strictly finer base grid than POLY's 16 segments, so it
     * comfortably beats the 0.05% budget too -- the two "typical"
     * numbers printed here and by the POLY deg2 test just above ARE
     * the A/B comparison fx1_softmax_seq.h's vlu_mode selector exists
     * to let a caller reproduce at the whole-Softmax level. Boundary:
     * bounded well under 1%, the known cost of that one anchor-less
     * segment -- not tightened to 0.05%, which it cannot meet by
     * construction. */
    check(worst <= 5e-4,
          "VLU DIRECT+IDX_NORM reciprocal within 0.05% (typical)");
    check(worst_boundary <= 5e-3,
          "VLU DIRECT+IDX_NORM reciprocal within 0.5% (last segment)");
  }

  /* Exact reconstruction check at the domain's own two edges, where
   * off-by-one segment/table-depth bugs actually show up: D_norm -> 1.0
   * (idx=0, the int16 saturation build_recip_direct_table() applies) and
   * deep into D_norm -> 2.0 (idx=255, the flat-saturate branch in
   * fx1_vlu.c). The second one is expected to read back the FLAT stored
   * value (~16416, fx1_sm_recip_lut[255]), not the true asymptotic
   * target at D_norm=2.0 (~16384) -- that ~0.19% gap IS the boundary
   * segment's known, measured cost from the sweep above, not a fresh
   * failure to re-litigate here. */
  {
    uint32_t v_lo = 0x80000000u, v_hi = 0xFFFFFF00u; /* mantissa ~1.0, ~2.0 */
    bus.clz = fx1_clz32(v_lo);
    bus.valid = 1u;
    fx1_vlu_latch_dynnorm(&vlu, &bus);
    for (l = 0u; l < FX1_V; ++l)
      x[l] = (int32_t)v_lo;
    fx1_vlu_beat(&vlu, x, y);
    check(y[0] >= 32760 && y[0] <= 32768,
          "VLU DIRECT recip at D_norm -> 1.0 (idx=0 boundary)");

    bus.clz = fx1_clz32(v_hi);
    bus.valid = 1u;
    fx1_vlu_latch_dynnorm(&vlu, &bus);
    for (l = 0u; l < FX1_V; ++l)
      x[l] = (int32_t)v_hi;
    fx1_vlu_beat(&vlu, x, y);
    check(y[0] >= 16410 && y[0] <= 16420,
          "VLU DIRECT recip at D_norm -> 2.0 reads the idx=255 flat value");
  }

  /* DIRECT, IDX_PE_FLAT stage 1 -- flat priority-encoder path: idx = E
   * directly (RDU's existing CLZ / y_clz, unchanged), one flat read, no
   * interpolation. Bit-exactness against fx1_sm_recip_pe_flat_lut. */
  c.cfg_eval_mode = FX1_VLU_DIRECT;
  c.cfg_idx_mode = FX1_VLU_IDX_PE_FLAT;
  c.cfg_table_sel = FX1_SM_RECIP_SET;
  c.cfg_fmt = FX1_VLU_FMT_I8;
  c.cfg_num_segments = 0u;
  c.cfg_seg_shift = 0u;
  fx1_vlu_configure(&vlu, &c);
  fx1_softmax_load_banks_mode(&vlu, FX1_SM_VLU_PE_FLAT);
  {
    int ok = 1;
    uint32_t e;
    for (e = 0u; e < 32u; ++e) {
      bus.clz = 31u - e;
      bus.valid = 1u;
      fx1_vlu_latch_dynnorm(&vlu, &bus);
      for (l = 0u; l < FX1_V; ++l)
        x[l] = 0; /* IDX_PE_FLAT ignores x entirely */
      fx1_vlu_beat(&vlu, x, y);
      if (y[0] != fx1_sm_recip_pe_flat_lut[e])
        ok = 0;
    }
    check(ok, "VLU DIRECT+IDX_PE_FLAT reads fx1_sm_recip_pe_flat_lut[E] "
              "exactly, ignoring x");
  }

  /* DIRECT, IDX_PE_LOG stage 1 -- the log-scale priority-encoder path:
   * idx = [coarse E | fine mantissa bits], one flat read, no
   * interpolation. Sweeps every REACHABLE (E, seg) bin -- E in
   * [FX1_SM_PE_E_LO, FX1_SM_PE_E_HI], seg in
   * [0, 2^FX1_SM_PE_FINE_BITS) -- and checks the datapath reproduces
   * the exact per-bin constant fit_softmax_poly.py computed. */
  c.cfg_eval_mode = FX1_VLU_DIRECT;
  c.cfg_idx_mode = FX1_VLU_IDX_PE_LOG;
  c.cfg_table_sel = FX1_SM_RECIP_SET;
  c.cfg_fmt = FX1_VLU_FMT_I8;
  c.cfg_base = FX1_SM_PE_E_LO;
  c.cfg_num_segments = FX1_SM_PE_FINE_BITS;
  c.cfg_seg_shift = 0u;
  fx1_vlu_configure(&vlu, &c);
  fx1_softmax_load_banks_mode(&vlu, FX1_SM_VLU_PE_LOG);
  {
    int ok = 1;
    uint32_t E, seg;
    for (E = FX1_SM_PE_E_LO; E <= FX1_SM_PE_E_HI; ++E) {
      for (seg = 0u; seg < (1u << FX1_SM_PE_FINE_BITS); ++seg) {
        uint32_t xv = (1u << E) | (seg << (E - FX1_SM_PE_FINE_BITS));
        uint32_t idx = ((E - FX1_SM_PE_E_LO) << FX1_SM_PE_FINE_BITS) | seg;
        bus.clz = 31u - E;
        bus.valid = 1u;
        fx1_vlu_latch_dynnorm(&vlu, &bus);
        for (l = 0u; l < FX1_V; ++l)
          x[l] = (int32_t)xv;
        fx1_vlu_beat(&vlu, x, y);
        if (y[0] != fx1_sm_recip_pe_log_lut[idx])
          ok = 0;
      }
    }
    check(
        ok,
        "VLU DIRECT+IDX_PE_LOG reads "
        "fx1_sm_recip_pe_log_lut[(E-E_LO)<<FINE|seg] over every reachable bin");
  }
}

static void test_vpu(void) {
  static fx1_vpu_t vpu;
  fx1_vpu_cfg_t c;
  fx1_dynnorm_bus_t bus;
  int32_t a[FX1_V], b[FX1_V], y[FX1_V];
  uint32_t l;

  memset(&vpu, 0, sizeof(vpu));

  /* Conv/FC epilogue shape: M1 pass, PASS_P, M2 = per-channel rescale,
   * + z_o, clamp to INT8. This is the requantization every operator ends
   * with, and it must round half away from zero. */
  c.cfg_za = 5;
  c.cfg_zb = 0;
  c.cfg_zo = -3;
  c.cfg_m1_sel = 0u;
  c.cfg_ma = 1;
  c.cfg_sb = 0;
  c.cfg_comb = FX1_VPU_PASS_P;
  c.cfg_general_rescale = 0u;
  c.cfg_act = FX1_VPU_ACT_BYPASS;
  c.cfg_lo = -128;
  c.cfg_hi = 127;
  c.cfg_out_bytes = 1u;
  c.cfg_param_idx_level = 0u;
  c.cfg_shift_src = FX1_VPU_SHIFT_PB;
  c.cfg_shift_bias = 0u;
  c.cfg_shift_halve = 0u;
  fx1_vpu_configure(&vpu, &c);
  fx1_vpu_write_pb(&vpu, 0u, 1073741824, 31, 0); /* m_o/2^31 = 0.5 */
  for (l = 0u; l < FX1_V; ++l)
    a[l] = 5 + 3; /* a - z_a = 3 */
  fx1_vpu_beat(&vpu, a, 0, 0u, y);
  check(y[0] == 2 - 3,
        "VPU requantize, round half away from zero (3*0.5 -> 2)");

  for (l = 0u; l < FX1_V; ++l)
    a[l] = 5 - 3; /* a - z_a = -3 */
  fx1_vpu_beat(&vpu, a, 0, 0u, y);
  check(y[0] == -2 - 3, "VPU requantize, negative half away from zero");

  /* b_o[c]: the per-channel additive term. Default 0 must reproduce the
   * scalar-z_o-only behaviour every operator before LayerNorm uses. */
  fx1_vpu_write_pb(&vpu, 0u, 1073741824, 31, 10);
  fx1_vpu_beat(&vpu, a, 0, 0u, y);
  check(y[0] == -2 - 3 + 10, "VPU per-channel additive term b_o[c]");
  fx1_vpu_write_pb(&vpu, 0u, 1073741824, 31, 0);

  /* Saturation counter. */
  c.cfg_zo = 0;
  fx1_vpu_configure(&vpu, &c);
  fx1_vpu_write_pb(&vpu, 0u, 1, 0, 0);
  for (l = 0u; l < FX1_V; ++l)
    a[l] = 100000;
  fx1_vpu_beat(&vpu, a, 0, 0u, y);
  check(y[0] == 127 && vpu.status.perf_sat_cnt == FX1_V,
        "VPU S6 saturation + perf_sat_cnt");

  /* M1 operand-multiply plus DYNAMIC shift -- Softmax P4a's exact shape. */
  c.cfg_za = 0;
  c.cfg_zb = 0;
  c.cfg_zo = 0;
  c.cfg_m1_sel = 1u;
  c.cfg_out_bytes = 4u;
  c.cfg_shift_src = FX1_VPU_SHIFT_DYNAMIC;
  c.cfg_shift_bias = 31u;
  c.cfg_shift_halve = 0u;
  fx1_vpu_configure(&vpu, &c);
  fx1_vpu_write_pb(&vpu, 0u, 1, 0, 0);
  bus.clz = 31u - 12u;
  bus.valid = 1u; /* E = 12 */
  fx1_vpu_latch_dynnorm(&vpu, &bus);
  for (l = 0u; l < FX1_V; ++l) {
    a[l] = 200;
    b[l] = 30000;
  }
  fx1_vpu_beat(&vpu, a, b, 0u, y);
  check(y[0] == (int32_t)fx1_round_shift(200LL * 30000LL, 12),
        "VPU M1 a*b with cfg_shift_src = DYNAMIC");

  /* cfg_shift_halve is rsqrt's, not Softmax's -- assert it is separable. */
  c.cfg_shift_halve = 1u;
  fx1_vpu_configure(&vpu, &c);
  fx1_vpu_latch_dynnorm(&vpu, &bus);
  fx1_vpu_beat(&vpu, a, b, 0u, y);
  check(y[0] == (int32_t)fx1_round_shift(200LL * 30000LL, 6),
        "VPU cfg_shift_halve applies floor(E/2)");
}

/* ---- end-to-end ---------------------------------------------------------- */

static void
run_softmax_mode(fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu,
                 fx1_softmax_vlu_mode_t mode, const char *label,
                 const int8_t golden_out[FX1_SM_GOLDEN_ROWS][FX1_SM_GOLDEN_LEN],
                 uint32_t golden_checksum, int lsb_budget) {
  fx1_softmax_desc_t d;
  fx1_softmax_stats_t st;
  int8_t out[FX1_SM_GOLDEN_LEN];
  uint32_t r, i, chk = 0u;
  int bitexact = 1, worst_float = 0;
  char buf[96];

  memset(rdu, 0, sizeof(*rdu));
  memset(vlu, 0, sizeof(*vlu));
  memset(vpu, 0, sizeof(*vpu));
  fx1_softmax_load_banks_mode(vlu, mode);

  d.outer_size = 1u;
  d.axis_size = FX1_SM_GOLDEN_LEN;
  d.inner_size = 1u;
  d.output_zero_point = FX1_SM_Z_Y;
  d.m0_out = FX1_SM_M0_OUT;
  d.n_out = FX1_SM_N_OUT;
  d.vlu_mode = mode;

  for (r = 0u; r < FX1_SM_GOLDEN_ROWS; ++r) {
    double ref[FX1_SM_GOLDEN_LEN], sum = 0.0, mx = -1e30;
    if (fx1_softmax_run(&d, fx1_sm_golden_in[r], out, rdu, vlu, vpu, &st) !=
        0) {
      check(0, "fx1_softmax_run returned an error");
      return;
    }
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
      if (out[i] != golden_out[r][i])
        bitexact = 0;
      chk = (chk * 31u + (uint32_t)(uint8_t)out[i]) & 0xFFFFFFFFu;
    }
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
      double v = (double)fx1_sm_golden_in[r][i] * S_X;
      if (v > mx)
        mx = v;
    }
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
      ref[i] = exp((double)fx1_sm_golden_in[r][i] * S_X - mx);
      sum += ref[i];
    }
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
      long q = lround(ref[i] / sum / S_Y) + FX1_SM_Z_Y;
      if (q < -128)
        q = -128;
      if (q > 127)
        q = 127;
      {
        int dlt = (int)(out[i] - q);
        if (dlt < 0)
          dlt = -dlt;
        if (dlt > worst_float)
          worst_float = dlt;
      }
    }
  }

  snprintf(buf, sizeof(buf),
           "Softmax[%s] bit-exact against the generated golden", label);
  check(bitexact, buf);
  snprintf(buf, sizeof(buf), "Softmax[%s] output checksum matches", label);
  check(chk == golden_checksum, buf);
  printf("  Softmax[%s] worst |hw - float reference| = %d LSB\n", label,
         worst_float);
  snprintf(buf, sizeof(buf), "Softmax[%s] within %d LSB of the float reference",
           label, lsb_budget);
  check(worst_float <= lsb_budget, buf);
}

typedef struct {
  const char *dataset;
  const char *mode_name;
  uint32_t total_elements;
  uint32_t exact_matches;
  uint32_t diff_1;
  uint32_t diff_2;
  uint32_t diff_gt_2;
  int32_t max_abs_diff;
  double mean_abs_diff;
  double rmse;
  uint32_t checksum;
} softmax_acc_stat_t;

static void evaluate_accuracy(fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu,
                              fx1_softmax_vlu_mode_t mode,
                              const char *mode_name, const char *dataset_name,
                              const int8_t *src, uint32_t num_rows,
                              uint32_t cols, softmax_acc_stat_t *stat) {
  fx1_softmax_desc_t d;
  fx1_softmax_stats_t st;
  uint32_t r, c;
  uint32_t chk = 0u;
  int8_t *out = (int8_t *)malloc(cols);
  double sq_sum = 0.0;
  int64_t abs_sum = 0;

  memset(stat, 0, sizeof(*stat));
  stat->dataset = dataset_name;
  stat->mode_name = mode_name;
  stat->total_elements = num_rows * cols;

  memset(rdu, 0, sizeof(*rdu));
  memset(vlu, 0, sizeof(*vlu));
  memset(vpu, 0, sizeof(*vpu));
  fx1_softmax_load_banks_mode(vlu, mode);

  d.outer_size = 1u;
  d.axis_size = cols;
  d.inner_size = 1u;
  d.output_zero_point = FX1_SM_Z_Y;
  d.m0_out = FX1_SM_M0_OUT;
  d.n_out = FX1_SM_N_OUT;
  d.vlu_mode = mode;

  for (r = 0u; r < num_rows; ++r) {
    const int8_t *row_in = src + r * cols;
    double mx = -1e30;
    double sum = 0.0;
    double *exps = (double *)malloc(cols * sizeof(double));

    if (fx1_softmax_run(&d, row_in, out, rdu, vlu, vpu, &st) != 0) {
      check(0, "fx1_softmax_run returned an error during accuracy evaluation");
      free(exps);
      free(out);
      return;
    }

    for (c = 0u; c < cols; ++c) {
      double v = (double)row_in[c] * S_X;
      if (v > mx)
        mx = v;
      chk = (chk * 31u + (uint32_t)(uint8_t)out[c]) & 0xFFFFFFFFu;
    }
    for (c = 0u; c < cols; ++c) {
      exps[c] = exp((double)row_in[c] * S_X - mx);
      sum += exps[c];
    }
    for (c = 0u; c < cols; ++c) {
      long q = lround(exps[c] / sum / S_Y) + FX1_SM_Z_Y;
      if (q < -128)
        q = -128;
      if (q > 127)
        q = 127;
      int dlt = (int)out[c] - (int)q;
      int abs_dlt = (dlt < 0) ? -dlt : dlt;

      abs_sum += abs_dlt;
      sq_sum += (double)abs_dlt * (double)abs_dlt;
      if (abs_dlt > stat->max_abs_diff)
        stat->max_abs_diff = abs_dlt;

      if (abs_dlt == 0)
        stat->exact_matches++;
      else if (abs_dlt == 1)
        stat->diff_1++;
      else if (abs_dlt == 2)
        stat->diff_2++;
      else
        stat->diff_gt_2++;
    }
    free(exps);
  }
  free(out);

  stat->checksum = chk;
  stat->mean_abs_diff = (double)abs_sum / (double)stat->total_elements;
  stat->rmse = sqrt(sq_sum / (double)stat->total_elements);
}

static void run_bitwise_accuracy_suite(void) {
  static fx1_rdu_t rdu;
  static fx1_vlu_t vlu;
  static fx1_vpu_t vpu;
  static int8_t synth_rows[100 * 77];
  static int8_t attn_rows[8 * 77 * 77];
  uint32_t i;
  uint32_t state = 0x87654321u;
  softmax_acc_stat_t stats[18];
  uint32_t stat_cnt = 0;

  /* Generate 100 diverse synthetic rows */
  for (i = 0u; i < 100u; ++i) {
    int span = (i < 25u) ? 6 : ((i < 60u) ? 32 : 128);
    uint32_t j;
    for (j = 0u; j < 77u; ++j) {
      state = (state * 1103515245u + 12345u) & 0x7FFFFFFFu;
      synth_rows[i * 77u + j] =
          (int8_t)((int32_t)(state % (uint32_t)(2 * span)) - span);
    }
  }

  /* Attention shape rows: replicate golden rows */
  for (i = 0u; i < 8u * 77u * 77u; ++i) {
    attn_rows[i] = fx1_sm_golden_in[i % FX1_SM_GOLDEN_ROWS][i % 77u];
  }

  const struct {
    fx1_softmax_vlu_mode_t mode;
    const char *name;
  } test_modes[] = {
      {FX1_SM_VLU_DIRECT, "DIRECT"},   {FX1_SM_VLU_POLY1, "POLY1"},
      {FX1_SM_VLU_POLY2, "POLY2"},     {FX1_SM_VLU_POLY3, "POLY3"},
      {FX1_SM_VLU_PE_FLAT, "PE_FLAT"}, {FX1_SM_VLU_PE_LOG, "PE_LOG"}};

  printf("\n=== RUNNING 6-MODE BIT-WISE ACCURACY EVALUATION VS FLOAT REFERENCE "
         "===\n");
  for (int m = 0; m < 6; ++m) {
    evaluate_accuracy(&rdu, &vlu, &vpu, test_modes[m].mode, test_modes[m].name,
                      "Golden_8x77", (const int8_t *)fx1_sm_golden_in, 8u, 77u,
                      &stats[stat_cnt++]);
    evaluate_accuracy(&rdu, &vlu, &vpu, test_modes[m].mode, test_modes[m].name,
                      "Synth_100x77", synth_rows, 100u, 77u,
                      &stats[stat_cnt++]);
    evaluate_accuracy(&rdu, &vlu, &vpu, test_modes[m].mode, test_modes[m].name,
                      "Attention_8x77x77", attn_rows, 8u * 77u, 77u,
                      &stats[stat_cnt++]);
  }

  /* Print table to stdout */
  printf("\n%-18s %-8s %-8s %-10s %-10s %-8s %-10s %-8s\n", "Dataset", "Mode",
         "Elements", "Exact(%)", "Diff1(%)", "MaxDiff", "MeanDiff", "RMSE");
  printf("---------------------------------------------------------------------"
         "-------------------\n");
  for (i = 0; i < stat_cnt; ++i) {
    printf("%-18s %-8s %-8u %9.2f%% %9.2f%% %8d %10.4f %8.4f\n",
           stats[i].dataset, stats[i].mode_name, stats[i].total_elements,
           (double)stats[i].exact_matches * 100.0 / stats[i].total_elements,
           (double)stats[i].diff_1 * 100.0 / stats[i].total_elements,
           stats[i].max_abs_diff, stats[i].mean_abs_diff, stats[i].rmse);
  }
  printf("---------------------------------------------------------------------"
         "-------------------\n");

  /* Write CSV file to hwsim/ and SCRATCH/ */
#ifndef NEON_STUDIO_WORKSPACE
#define NEON_STUDIO_WORKSPACE "/workspace/ai_software/fx1_vp"
#endif
  const char *env_ws = getenv("WORKSPACE");
  const char *ws = (env_ws && env_ws[0] != '\0') ? env_ws : NEON_STUDIO_WORKSPACE;
  char scratch_csv[512];
  snprintf(scratch_csv, sizeof(scratch_csv), "%s/SCRATCH/fx1_softmax_bitwise_accuracy_modes.csv", ws);

  const char *csv_paths[] = {"../fx1_softmax_bitwise_accuracy_modes.csv",
                             scratch_csv};

  for (int p = 0; p < 2; ++p) {
    FILE *f = fopen(csv_paths[p], "w");
    if (f) {
      fprintf(f, "dataset,mode,total_elements,exact_matches,exact_pct,diff_1_"
                 "lsb,diff_1_pct,diff_2_lsb,diff_2_pct,diff_gt_2_lsb,diff_gt_2_"
                 "pct,max_abs_diff_lsb,mean_abs_diff_lsb,rmse,checksum\n");
      for (i = 0; i < stat_cnt; ++i) {
        double exact_pct =
            (double)stats[i].exact_matches * 100.0 / stats[i].total_elements;
        double d1_pct =
            (double)stats[i].diff_1 * 100.0 / stats[i].total_elements;
        double d2_pct =
            (double)stats[i].diff_2 * 100.0 / stats[i].total_elements;
        double d_gt2_pct =
            (double)stats[i].diff_gt_2 * 100.0 / stats[i].total_elements;
        fprintf(f,
                "%s,%s,%u,%u,%.2f%%,%u,%.2f%%,%u,%.2f%%,%u,%.2f%%,%d,%.4f,%.4f,"
                "0x%08X\n",
                stats[i].dataset, stats[i].mode_name, stats[i].total_elements,
                stats[i].exact_matches, exact_pct, stats[i].diff_1, d1_pct,
                stats[i].diff_2, d2_pct, stats[i].diff_gt_2, d_gt2_pct,
                stats[i].max_abs_diff, stats[i].mean_abs_diff, stats[i].rmse,
                stats[i].checksum);
      }
      fclose(f);
      printf("Saved CSV accuracy report: %s\n", csv_paths[p]);
    }
  }
}

static void test_softmax(void) {
  static fx1_rdu_t rdu;
  static fx1_vlu_t vlu;
  static fx1_vpu_t vpu;
  fx1_softmax_desc_t d;
  fx1_softmax_stats_t st;
  uint32_t i;

  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_DIRECT, "DIRECT",
                   fx1_sm_golden_out_direct, FX1_SM_GOLDEN_CHECKSUM_DIRECT, 2);
  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_POLY1, "POLY1 ",
                   fx1_sm_golden_out_poly1, FX1_SM_GOLDEN_CHECKSUM_POLY1, 25);
  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_POLY2, "POLY2 ",
                   fx1_sm_golden_out_poly2, FX1_SM_GOLDEN_CHECKSUM_POLY2, 8);
  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_POLY3, "POLY3 ",
                   fx1_sm_golden_out_poly3, FX1_SM_GOLDEN_CHECKSUM_POLY3, 2);
  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_PE_FLAT, "PE_FLAT",
                   fx1_sm_golden_out_pe_flat, FX1_SM_GOLDEN_CHECKSUM_PE_FLAT,
                   40);
  run_softmax_mode(&rdu, &vlu, &vpu, FX1_SM_VLU_PE_LOG, "PE_LOG ",
                   fx1_sm_golden_out_pe_log, FX1_SM_GOLDEN_CHECKSUM_PE_LOG, 8);

  /* Shape handling (inner_size stride) is orthogonal to vlu_mode */
  fx1_softmax_load_banks_mode(&vlu, FX1_SM_VLU_POLY2);
  d.outer_size = 1u;
  d.axis_size = FX1_SM_GOLDEN_LEN;
  d.inner_size = 1u;
  d.output_zero_point = FX1_SM_Z_Y;
  d.m0_out = FX1_SM_M0_OUT;
  d.n_out = FX1_SM_N_OUT;
  d.vlu_mode = FX1_SM_VLU_POLY2;
  {
    static int8_t src2[FX1_SM_GOLDEN_LEN * 3];
    static int8_t dst2[FX1_SM_GOLDEN_LEN * 3];
    int ok = 1;
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i)
      src2[i * 3u + 1u] = fx1_sm_golden_in[0][i];
    d.inner_size = 3u;
    fx1_softmax_run(&d, src2, dst2, &rdu, &vlu, &vpu, &st);
    for (i = 0u; i < FX1_SM_GOLDEN_LEN; ++i) {
      if (dst2[i * 3u + 1u] != fx1_sm_golden_out_poly2[0][i])
        ok = 0;
    }
    d.inner_size = 1u;
    check(ok, "Softmax with inner_size = 3 (strided axis)");
  }

  /* Full 8-head CLIP attention shape, both modes */
  {
    static int8_t src3[8 * 77 * 77];
    static int8_t dst3[8 * 77 * 77];
    for (i = 0u; i < sizeof(src3); ++i) {
      src3[i] = fx1_sm_golden_in[i % FX1_SM_GOLDEN_ROWS][i % 77u];
    }
    d.outer_size = 8u * 77u;
    d.axis_size = 77u;
    d.inner_size = 1u;

    d.vlu_mode = FX1_SM_VLU_DIRECT;
    fx1_softmax_load_banks_mode(&vlu, FX1_SM_VLU_DIRECT);
    check(fx1_softmax_run(&d, src3, dst3, &rdu, &vlu, &vpu, &st) == 0 &&
              st.rows == 8u * 77u,
          "Softmax[DIRECT] over the graph's 8x77x77 attention shape");
    printf("  DIRECT: err_ovf = %u, perf_sat_cnt = %u\n", st.err_ovf,
           st.sat_count);

    d.vlu_mode = FX1_SM_VLU_POLY2;
    fx1_softmax_load_banks_mode(&vlu, FX1_SM_VLU_POLY2);
    check(fx1_softmax_run(&d, src3, dst3, &rdu, &vlu, &vpu, &st) == 0 &&
              st.rows == 8u * 77u,
          "Softmax[POLY2 ] over the graph's 8x77x77 attention shape");
    printf("  POLY2 : err_ovf = %u, perf_sat_cnt = %u\n", st.err_ovf,
           st.sat_count);
  }

  /* Execute the 4-mode bit-wise accuracy evaluation suite and generate CSV */
  run_bitwise_accuracy_suite();
}

int main(void) {
  printf("=== FX1 hwsim: RDU / VLU / VPU, Softmax bring-up ===\n");
  test_rdu();
  test_vlu();
  test_vpu();
  test_softmax();
  printf("=== %s (%d failure%s) ===\n", failures ? "FAIL" : "PASS", failures,
         failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
