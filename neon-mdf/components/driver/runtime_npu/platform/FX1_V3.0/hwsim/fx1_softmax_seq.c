/* SPDX-License-Identifier: Apache-2.0 */
#include "fx1_softmax_seq.h"
#include "fx1_softmax_coeffs.h"

#define ALL_LANES 0xFFFFFFFFu

void fx1_softmax_load_banks_mode(fx1_vlu_t *vlu, fx1_softmax_vlu_mode_t mode)
{
    uint32_t i, j;

    if (mode == FX1_SM_VLU_DIRECT) {
        for (i = 0u; i < 256u; ++i) {
            fx1_vlu_write_direct(vlu, FX1_SM_EXP_SET, (uint16_t)i,
                                 fx1_sm_exp_lut[i], ALL_LANES);
            fx1_vlu_write_direct(vlu, FX1_SM_RECIP_SET, (uint16_t)i,
                                 fx1_sm_recip_lut[i], ALL_LANES);
        }
    } else if (mode == FX1_SM_VLU_PE_FLAT) {
        for (i = 0u; i < 256u; ++i) {
            fx1_vlu_write_direct(vlu, FX1_SM_EXP_SET, (uint16_t)i,
                                 fx1_sm_exp_lut[i], ALL_LANES);   /* P2 stays DIRECT/exact */
        }
        for (i = 0u; i < 32u; ++i) {
            fx1_vlu_write_direct(vlu, FX1_SM_RECIP_SET, (uint16_t)i,
                                 fx1_sm_recip_pe_flat_lut[i], ALL_LANES);
        }
    } else if (mode == FX1_SM_VLU_PE_LOG) {
        for (i = 0u; i < 256u; ++i) {
            fx1_vlu_write_direct(vlu, FX1_SM_EXP_SET, (uint16_t)i,
                                 fx1_sm_exp_lut[i], ALL_LANES);   /* P2 stays DIRECT/exact */
        }
        for (i = 0u; i < 256u; ++i) {
            fx1_vlu_write_direct(vlu, FX1_SM_RECIP_SET, (uint16_t)i,
                                 fx1_sm_recip_pe_log_lut[i], ALL_LANES);
        }
    } else if (mode == FX1_SM_VLU_POLY1) {
        for (i = 0u; i < FX1_SM_NSEG; ++i) {
            for (j = 0u; j <= FX1_SM_EXP_DEG1; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_EXP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_exp_deg1_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_EXP_SET, (uint8_t)i,
                               fx1_sm_exp_deg1_sout[i], ALL_LANES);

            for (j = 0u; j <= FX1_SM_REC_DEG1; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_RECIP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_recip_deg1_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_RECIP_SET, (uint8_t)i,
                               fx1_sm_recip_deg1_sout[i], ALL_LANES);
        }
    } else if (mode == FX1_SM_VLU_POLY3) {
        for (i = 0u; i < FX1_SM_NSEG; ++i) {
            for (j = 0u; j <= FX1_SM_EXP_DEG; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_EXP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_exp_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_EXP_SET, (uint8_t)i,
                               fx1_sm_exp_sout[i], ALL_LANES);

            for (j = 0u; j <= FX1_SM_REC_DEG3; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_RECIP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_recip_deg3_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_RECIP_SET, (uint8_t)i,
                               fx1_sm_recip_deg3_sout[i], ALL_LANES);
        }
    } else { /* FX1_SM_VLU_POLY2 */
        for (i = 0u; i < FX1_SM_NSEG; ++i) {
            for (j = 0u; j <= FX1_SM_EXP_DEG2; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_EXP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_exp_deg2_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_EXP_SET, (uint8_t)i,
                               fx1_sm_exp_deg2_sout[i], ALL_LANES);

            for (j = 0u; j <= FX1_SM_REC_DEG; ++j) {
                fx1_vlu_write_coeff(vlu, FX1_SM_RECIP_SET, (uint8_t)i, (uint8_t)j,
                                    fx1_sm_recip_coeff[i][j], ALL_LANES);
            }
            fx1_vlu_write_sout(vlu, FX1_SM_RECIP_SET, (uint8_t)i,
                               fx1_sm_recip_sout[i], ALL_LANES);
        }
    }
}

