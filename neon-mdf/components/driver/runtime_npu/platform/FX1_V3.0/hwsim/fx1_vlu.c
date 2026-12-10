/* SPDX-License-Identifier: Apache-2.0 */
#include "fx1_vlu.h"

void fx1_vlu_configure(fx1_vlu_t *vlu, const fx1_vlu_cfg_t *cfg)
{
    vlu->cfg = *cfg;
}

void fx1_vlu_write_direct(fx1_vlu_t *vlu, uint8_t set, uint16_t entry,
                          int16_t data, uint32_t lane_mask)
{
    uint32_t l;
    if (set >= FX1_LUT_SETS || entry >= FX1_LUT_DEPTH) return;
    for (l = 0u; l < FX1_V; ++l) {
        if (lane_mask & (1u << l)) vlu->direct[set][l][entry] = data;
    }
}

void fx1_vlu_write_coeff(fx1_vlu_t *vlu, uint8_t set, uint8_t seg,
                         uint8_t idx, int16_t data, uint32_t lane_mask)
{
    uint32_t l;
    if (set >= FX1_LUT_SETS || seg >= FX1_POLY_SEGS ||
        idx > FX1_POLY_DEG_MAX) return;
    for (l = 0u; l < FX1_V; ++l) {
        if (lane_mask & (1u << l)) vlu->coeff[set][l][seg][idx] = data;
    }
}

void fx1_vlu_write_sout(fx1_vlu_t *vlu, uint8_t set, uint8_t seg,
                        int8_t sout, uint32_t lane_mask)
{
    uint32_t l;
    if (set >= FX1_LUT_SETS || seg >= FX1_POLY_SEGS) return;
    for (l = 0u; l < FX1_V; ++l) {
        if (lane_mask & (1u << l)) vlu->s_out[set][l][seg] = sout;
    }
}

void fx1_vlu_latch_dynnorm(fx1_vlu_t *vlu, const fx1_dynnorm_bus_t *bus)
{
    if (bus && bus->valid) {          /* latch on the edge, unconditionally */
        vlu->clz_latched = bus->clz;
        vlu->clz_seen    = 1u;
    }
}

/* Stage 1 -- argument resolution, independent of eval_mode. */
static int32_t vlu_stage1(const fx1_vlu_cfg_t *c, int32_t x)
{
    switch (c->cfg_idx_mode) {
    case FX1_VLU_IDX_OFFSET: {
        int32_t v = c->cfg_base - x;
        if (v < 0)   v = 0;
        if (v > 255) v = 255;
        return v;
    }
    case FX1_VLU_IDX_RAW8:
    case FX1_VLU_IDX_INTERP:
    case FX1_VLU_IDX_NORM:
    case FX1_VLU_IDX_PE_FLAT:
    case FX1_VLU_IDX_PE_LOG:
    default:
        return x;
    }
}

/* Stage 2b -- POLY segment/fraction split.
 *
 * Two sources, per the Atlas:
 *   IDX_NORM : from a wide accumulator, normalized by E = cfg_e_bias - clz.
 *              W = k + F bits are pulled and then split.
 *   otherwise: the argument is already exactly k + F bits wide (Softmax's
 *              exponential, where x' = OFFSET's output is 8 bits and
 *              k = F = 4), so it is split directly with no normalization. */
static void vlu_split(const fx1_vlu_t *vlu, int32_t xp,
                      uint32_t *seg, uint32_t *delta)
{
    const fx1_vlu_cfg_t *c = &vlu->cfg;
    const uint32_t k = c->cfg_num_segments;
    const uint32_t F = c->cfg_seg_shift;
    const uint32_t W = k + F;
    uint32_t raw;

    if (c->cfg_idx_mode == FX1_VLU_IDX_NORM || c->cfg_idx_mode == FX1_VLU_IDX_PE_LOG) {
        const int32_t E = (int32_t)c->cfg_e_bias - (int32_t)vlu->clz_latched;
        const uint32_t mask = (W >= 32u) ? 0xFFFFFFFFu : ((1u << W) - 1u);
        const uint32_t ux = (uint32_t)xp;
        raw = (E >= (int32_t)W) ? ((ux >> (uint32_t)(E - (int32_t)W)) & mask)
                                : ((ux << (uint32_t)((int32_t)W - E)) & mask);
    } else {
        raw = (uint32_t)xp & ((W >= 32u) ? 0xFFFFFFFFu : ((1u << W) - 1u));
    }
    *seg   = raw >> F;
    *delta = raw & ((1u << F) - 1u);
}

