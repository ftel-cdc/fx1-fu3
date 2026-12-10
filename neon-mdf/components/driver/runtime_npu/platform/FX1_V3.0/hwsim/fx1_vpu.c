/* SPDX-License-Identifier: Apache-2.0 */
#include "fx1_vpu.h"

void fx1_vpu_configure(fx1_vpu_t *vpu, const fx1_vpu_cfg_t *cfg)
{
    vpu->cfg = *cfg;
    vpu->status.err_ovf      = 0u;
    vpu->status.perf_sat_cnt = 0u;
}

void fx1_vpu_write_pb(fx1_vpu_t *vpu, uint32_t ch, int32_t m_o, int8_t n_o, int32_t b_o)
{
    if (ch >= FX1_VPU_PB_DEPTH) return;
    vpu->pb[ch].m_o = m_o;
    vpu->pb[ch].n_o = n_o;
    vpu->pb[ch].b_o = b_o;
}

void fx1_vpu_latch_dynnorm(fx1_vpu_t *vpu, const fx1_dynnorm_bus_t *bus)
{
    if (bus && bus->valid) {
        vpu->clz_latched = bus->clz;
        vpu->clz_seen    = 1u;
    }
}

static int64_t vpu_combine(fx1_vpu_comb_t op, int64_t p, int64_t q)
{
    switch (op) {
    case FX1_VPU_ADD:    return p + q;
    case FX1_VPU_SUB:    return p - q;
    case FX1_VPU_MAX:    return (p > q) ? p : q;
    case FX1_VPU_MIN:    return (p < q) ? p : q;
    case FX1_VPU_PASS_Q: return q;
    case FX1_VPU_PASS_P:
    default:             return p;
    }
}

void fx1_vpu_beat(fx1_vpu_t *vpu, const int32_t a[FX1_V], const int32_t b[FX1_V],
                  uint32_t ch, int32_t y[FX1_V])
{
    const fx1_vpu_cfg_t      *c  = &vpu->cfg;
    const fx1_vpu_pb_entry_t *pb = &vpu->pb[(ch < FX1_VPU_PB_DEPTH) ? ch : 0u];
    int32_t n_eff;
    uint32_t l;

    /* S4's shift source. cfg_shift_src = 0 restores parameter-bank-only
     * behaviour exactly, which is what every operator before Softmax uses. */
    if (c->cfg_shift_src == FX1_VPU_SHIFT_DYNAMIC) {
        int32_t Ep = (int32_t)c->cfg_shift_bias - (int32_t)vpu->clz_latched;
        n_eff = c->cfg_shift_halve ? (Ep >> 1) : Ep;
    } else {
        n_eff = (int32_t)pb->n_o;
    }

    for (l = 0u; l < FX1_V; ++l) {
        /* S0 -- zero point */
        const int64_t a0 = (int64_t)a[l] - (int64_t)c->cfg_za;
        const int64_t b0 = (b != 0) ? ((int64_t)b[l] - (int64_t)c->cfg_zb) : 0;

        /* S1 -- M1: a0 * sel(cfg_ma, b0) */
        const int64_t p = a0 * (c->cfg_m1_sel ? b0 : (int64_t)c->cfg_ma);

        /* S2 -- SH: signed barrel shift on the b path, exact, no rounding */
        const int64_t q = (c->cfg_sb >= 0) ? (b0 << c->cfg_sb)
                                           : (b0 >> (-c->cfg_sb));

        /* S3 -- CMB */
        const int64_t t = vpu_combine(c->cfg_comb, p, q);

        /* S4 -- M2. The only rounding decision in the machine. */
        const int64_t r = fx1_round_shift(t * (int64_t)pb->m_o, n_eff);

        /* S5 -- OUT: + z_o + b_o[c], then activation */
        int64_t v = r + (int64_t)c->cfg_zo + (int64_t)pb->b_o;
        if (c->cfg_act == FX1_VPU_ACT_CLAMP) {
            if (v < (int64_t)c->cfg_lo) v = c->cfg_lo;
            if (v > (int64_t)c->cfg_hi) v = c->cfg_hi;
        }

        /* S6 -- SAT: clamp and pack per cfg_out_bytes */
        if (c->cfg_out_bytes == 1u) {
            if (v < -128 || v > 127) ++vpu->status.perf_sat_cnt;
            y[l] = fx1_clamp_i32(v, -128, 127);
        } else {
            if (v < (int64_t)INT32_MIN || v > (int64_t)INT32_MAX) {
                vpu->status.err_ovf = 1u;
            }
            y[l] = fx1_clamp_i32(v, INT32_MIN, INT32_MAX);
        }
    }
}