void fx1_softmax_load_banks(fx1_vlu_t *vlu)
{
    uint32_t i;
    /* Default: load both POLY2 banks and DIRECT tables resident */
    fx1_softmax_load_banks_mode(vlu, FX1_SM_VLU_POLY2);
    for (i = 0u; i < 256u; ++i) {
        fx1_vlu_write_direct(vlu, FX1_SM_EXP_SET, (uint16_t)i,
                             fx1_sm_exp_lut[i], ALL_LANES);
        fx1_vlu_write_direct(vlu, FX1_SM_RECIP_SET, (uint16_t)i,
                             fx1_sm_recip_lut[i], ALL_LANES);
    }
}

/* --- pass configurations, one per Atlas pass ------------------------------ */

static void cfg_p1_max(fx1_rdu_t *rdu, uint8_t lanes)
{
    fx1_rdu_cfg_t c;
    c.cfg_op           = FX1_RDU_OP_MAX;
    c.cfg_axis         = FX1_RDU_AXIS_TREE;
    c.cfg_init         = -128;              /* q is INT8; -128 is the identity */
    c.cfg_active_lanes = lanes;
    c.cfg_bcast        = 1u;                /* m must reach every lane        */
    fx1_rdu_configure(rdu, &c);
}

static void cfg_p2_exp(fx1_vlu_t *vlu, int32_t row_max,
                       fx1_softmax_vlu_mode_t mode)
{
    fx1_vlu_cfg_t c;
    c.cfg_idx_mode         = FX1_VLU_IDX_OFFSET;   /* x' = clamp(m - q, 0, 255) */
    c.cfg_base             = row_max;              /* driven live by RDU's max  */
    c.cfg_table_sel        = FX1_SM_EXP_SET;
    c.cfg_coeff_base       = 0u;
    c.cfg_e_bias           = 31u;                  /* unused: not IDX_NORM      */
    c.cfg_table_sel_dyn_en = 0u;
    if (mode == FX1_SM_VLU_DIRECT || mode == FX1_SM_VLU_PE_FLAT || mode == FX1_SM_VLU_PE_LOG) {
        c.cfg_eval_mode    = FX1_VLU_DIRECT;
        c.cfg_fmt          = FX1_VLU_FMT_U8;       /* exp_lut is UQ8, 0..255    */
        c.cfg_poly_deg     = FX1_VLU_DEG2;         /* unused in DIRECT          */
        c.cfg_num_segments = 0u; c.cfg_seg_shift = 0u;
    } else {
        c.cfg_eval_mode    = FX1_VLU_POLY;
        c.cfg_fmt          = FX1_VLU_FMT_I8;       /* unused in POLY            */
        if (mode == FX1_SM_VLU_POLY1)      c.cfg_poly_deg = FX1_VLU_DEG1;
        else if (mode == FX1_SM_VLU_POLY3) c.cfg_poly_deg = FX1_VLU_DEG3;
        else                               c.cfg_poly_deg = FX1_VLU_DEG2;
        c.cfg_num_segments = 4u;                   /* k = 4                     */
        c.cfg_seg_shift    = FX1_SM_EXP_F;         /* F = 4; k + F = 8 exactly  */
    }
    fx1_vlu_configure(vlu, &c);
}

static void cfg_p2_sum(fx1_rdu_t *rdu, uint8_t lanes)
{
    fx1_rdu_cfg_t c;
    c.cfg_op           = FX1_RDU_OP_SUM;
    c.cfg_axis         = FX1_RDU_AXIS_TREE;
    c.cfg_init         = 0;
    c.cfg_active_lanes = lanes;
    c.cfg_bcast        = 0u;
    fx1_rdu_configure(rdu, &c);
}