/* Integer Horner, DEG stages, all-integer.
 *   acc = c[DEG]
 *   repeat DEG times: acc = roundShift(acc * Delta, F) + c[k]
 *   y = roundShift(acc, s_out[i]) */
static int32_t vlu_horner(const int16_t *c, uint32_t deg,
                          uint32_t delta, uint32_t F, int8_t sout)
{
    int64_t acc = (int64_t)c[deg];
    int32_t k;
    for (k = (int32_t)deg - 1; k >= 0; --k) {
        acc = fx1_round_shift(acc * (int64_t)delta, (int32_t)F) + (int64_t)c[k];
    }
    return (int32_t)fx1_round_shift(acc, (int32_t)sout);
}

void fx1_vlu_beat(fx1_vlu_t *vlu, const int32_t x[FX1_V], int32_t y[FX1_V])
{
    const fx1_vlu_cfg_t *c = &vlu->cfg;
    uint8_t set = c->cfg_table_sel;
    uint32_t l;

    /* cfg_table_sel_dyn_en replaces bit 0 of cfg_table_sel with E & 1, so a
     * pass can hold an even-E and an odd-E set resident at once. */
    if (c->cfg_table_sel_dyn_en) {
        const int32_t E = (int32_t)c->cfg_e_bias - (int32_t)vlu->clz_latched;
        set = (uint8_t)((set & 0x2u) | ((uint32_t)E & 1u));
    }
    if (set >= FX1_LUT_SETS) set = 0u;

    for (l = 0u; l < FX1_V; ++l) {
        const int32_t xp = vlu_stage1(c, x[l]);

        if (c->cfg_eval_mode == FX1_VLU_DIRECT) {
            if (c->cfg_idx_mode == FX1_VLU_IDX_INTERP) {
                /* IDX_INTERP: two adjacent-entry reads plus a blend. A second
                 * concurrent read over the same flops costs no bitcell area,
                 * which is why no bank splitting is needed. */
                uint32_t idx  = ((uint32_t)xp >> 8) & 0xFFu;
                uint32_t frac = (uint32_t)xp & 0xFFu;
                int32_t  t0 = vlu->direct[set][l][idx];
                int32_t  t1 = vlu->direct[set][l][(idx + 1u) & 0xFFu];
                y[l] = t0 + (int32_t)(((int64_t)(t1 - t0) * (int64_t)frac) >> 8);
            } else if (c->cfg_idx_mode == FX1_VLU_IDX_NORM) {
                /* DIRECT + IDX_NORM: the "1st-order" (piecewise-linear) LUT
                 * path for a WIDE-accumulator argument -- Softmax's
                 * reciprocal read as a 256-entry table with interpolation,
                 * instead of a POLY fit. Reuses vlu_split() completely
                 * unchanged: with cfg_num_segments = 8, cfg_seg_shift = 8,
                 * `seg` is the table index (0..255) and `delta` is an 8-bit
                 * interpolation fraction -- exactly IDX_INTERP's blend, just
                 * fed by dynnorm's normalized window instead of a raw 16-bit
                 * stream split. This is the composability the Atlas's
                 * Stage 1 / Stage 2 split already promises; no new
                 * normalization logic, only a new caller of the existing
                 * one. */
                uint32_t seg, delta;
                vlu_split(vlu, xp, &seg, &delta);
                if (seg >= FX1_LUT_DEPTH - 1u) {
                    /* At or past the last anchor point (seg=255 covers the
                     * final 1/256th of the domain, mantissa in
                     * [1+255/256, 2)) -- there is no seg+1 to blend toward,
                     * so this saturates to the flat stored value instead of
                     * clamping seg while leaving delta computed relative to
                     * a DIFFERENT segment's local origin (that mismatch was
                     * a real bug caught by hwsim/host's boundary test: it
                     * measured 0.195% worst-case error, ~25x the 0.0084%
                     * this path measures everywhere else). Same saturating
                     * primitive as every other domain edge in this design,
                     * not a new one. */
                    y[l] = vlu->direct[set][l][FX1_LUT_DEPTH - 1u];
                } else {
                    int32_t t0 = vlu->direct[set][l][seg];
                    int32_t t1 = vlu->direct[set][l][seg + 1u];
                    y[l] = t0 + (int32_t)(((int64_t)(t1 - t0) * (int64_t)delta)
                                          >> c->cfg_seg_shift);
                }
            } else if (c->cfg_idx_mode == FX1_VLU_IDX_PE_FLAT) {
                /* DIRECT + IDX_PE_FLAT: flat priority-encoder reciprocal path.
                 * idx is the position of the accumulator's most
                 * significant bit -- E, exactly as IDX_NORM derives it
                 * (E = cfg_e_bias - clz) -- used AS the table index
                 * directly instead of driving a mantissa extraction. No
                 * Stage 2 split, no interpolation, one flat read: the
                 * argument x itself is never read here, only the latched
                 * clz. Each table entry approximates 1/x for an ENTIRE
                 * octave [2^E, 2^(E+1)) by one value (32 entries). */
                int32_t E = (int32_t)c->cfg_e_bias - (int32_t)vlu->clz_latched;
                uint32_t idx = (E < 0) ? 0u
                             : ((E >= (int32_t)FX1_ACC_W) ? (uint32_t)FX1_ACC_W - 1u
                                                          : (uint32_t)E);
                y[l] = vlu->direct[set][l][idx];
            } else if (c->cfg_idx_mode == FX1_VLU_IDX_PE_LOG) {
                /* DIRECT + IDX_PE_LOG: log-scale index, no interpolation.
                 * Coarse field is E (the accumulator's leading-bit
                 * position, RDU's existing CLZ output) offset by
                 * cfg_base; fine field reuses vlu_split() (armed for
                 * IDX_PE_LOG above) with cfg_seg_shift = 0, so "delta" is
                 * always empty and "seg" is exactly the top
                 * cfg_num_segments bits of the mantissa immediately
                 * below the leading one -- dynnorm's existing
                 * extraction, concatenated with E instead of driving an
                 * interpolation blend. idx = (Ecoarse << k) | seg always
                 * fits FX1_LUT_DEPTH exactly when coarse_bits + k ==
                 * FX1_LUT_DEPTH_LOG2, which is how cfg_p3_recip() sizes
                 * cfg_num_segments (see fx1_softmax_seq.c). */
                int32_t  E  = (int32_t)c->cfg_e_bias - (int32_t)vlu->clz_latched;
                int32_t  Er = E - c->cfg_base;
                uint32_t coarse_bits = (uint32_t)FX1_LUT_DEPTH_LOG2 - c->cfg_num_segments;
                uint32_t ec_max = (1u << coarse_bits) - 1u;
                uint32_t ec = (Er < 0) ? 0u
                            : ((uint32_t)Er > ec_max ? ec_max : (uint32_t)Er);
                uint32_t seg, delta;
                vlu_split(vlu, xp, &seg, &delta);
                y[l] = vlu->direct[set][l][(ec << c->cfg_num_segments) | seg];
            } else {
                /* IDX_DIRECT8: int8 -> unsigned is a bit flip. */
                uint32_t idx = ((uint32_t)xp ^ 0x80u) & 0xFFu;
                if (c->cfg_idx_mode == FX1_VLU_IDX_OFFSET) {
                    idx = (uint32_t)xp & 0xFFu;  /* already unsigned 0..255 */
                }
                {
                    int16_t e = vlu->direct[set][l][idx];
                    switch (c->cfg_fmt) {
                    case FX1_VLU_FMT_U8:  y[l] = (int32_t)((uint16_t)e & 0xFFu); break;
                    case FX1_VLU_FMT_U16: y[l] = (int32_t)(uint16_t)e;           break;
                    case FX1_VLU_FMT_I8:
                    default:              y[l] = (int32_t)(int8_t)(e & 0xFF);    break;
                    }
                }
            }
        } else {
            uint32_t seg, delta;
            vlu_split(vlu, xp, &seg, &delta);
            if (seg >= FX1_POLY_SEGS) seg = FX1_POLY_SEGS - 1u;
            y[l] = vlu_horner(vlu->coeff[set][l][seg],
                              (uint32_t)c->cfg_poly_deg,
                              delta, c->cfg_seg_shift,
                              vlu->s_out[set][l][seg]);
        }
    }
}