static void cfg_p3_recip(fx1_vlu_t *vlu, fx1_softmax_vlu_mode_t mode)
{
    fx1_vlu_cfg_t c;
    c.cfg_fmt              = FX1_VLU_FMT_I8;
    c.cfg_base             = 0;
    c.cfg_table_sel        = FX1_SM_RECIP_SET;
    c.cfg_coeff_base       = 0u;
    c.cfg_e_bias           = 31u;                  /* 32-bit accumulator        */
    c.cfg_table_sel_dyn_en = 0u;                   /* single bank: no parity    */
    if (mode == FX1_SM_VLU_PE_FLAT) {
        c.cfg_eval_mode    = FX1_VLU_DIRECT;
        c.cfg_idx_mode     = FX1_VLU_IDX_PE_FLAT;  /* idx = E, no split at all  */
        c.cfg_poly_deg     = FX1_VLU_DEG2;         /* unused                    */
        c.cfg_num_segments = 0u; c.cfg_seg_shift = 0u;  /* unused: no split     */
    } else if (mode == FX1_SM_VLU_PE_LOG) {
        c.cfg_eval_mode    = FX1_VLU_DIRECT;
        c.cfg_idx_mode     = FX1_VLU_IDX_PE_LOG;
        c.cfg_base         = FX1_SM_PE_E_LO;       /* coarse index = E - E_LO      */
        c.cfg_poly_deg     = FX1_VLU_DEG2;         /* unused                       */
        c.cfg_num_segments = FX1_SM_PE_FINE_BITS;  /* fine bits: top mantissa bits */
        c.cfg_seg_shift    = 0u;                   /* F=0: vlu_split's delta unused*/
    } else if (mode == FX1_SM_VLU_DIRECT) {
        c.cfg_eval_mode    = FX1_VLU_DIRECT;
        c.cfg_idx_mode     = FX1_VLU_IDX_NORM;
        c.cfg_poly_deg     = FX1_VLU_DEG2;         /* unused in DIRECT          */
        c.cfg_num_segments = 8u;                   /* k = 8: full 256-entry idx */
        c.cfg_seg_shift    = 8u;                   /* F = 8: 256-step lerp      */
    } else {
        c.cfg_eval_mode    = FX1_VLU_POLY;
        c.cfg_idx_mode     = FX1_VLU_IDX_NORM;
        if (mode == FX1_SM_VLU_POLY1)      c.cfg_poly_deg = FX1_VLU_DEG1;
        else if (mode == FX1_SM_VLU_POLY3) c.cfg_poly_deg = FX1_VLU_DEG3;
        else                               c.cfg_poly_deg = FX1_VLU_DEG2;
        c.cfg_num_segments = 4u;                   /* k = 4                     */
        c.cfg_seg_shift    = FX1_SM_REC_F;         /* F = 12; W = k + F = 16    */
    }
    fx1_vlu_configure(vlu, &c);
}

static void cfg_p4a(fx1_vpu_t *vpu, fx1_softmax_vlu_mode_t mode)
{
    fx1_vpu_cfg_t c;
    c.cfg_za = 0; c.cfg_zb = 0; c.cfg_zo = 0;
    c.cfg_m1_sel          = 1u;                    /* M1 = e x r                */
    c.cfg_ma              = 1;
    c.cfg_sb              = 0;
    c.cfg_comb            = FX1_VPU_PASS_P;
    c.cfg_general_rescale = 0u;
    c.cfg_act             = FX1_VPU_ACT_BYPASS;
    c.cfg_lo = 0; c.cfg_hi = 0;
    c.cfg_out_bytes       = 4u;                    /* p[a] stays INT32, Q15     */
    c.cfg_param_idx_level = 0u;
    if (mode == FX1_SM_VLU_PE_FLAT || mode == FX1_SM_VLU_PE_LOG) {
        /* PE's r already encodes 1/Sigma at a compile-time-known fixed
         * scale (see tools/fit_softmax_poly.py's build_recip_pe_table());
         * there is no per-row mantissa normalization to undo, so the
         * shift must be FIXED, not dynamic-by-E -- using E here would
         * double-apply a scaling PE's table does not use. FX1_SM_PE_SHIFT
         * is generated alongside the table so the two can never drift
         * apart. */
        c.cfg_shift_src   = FX1_VPU_SHIFT_PB;
        c.cfg_shift_bias  = 0u;
        c.cfg_shift_halve = 0u;
        fx1_vpu_configure(vpu, &c);
        fx1_vpu_write_pb(vpu, 0u, /*m_o=*/1, /*n_o=*/FX1_SM_PE_SHIFT, /*b_o=*/0);
    } else {
        c.cfg_shift_src       = FX1_VPU_SHIFT_DYNAMIC; /* n = E = 31 - clz(Sigma)   */
        c.cfg_shift_bias      = 31u;
        c.cfg_shift_halve     = 0u;                    /* halve is rsqrt's, not ours */
        fx1_vpu_configure(vpu, &c);
        fx1_vpu_write_pb(vpu, 0u, /*m_o=*/1, /*n_o=*/0, /*b_o=*/0);
    }
}

static void cfg_p4b(fx1_vpu_t *vpu, const fx1_softmax_desc_t *d)
{
    fx1_vpu_cfg_t c;
    c.cfg_za = 0; c.cfg_zb = 0;
    c.cfg_zo              = d->output_zero_point;
    c.cfg_m1_sel          = 0u;
    c.cfg_ma              = 1;                     /* M1 pass                   */
    c.cfg_sb              = 0;
    c.cfg_comb            = FX1_VPU_PASS_P;
    c.cfg_general_rescale = 0u;
    c.cfg_act             = FX1_VPU_ACT_BYPASS;
    c.cfg_lo = -128; c.cfg_hi = 127;
    c.cfg_out_bytes       = 1u;
    c.cfg_param_idx_level = 0u;
    c.cfg_shift_src       = FX1_VPU_SHIFT_PB;      /* ordinary compile-time rescale */
    c.cfg_shift_bias      = 0u;
    c.cfg_shift_halve     = 0u;
    fx1_vpu_configure(vpu, &c);
    fx1_vpu_write_pb(vpu, 0u, d->m0_out, (int8_t)d->n_out, 0);
}

int fx1_softmax_run(const fx1_softmax_desc_t *d,
                    const int8_t *src, int8_t *dst,
                    fx1_rdu_t *rdu, fx1_vlu_t *vlu, fx1_vpu_t *vpu,
                    fx1_softmax_stats_t *st)
{
    static int32_t e_scratch[FX1_SM_MAX_AXIS];  /* MODELLED BY DRIVER: BUF     */
    int32_t xb[FX1_V], yb[FX1_V], rb[FX1_V];
    fx1_dynnorm_bus_t clz_bus;
    uint32_t outer, inner, beat, nbeats, l;
    int32_t row_max, sum, recip;

    if (d->axis_size == 0u || d->axis_size > FX1_SM_MAX_AXIS) return -1;
    if (d->inner_size == 0u) return -1;
    if (src == 0 || dst == 0) return -2;

    clz_bus.clz = 0u; clz_bus.valid = 0u;
    nbeats = (d->axis_size + FX1_V - 1u) / FX1_V;

    if (st) {
        st->rows = 0u; st->sat_count = 0u; st->err_ovf = 0u;
        st->last_clz = 0u; st->last_sum = 0; st->last_recip = 0;
    }

    for (outer = 0u; outer < d->outer_size; ++outer) {
    for (inner = 0u; inner < d->inner_size; ++inner) {

        /* MODELLED BY DRIVER: AGU. offset = o*axis*inner + a*inner + n */
        const int8_t *row_in  = src + (uint64_t)outer * d->axis_size * d->inner_size + inner;
        int8_t       *row_out = dst + (uint64_t)outer * d->axis_size * d->inner_size + inner;

        /* ---- P1  m = max_a q[a]        RDU tree, init -128 --------------- */
        cfg_p1_max(rdu, FX1_V);
        row_max = -128;
        for (beat = 0u; beat < nbeats; ++beat) {
            const uint32_t base = beat * FX1_V;
            const uint32_t n    = (d->axis_size - base < FX1_V)
                                ? (d->axis_size - base) : FX1_V;
            for (l = 0u; l < FX1_V; ++l) {      /* MODELLED BY DRIVER: BUF gather */
                xb[l] = (l < n)
                      ? (int32_t)row_in[(uint64_t)(base + l) * d->inner_size]
                      : -128;
            }
            fx1_rdu_set_active_lanes(rdu, (uint8_t)n);
            if (fx1_rdu_beat(rdu, xb, (uint8_t)(beat == 0u),
                             (uint8_t)(beat + 1u == nbeats), yb, 0, &clz_bus)) {
                row_max = yb[0];
            }
        }
        /* clz_bus now holds clz(max) -- meaningless, and deliberately not
         * filtered. P2's SUM pass overwrites it before any consumer reads it.
         * See plan section 2.3. */
        fx1_vlu_latch_dynnorm(vlu, &clz_bus);
        fx1_vpu_latch_dynnorm(vpu, &clz_bus);
        clz_bus.valid = 0u;

        /* ---- P2  e[a] = Horner(c_exp[...]),  Sigma = sum_a e[a] ---------- */
        cfg_p2_exp(vlu, row_max, d->vlu_mode);
        cfg_p2_sum(rdu, FX1_V);
        sum = 0;
        for (beat = 0u; beat < nbeats; ++beat) {
            const uint32_t base = beat * FX1_V;
            const uint32_t n    = (d->axis_size - base < FX1_V)
                                ? (d->axis_size - base) : FX1_V;
            for (l = 0u; l < FX1_V; ++l) {
                xb[l] = (l < n)
                      ? (int32_t)row_in[(uint64_t)(base + l) * d->inner_size]
                      : (int32_t)row_max;   /* inactive lanes: excluded anyway */
            }
            fx1_vlu_beat(vlu, xb, yb);
            for (l = 0u; l < n; ++l) e_scratch[base + l] = yb[l];

            fx1_rdu_set_active_lanes(rdu, (uint8_t)n);
            if (fx1_rdu_beat(rdu, yb, (uint8_t)(beat == 0u),
                             (uint8_t)(beat + 1u == nbeats), xb, 0, &clz_bus)) {
                sum = xb[0];
            }
        }
        /* dynnorm: RDU -> VLU and RDU -> VPU, same cycle, no switch hop. */
        fx1_vlu_latch_dynnorm(vlu, &clz_bus);
        fx1_vpu_latch_dynnorm(vpu, &clz_bus);
        clz_bus.valid = 0u;

        /* ---- P3  r = Horner(c_recip[i], Delta),  {i,Delta} = split(Sigma) - */
        cfg_p3_recip(vlu, d->vlu_mode);
        for (l = 0u; l < FX1_V; ++l) xb[l] = sum;   /* scalar: lane 0 is the result */
        fx1_vlu_beat(vlu, xb, yb);
        recip = yb[0];
        for (l = 0u; l < FX1_V; ++l) rb[l] = recip; /* MODELLED BY DRIVER: broadcast */

        /* ---- P4a p[a] = roundShift(e[a] * r, E or FX1_SM_PE_SHIFT) -------- */
        cfg_p4a(vpu, d->vlu_mode);
        for (beat = 0u; beat < nbeats; ++beat) {
            const uint32_t base = beat * FX1_V;
            const uint32_t n    = (d->axis_size - base < FX1_V)
                                ? (d->axis_size - base) : FX1_V;
            for (l = 0u; l < FX1_V; ++l) xb[l] = (l < n) ? e_scratch[base + l] : 0;
            fx1_vpu_beat(vpu, xb, rb, 0u, yb);
            for (l = 0u; l < n; ++l) e_scratch[base + l] = yb[l];
        }

        /* ---- P4b q_y[a] = clamp(roundShift(p * m0_out, n_out) + Z_y) ------ */
        cfg_p4b(vpu, d);
        for (beat = 0u; beat < nbeats; ++beat) {
            const uint32_t base = beat * FX1_V;
            const uint32_t n    = (d->axis_size - base < FX1_V)
                                ? (d->axis_size - base) : FX1_V;
            for (l = 0u; l < FX1_V; ++l) xb[l] = (l < n) ? e_scratch[base + l] : 0;
            fx1_vpu_beat(vpu, xb, 0, 0u, yb);
            for (l = 0u; l < n; ++l) {
                row_out[(uint64_t)(base + l) * d->inner_size] = (int8_t)yb[l];
            }
        }

        if (st) {
            st->rows++;
            st->last_clz   = vlu->clz_latched;
            st->last_sum   = sum;
            st->last_recip = recip;
        }
    }
    }

    if (st) {
        st->sat_count = vpu->status.perf_sat_cnt;
        st->err_ovf   = vpu->status.err_ovf;
    }
    return 0;
}
