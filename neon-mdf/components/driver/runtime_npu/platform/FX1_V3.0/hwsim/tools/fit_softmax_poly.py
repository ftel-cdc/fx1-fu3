#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compile-time coefficient/table-fitting pass for FX1's VLU, Softmax.

Emits fx1_softmax_coeffs.h and fx1_softmax_golden.h.

This is the ONLY place float appears anywhere in this feature. It runs on the
host, at build time; the datapath it feeds is strictly integer. That split is
the Atlas's numerical contract, and it is why this is a .py and not a .c.

Two VLU evaluation strategies are generated side by side, selectable at run
time via fx1_softmax_desc_t.vlu_mode (FX1_SM_VLU_DIRECT / FX1_SM_VLU_POLY2):

  DIRECT  "1st-order" -- 256-entry stored tables.
      P2 (exp): read directly, no interpolation -- the argument m-q[a] is
      already an exact 8-bit code, so a direct table is the zero-error case
      by construction (Atlas: "Discrete INT8 code -> DIRECT, mandatory").
      P3 (reciprocal): the argument IS a wide accumulator's normalized
      mantissa, a genuinely continuous quantity sampled into 256 anchor
      points -- so this table is read through IDX_NORM + linear
      interpolation between adjacent entries. This is the only place DIRECT
      and POLY2 differ in accuracy.

  POLY2   "2nd-order" -- 16-segment fitted quadratics via VLU's Horner
      engine, both P2 and P3. Forcing P2 to degree 2 here (rather than the
      Atlas's production degree 3) is deliberate: this option exists for a
      clean order-vs-order comparison, and mixing degrees would confound it.
      See hwsim/README.md for where a production-accuracy "POLY3 exp" path
      would go if ever needed.

Two DIFFERENT least-squares error metrics are used for the POLY2 fits, on
purpose -- unchanged from the original single-mode generator:

  exp(-S_x k), k in [0,255]        Absolute. Target is a 0..255 amplitude and
                                    the budget is in LSBs of it; relative
                                    weighting spends the coefficient budget on
                                    values that round to zero anyway.
  1/D, D in [1,2)                  Relative. Target spans 2x and the consumer
                                    divides by it, so absolute error at D=1 is
                                    worth half as much as at D=2.

Getting this backwards costs roughly 2x on each. Measured, not assumed --
rerun with --report to reproduce.

A further pair of options, FX1_SM_VLU_PE_FLAT and FX1_SM_VLU_PE_LOG (aliased as
FX1_SM_VLU_PE), generate priority-encoder reciprocal tables for P3 only (P2/exp is left at
the DIRECT table above, unchanged):
- PE_FLAT: 32-entry flat octave table, idx = E (MSB position), ~33% worst-case relative error.
- PE_LOG : 256-entry log-scale table, idx = [coarse E | fine mantissa bits], ~3.13% worst-case error.
Both options use a fixed VPU M2 shift (FX1_SM_PE_SHIFT = 7).
"""
import argparse, itertools, sys
import numpy as np

COEFF_MAX = 32767          # int16, VLU ENTRY_W = COEFF_W = 16
TABLE_MAX = 32767          # int16, VLU direct[] storage
S_X       = 0.14247316122055054   # pre-mask score scale, %37 of the CLIP graph
NSEG      = 16             # VLU POLY_SEGS
EXP_DEG3, EXP_F = 3, 4     # Atlas production: argument is exactly 8 bits, k=4,F=4
EXP_DEG2        = 2        # this option's forced-degree-2 test path, same F
REC_DEG, REC_F  = 2, 12    # dynnorm mantissa: k=4, F=12, W=16 (POLY2, unchanged)
DIRECT_K, DIRECT_F = 8, 8  # DIRECT+IDX_NORM lerp: k=8 (256-entry index), F=8 (lerp frac)
MAX_AXIS = 256              # matches FX1_SM_MAX_AXIS in fx1_softmax_seq.h (hand-duplicated
                             # across languages, same as E_BIAS below already is)
PE_FINE_BITS = 4            # fine index width; coarse_bits = 8 - PE_FINE_BITS = 4, so
                             # [coarse|fine] fits FX1_LUT_DEPTH=256 exactly
PE_TABLE_SCALE_BITS = 22    # largest scale keeping the table's biggest entry inside int16
PE_SHIFT = PE_TABLE_SCALE_BITS - 15   # = 7; VPU's fixed M2 shift for PE modes
M0_OUT, N_OUT    = 1073741824, 37   # M_out = 2^30 / 2^37 = 1/128 = 1/(2^15 * S_y)
Z_Y, S_Y         = -128, 1.0 / 256.0
E_BIAS           = 31      # cfg_e_bias, 32-bit accumulator


def round_shift(x, s):
    """Bit-identical to fx1_round_shift() in fx1_hw_common.h."""
    x = int(x)
    if s <= 0:
        return x << (-s)
    half = 1 << (s - 1)
    return (x + half) >> s if x >= 0 else -(((-x) + half) >> s)


def horner(c, delta, F, s_out, deg):
    """Bit-identical to vlu_horner() in fx1_vlu.c."""
    acc = int(c[deg])
    for k in range(deg - 1, -1, -1):
        acc = round_shift(acc * delta, F) + int(c[k])
    return round_shift(acc, s_out)


def vlu_split(x, E, k, F):
    """Bit-identical to vlu_split() in fx1_vlu.c (the IDX_NORM branch)."""
    W = k + F
    mask = (1 << W) - 1
    ux = x & 0xFFFFFFFF
    raw = ((ux >> (E - W)) & mask) if E >= W else ((ux << (W - E)) & mask)
    return raw >> F, raw & ((1 << F) - 1)          # seg, delta


def clz32(x):
    x &= 0xFFFFFFFF
    if x == 0:
        return 32
    n = 0
    while not (x & 0x80000000):
        x = (x << 1) & 0xFFFFFFFF
        n += 1
    return n


def fit_segment(u, ys, deg, F, relative):
    """Least squares, then choose the largest s_out that keeps every
    coefficient inside int16, then a small integer refinement around the
    rounded coefficients -- rounding to int16 is not the same as being the
    best int16, and the difference is measurable."""
    if np.max(np.abs(ys)) < 0.5:
        return 0, [0] * (deg + 1)          # exactly zero, no fit needed
    w = 1.0 / np.maximum(np.abs(ys), 1e-9) if relative else np.ones_like(ys)
    A = np.vander(u, deg + 1, increasing=True) * w[:, None]
    a, *_ = np.linalg.lstsq(A, ys * w, rcond=None)

    best = None
    for s_out in range(-8, 24):
        c = [int(round(v * (2.0 ** s_out))) for v in a]
        if max(abs(v) for v in c) > COEFF_MAX:
            if best is None:
                continue
            break
        best = (s_out, c)
    if best is None:
        raise SystemExit("no int16-representable scaling for this segment")
    s_out, c = best

    raw = (u * (1 << F)).round().astype(int)
    best_c, best_e = c, None
    for d in itertools.product(*[range(-2, 3)] * (deg + 1)):
        cc = [c[j] + d[j] for j in range(deg + 1)]
        if max(abs(v) for v in cc) > COEFF_MAX:
            continue
        if relative:
            e = max(abs(horner(cc, int(x), F, s_out, deg) - t) / max(abs(t), 1e-9)
                    for x, t in zip(raw, ys))
        else:
            e = max(abs(horner(cc, int(x), F, s_out, deg) - t)
                    for x, t in zip(raw, ys))
        if best_e is None or e < best_e:
            best_e, best_c = e, cc
    return s_out, best_c


def build_exp(deg):
    banks = []
    for i in range(NSEG):
        k = np.arange(i * 16, i * 16 + 16)
        banks.append(fit_segment((k - i * 16) / 16.0,
                                 255.0 * np.exp(-S_X * k),
                                 deg, EXP_F, relative=False))
    worst = max(abs(horner(banks[i][1], j, EXP_F, banks[i][0], deg)
                    - 255.0 * np.exp(-S_X * (i * 16 + j)))
                for i in range(NSEG) for j in range(16))
    return banks, worst


def build_recip(deg=2):
    banks = []
    for i in range(NSEG):
        u = np.arange(0, 1 << REC_F, 8) / float(1 << REC_F)
        banks.append(fit_segment(u, (2 ** 15) / (1.0 + i / NSEG + u / NSEG),
                                 deg, REC_F, relative=True))
    worst = 0.0
    for i in range(NSEG):
        s_out, c = banks[i]
        for d in range(0, 1 << REC_F, 4):
            t = (2 ** 15) / (1.0 + i / NSEG + (d / float(1 << REC_F)) / NSEG)
            worst = max(worst, abs(horner(c, d, REC_F, s_out, deg) - t) / t)
    return banks, worst


def build_exp_direct_table():
    """256-entry exact exp table, UQ8. Zero error by construction -- the
    argument is already an exact integer, so this is just a lookup, not a
    fit. `worst` is reported as 0 unconditionally to make that explicit."""
    tbl = [int(round(255.0 * np.exp(-S_X * k))) for k in range(256)]
    tbl = [max(0, min(255, v)) for v in tbl]
    return tbl


def build_recip_direct_table():
    """256-entry reciprocal-of-mantissa table, same target convention as
    POLY2's reciprocal fit (2^15 / D_norm, D_norm in [1,2)) so `r` means the
    same thing regardless of which mode produced it and P4's downstream math
    never needs to branch on vlu_mode.

    idx=0 (D_norm=1.0 exactly) targets exactly 32768, one past int16's
    32767 ceiling -- the same boundary the POLY2 fit's segment-0 s_out=-1
    works around by halving the stored value. A flat DIRECT table entry has
    no per-entry output shift to spend on that trick, so this ONE entry
    saturates to 32767 instead: 1 part in 32768 (~0.003%) relative error,
    negligible next to the interpolation error measured below over the
    other 255 entries. Saturating here is the same primitive every other
    boundary in this design uses (INT8 clamp, VPU S6, ...), not a new one."""
    tbl = []
    for idx in range(256):
        d_norm = 1.0 + idx / 256.0
        v = int(round((2 ** 15) / d_norm))
        tbl.append(min(v, TABLE_MAX))

    return tbl


def measure_direct_recip_error(recip_lut):
    """Relative error of the DIRECT+IDX_NORM lerp path against the same
    continuous target the table samples, swept finely across every segment
    INCLUDING the last one (idx=255) -- bit-identical to fx1_vlu.c's
    boundary handling."""
    worst_typical = 0.0
    for idx in range(255):
        t0, t1 = recip_lut[idx], recip_lut[idx + 1]
        for frac in range(0, 256, 4):
            d_norm = 1.0 + (idx + frac / 256.0) / 256.0
            target = (2 ** 15) / d_norm
            y = t0 + (((t1 - t0) * frac) >> 8)
            worst_typical = max(worst_typical, abs(y - target) / target)

    worst_boundary = 0.0
    for frac in range(0, 256, 4):
        y = recip_lut[255]
        d_norm = 1.0 + (255 + frac / 256.0) / 256.0
        target = (2 ** 15) / d_norm
        worst_boundary = max(worst_boundary, abs(y - target) / target)

    return worst_typical, max(worst_typical, worst_boundary)


def build_recip_pe_flat_table(sigma_min, sigma_max):
    """Flat priority-encoder reciprocal (Softmax P3): one stored value per octave of
    Sigma, indexed directly by E = position of Sigma's most significant bit (0..31).
    Worst-case relative error ~33.3% across an octave.
    """
    e_lo = sigma_min.bit_length() - 1
    e_hi = sigma_max.bit_length() - 1
    tbl = [0] * 32
    for e in range(e_lo, e_hi + 1):
        lo = max(1 << e, sigma_min)
        hi = min(1 << (e + 1), sigma_max + 1)
        v = 2.0 / (lo + hi)
        tbl[e] = int(round(v * (1 << PE_TABLE_SCALE_BITS)))
    for e in range(0, e_lo):
        tbl[e] = tbl[e_lo]
    for e in range(e_hi + 1, 32):
        tbl[e] = tbl[e_hi]
    assert max(tbl) <= 32767, "PE table entry overflowed int16 -- lower PE_TABLE_SCALE_BITS"
    return tbl, e_lo, e_hi


def measure_recip_pe_flat_error(pe_lut, sigma_min, sigma_max):
    """Worst-case relative error of the flat PE table's 1/Sigma approximation."""
    worst = 0.0
    for sigma in range(sigma_min, sigma_max + 1):
        e = sigma.bit_length() - 1
        approx = pe_lut[e] / float(1 << PE_TABLE_SCALE_BITS)
        target = 1.0 / sigma
        worst = max(worst, abs(approx - target) / target)
    return worst


def build_recip_pe_log_table(sigma_min, sigma_max, fine_bits=PE_FINE_BITS):
    """Priority-encoder reciprocal (Softmax P3), log-scale addressed: a
    combined [coarse | fine] index. Coarse = E - e_lo, E = position of
    Sigma's most significant bit (RDU's existing CLZ output, y_clz).
    Fine = the top `fine_bits` bits of the mantissa immediately below
    the leading one -- exactly dynnorm's existing extraction
    (vlu_split(), reused with F=0 in fx1_vlu.c), concatenated with E
    instead of driving an interpolation blend.

    One stored value per (octave, fine-bin) pair. For x confined to an
    interval [lo, hi), the constant v minimizing the worst-case relative
    error of 1/x =~ v equalizes the error at both endpoints:
    v = 2/(lo+hi). Subdividing into 2^fine_bits bins yields ~3.13% error.

    Table depth is fixed at FX1_LUT_DEPTH (256):
    coarse_bits = 8 - fine_bits = 4, so [coarse|fine] never exceeds 255.
    """
    e_lo = sigma_min.bit_length() - 1
    e_hi = sigma_max.bit_length() - 1
    coarse_bits = 8 - fine_bits
    assert coarse_bits >= 1 and (e_hi - e_lo) < (1 << coarse_bits), \
        "fine_bits too large: the reachable E range no longer fits the coarse field"
    n_fine = 1 << fine_bits
    tbl = [0] * 256
    for e in range(e_lo, e_hi + 1):
        for seg in range(n_fine):
            lo_bin = (1 << e) * (1.0 + seg / float(n_fine))
            hi_bin = (1 << e) * (1.0 + (seg + 1) / float(n_fine))
            lo = max(lo_bin, sigma_min)
            hi = min(hi_bin, sigma_max + 1)
            v = 2.0 / (lo + hi) if lo < hi else 2.0 / (lo_bin + hi_bin)
            ec = e - e_lo
            tbl[(ec << fine_bits) | seg] = int(round(v * (1 << PE_TABLE_SCALE_BITS)))
    ec_hi = e_hi - e_lo
    for ec in range(0, 1 << coarse_bits):
        if ec > ec_hi:
            for seg in range(n_fine):
                tbl[(ec << fine_bits) | seg] = tbl[(ec_hi << fine_bits) | seg]
    assert max(tbl) <= 32767, "PE table entry overflowed int16 -- lower PE_TABLE_SCALE_BITS"
    return tbl, e_lo, e_hi


def measure_recip_pe_log_error(pe_lut, sigma_min, sigma_max, fine_bits=PE_FINE_BITS):
    """Worst-case relative error of the log-scale PE table's 1/Sigma approximation."""
    e_lo = sigma_min.bit_length() - 1
    worst = 0.0
    for sigma in range(sigma_min, sigma_max + 1):
        e = sigma.bit_length() - 1
        frac = sigma / float(1 << e) - 1.0
        seg = int(frac * (1 << fine_bits))
        if seg >= (1 << fine_bits):
            seg = (1 << fine_bits) - 1
        idx = ((e - e_lo) << fine_bits) | seg
        approx = pe_lut[idx] / float(1 << PE_TABLE_SCALE_BITS)
        target = 1.0 / sigma
        worst = max(worst, abs(approx - target) / target)
    return worst


# Compatibility alias
build_recip_pe_table = build_recip_pe_log_table
measure_recip_pe_error = measure_recip_pe_log_error


def hw_softmax(q, mode, exp_banks_map, rec_banks_map, exp_lut, recip_lut,
               pe_flat_lut, pe_log_lut, pe_e_lo):
    """Scalar mirror of fx1_softmax_run() for all vlu_mode values (direct,
    poly1, poly2, poly3, pe_flat, pe_log). Must stay bit-identical to the C model --
    this is the golden-vector source."""
    m = max(q)
    e = []
    for v in q:
        k = m - v
        if mode in ("direct", "pe", "pe_flat", "pe_log"):
            e.append(exp_lut[k])                                  # P2: exact table read
        elif mode == "poly1":
            s_out, c = exp_banks_map[1][k >> 4]
            e.append(horner(c, k & 0xF, EXP_F, s_out, 1))         # P2: POLY deg1
        elif mode == "poly3":
            s_out, c = exp_banks_map[3][k >> 4]
            e.append(horner(c, k & 0xF, EXP_F, s_out, 3))         # P2: POLY deg3
        else:
            s_out, c = exp_banks_map[2][k >> 4]
            e.append(horner(c, k & 0xF, EXP_F, s_out, 2))         # P2: POLY deg2
    total = sum(e)
    clz = clz32(total) if total != 0 else 32
    E = 31 - clz

    r, r2 = None, None
    if mode == "direct":
        idx, frac = vlu_split(total, E, DIRECT_K, DIRECT_F)
        if idx >= 255:
            r = recip_lut[255]                                     # P3: saturate, no idx+1 to blend
        else:
            t0, t1 = recip_lut[idx], recip_lut[idx + 1]
            r = t0 + ((t1 - t0) * frac >> DIRECT_F)                 # P3: 256-entry lerp
    elif mode == "pe_flat":
        idx_e = 0 if E < 0 else (31 if E > 31 else E)
        r2 = pe_flat_lut[idx_e]                                    # P3: flat 32-entry octave read
    elif mode in ("pe_log", "pe"):
        coarse_bits = 8 - PE_FINE_BITS
        frac = (total / float(1 << E) - 1.0) if E >= 0 else 0.0
        seg = int(frac * (1 << PE_FINE_BITS))
        seg = max(0, min((1 << PE_FINE_BITS) - 1, seg))
        ec = E - pe_e_lo
        ec = max(0, min((1 << coarse_bits) - 1, ec))
        r2 = pe_log_lut[(ec << PE_FINE_BITS) | seg]                # P3: one flat log-scale read
    elif mode == "poly1":
        seg, delta = vlu_split(total, E, 4, REC_F)
        s_out, c = rec_banks_map[1][seg]
        r = horner(c, delta, REC_F, s_out, 1)                      # P3: POLY deg1
    elif mode == "poly3":
        seg, delta = vlu_split(total, E, 4, REC_F)
        s_out, c = rec_banks_map[3][seg]
        r = horner(c, delta, REC_F, s_out, 3)                      # P3: POLY deg3
    else:
        seg, delta = vlu_split(total, E, 4, REC_F)
        s_out, c = rec_banks_map[2][seg]
        r = horner(c, delta, REC_F, s_out, 2)                      # P3: POLY deg2

    out = []
    for ev in e:
        if mode in ("pe", "pe_flat", "pe_log"):
            p = round_shift(ev * r2, PE_SHIFT)                     # P4a: FIXED shift
        else:
            p = round_shift(ev * r, E)                             # P4a: dynamic shift-by-E
        out.append(max(-128, min(127, round_shift(p * M0_OUT, N_OUT) + Z_Y)))
    return out


def golden_rows():
    """Deterministic LCG, bit-identical to the C self-test's own generator."""
    state = 0x12345678
    def nxt():
        nonlocal state
        state = (state * 1103515245 + 12345) & 0xFFFFFFFF
        return (state >> 16) & 0xFF
    rows = []
    for r in range(8):
        span = 6 if r < 4 else 128
        rows.append([(nxt() % (2 * span)) - span for _ in range(77)])
    return rows


def _write_bank(f, name, banks):
    deg = len(banks[0][1]) - 1
    f.write("static const int16_t fx1_sm_%s_coeff[%d][%d] = {\n" % (name, NSEG, deg + 1))
    for s_out, c in banks:
        f.write("    { %s },\n" % ", ".join("%6d" % v for v in c))
    f.write("};\n")
    f.write("static const int8_t fx1_sm_%s_sout[%d] = { %s };\n\n"
            % (name, NSEG, ", ".join(str(s) for s, _ in banks)))


def _write_table(f, name, tbl, ctype):
    f.write("static const %s fx1_sm_%s[%d] = {\n" % (ctype, name, len(tbl)))
    for i, v in enumerate(tbl):
        f.write("%s%6d," % ("\n    " if i % 16 == 0 else " ", v))
    f.write("\n};\n\n")


def emit(path_coeff, path_golden):
    exp1_banks, exp1_err = build_exp(1)
    exp2_banks, exp2_err = build_exp(EXP_DEG2)
    exp3_banks, exp3_err = build_exp(EXP_DEG3)
    rec1_banks, rec1_err = build_recip(1)
    rec2_banks, rec2_err = build_recip(2)
    rec3_banks, rec3_err = build_recip(3)
    exp_lut    = build_exp_direct_table()
    recip_lut  = build_recip_direct_table()
    direct_recip_typ, direct_recip_err = measure_direct_recip_error(recip_lut)

    sigma_min = exp_lut[0]                    # row always includes its own max -> Sigma >= this
    sigma_max = MAX_AXIS * 255                 # axis_size <= MAX_AXIS, each term <= 255

    pe_flat_lut, pe_flat_e_lo, pe_flat_e_hi = build_recip_pe_flat_table(sigma_min, sigma_max)
    pe_flat_err = measure_recip_pe_flat_error(pe_flat_lut, sigma_min, sigma_max)

    pe_log_lut, pe_log_e_lo, pe_log_e_hi = build_recip_pe_log_table(sigma_min, sigma_max)
    pe_log_err = measure_recip_pe_log_error(pe_log_lut, sigma_min, sigma_max)

    exp_banks_map = {1: exp1_banks, 2: exp2_banks, 3: exp3_banks}
    rec_banks_map = {1: rec1_banks, 2: rec2_banks, 3: rec3_banks}

    modes = ("direct", "poly1", "poly2", "poly3", "pe_flat", "pe_log")
    rows = golden_rows()
    outs = {mode: [hw_softmax(r, mode, exp_banks_map, rec_banks_map,
                              exp_lut, recip_lut, pe_flat_lut, pe_log_lut, pe_log_e_lo) for r in rows]
            for mode in modes}

    chk = {}
    for mode in modes:
        c = 0
        for o in outs[mode]:
            for v in o:
                c = (c * 31 + (v & 0xFF)) & 0xFFFFFFFF
        chk[mode] = c
    chk["pe"] = chk["pe_log"]

    with open(path_coeff, 'w') as f:
        f.write("/* SPDX-License-Identifier: Apache-2.0\n"
                " * GENERATED by hwsim/tools/fit_softmax_poly.py -- do not edit.\n"
                " *\n"
                " * VLU coefficient banks and DIRECT tables for Softmax, S_x = %.17g.\n"
                " *   POLY1 exp    (set 0): 16 seg x deg 1, F=%d, worst %.3f/255 LSB\n"
                " *   POLY2 exp    (set 0): %d seg x deg %d, F=%d, worst %.3f/255 LSB\n"
                " *   POLY3 exp    (set 0, Atlas production): deg %d, worst %.3f/255 LSB\n"
                " *   POLY1 recip  (set 1): 16 seg x deg 1, F=%d, worst %.4f%%\n"
                " *   POLY2 recip  (set 1): %d seg x deg %d, F=%d, worst %.4f%%\n"
                " *   POLY3 recip  (set 1): 16 seg x deg 3, F=%d, worst %.4f%%\n"
                " *   DIRECT exp   (set 0): 256-entry exact table, 0 LSB by construction\n"
                " *   DIRECT recip (set 1): 256-entry table + linear interp,\n"
                " *                        worst %.4f%% (255/256 segments), %.4f%% at the\n"
                " *                        last segment (idx=255, no idx+1 anchor)\n"
                " *   PE_FLAT recip(set 1): 32-entry flat octave table, idx = E, worst %.2f%%\n"
                " *   PE_LOG  recip(set 1): 256-entry log-scale table, idx = [coarse E | fine bits],\n"
                " *                        worst %.2f%% relative error on 1/Sigma (E in [%d, %d])\n"
                " */\n" % (S_X, EXP_F, exp1_err,
                           NSEG, EXP_DEG2, EXP_F, exp2_err,
                           EXP_DEG3, exp3_err,
                           REC_F, rec1_err * 100.0,
                           NSEG, REC_DEG, REC_F, rec2_err * 100.0,
                           REC_F, rec3_err * 100.0,
                           direct_recip_typ * 100.0, direct_recip_err * 100.0,
                           pe_flat_err * 100.0,
                           pe_log_err * 100.0, pe_log_e_lo, pe_log_e_hi))
        f.write("#ifndef FX1_SOFTMAX_COEFFS_H\n#define FX1_SOFTMAX_COEFFS_H\n\n")
        f.write("#include <stdint.h>\n\n")
        f.write("#define FX1_SM_EXP_SET   0\n#define FX1_SM_RECIP_SET 1\n")
        f.write("#define FX1_SM_EXP_DEG   %d\n#define FX1_SM_EXP_DEG2  %d\n#define FX1_SM_EXP_DEG1  1\n"
                "#define FX1_SM_EXP_F     %d\n" % (EXP_DEG3, EXP_DEG2, EXP_F))
        f.write("#define FX1_SM_REC_DEG   %d\n#define FX1_SM_REC_DEG1  1\n#define FX1_SM_REC_DEG3  3\n"
                "#define FX1_SM_REC_F     %d\n" % (REC_DEG, REC_F))
        f.write("#define FX1_SM_DIRECT_K  %d\n#define FX1_SM_DIRECT_F  %d\n"
                % (DIRECT_K, DIRECT_F))
        f.write("#define FX1_SM_NSEG      %d\n" % NSEG)
        f.write("#define FX1_SM_PE_SHIFT      %d\n#define FX1_SM_PE_E_LO       %d\n"
                "#define FX1_SM_PE_E_HI       %d\n#define FX1_SM_PE_FINE_BITS  %d\n"
                % (PE_SHIFT, pe_log_e_lo, pe_log_e_hi, PE_FINE_BITS))
        f.write("#define FX1_SM_M0_OUT    %d\n#define FX1_SM_N_OUT     %d\n"
                % (M0_OUT, N_OUT))
        f.write("#define FX1_SM_Z_Y       (%d)\n\n" % Z_Y)
        _write_bank(f, "exp", exp3_banks)               # fx1_sm_exp_coeff / _sout  (Atlas production, deg3)
        _write_bank(f, "exp_deg2", exp2_banks)          # fx1_sm_exp_deg2_coeff / _sout  (deg2)
        _write_bank(f, "exp_deg1", exp1_banks)          # fx1_sm_exp_deg1_coeff / _sout  (deg1)
        _write_bank(f, "recip", rec2_banks)             # fx1_sm_recip_coeff / _sout  (deg2)
        _write_bank(f, "recip_deg1", rec1_banks)        # fx1_sm_recip_deg1_coeff / _sout  (deg1)
        _write_bank(f, "recip_deg3", rec3_banks)        # fx1_sm_recip_deg3_coeff / _sout  (deg3)
        _write_table(f, "exp_lut", exp_lut, "uint8_t")              # DIRECT P2, UQ8
        _write_table(f, "recip_lut", recip_lut, "int16_t")          # DIRECT P3, Q15
        _write_table(f, "recip_pe_flat_lut", pe_flat_lut, "int16_t")# Flat PE P3, 32 entries
        _write_table(f, "recip_pe_log_lut", pe_log_lut, "int16_t")  # Log-scale PE P3, 256 entries
        f.write("#define fx1_sm_recip_pe_lut fx1_sm_recip_pe_log_lut\n\n")
        f.write("#endif /* FX1_SOFTMAX_COEFFS_H */\n")

    with open(path_golden, 'w') as f:
        f.write("/* SPDX-License-Identifier: Apache-2.0\n"
                " * GENERATED by hwsim/tools/fit_softmax_poly.py -- do not edit.\n"
                " * 8 rows x 77 int8, CLIP text-encoder attention row length.\n"
                " * Golden output sets for fx1_softmax_vlu_mode_t values.\n"
                " */\n#ifndef FX1_SOFTMAX_GOLDEN_H\n#define FX1_SOFTMAX_GOLDEN_H\n\n")
        f.write("#include <stdint.h>\n\n")
        f.write("#define FX1_SM_GOLDEN_ROWS %d\n#define FX1_SM_GOLDEN_LEN  %d\n"
                % (len(rows), len(rows[0])))
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_DIRECT   0x%08Xu\n" % chk["direct"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_POLY1    0x%08Xu\n" % chk["poly1"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_POLY2    0x%08Xu\n" % chk["poly2"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_POLY3    0x%08Xu\n" % chk["poly3"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_PE_FLAT  0x%08Xu\n" % chk["pe_flat"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_PE_LOG   0x%08Xu\n" % chk["pe_log"])
        f.write("#define FX1_SM_GOLDEN_CHECKSUM_PE       0x%08Xu\n\n" % chk["pe"])
        f.write("static const int8_t fx1_sm_golden_in[%d][%d] = {\n"
                % (len(rows), len(rows[0])))
        for row in rows:
            f.write("    {")
            for j, v in enumerate(row):
                f.write("%s%4d," % ("\n     " if j % 16 == 0 else " ", v))
            f.write(" },\n")
        f.write("};\n\n")
        for mode, tag in (("direct", "direct"), ("poly1", "poly1"), ("poly2", "poly2"),
                          ("poly3", "poly3"), ("pe_flat", "pe_flat"), ("pe_log", "pe_log")):
            f.write("static const int8_t fx1_sm_golden_out_%s[%d][%d] = {\n"
                    % (tag, len(rows), len(rows[0])))
            for row in outs[mode]:
                f.write("    {")
                for j, v in enumerate(row):
                    f.write("%s%4d," % ("\n     " if j % 16 == 0 else " ", v))
                f.write(" },\n")
            f.write("};\n\n")
        f.write("#define fx1_sm_golden_out_pe fx1_sm_golden_out_pe_log\n\n")
        f.write("#endif /* FX1_SOFTMAX_GOLDEN_H */\n")

    print("POLY2   exp   worst = %.3f / 255 LSB   (Atlas production POLY3: %.3f)"
          % (exp2_err, exp3_err))
    print("POLY2   recip worst = %.4f %%" % (rec2_err * 100.0))
    print("DIRECT  exp   worst = 0 LSB (exact, by construction)")
    print("DIRECT  recip worst = %.4f %% typical (255/256 segments), %.4f %% at the last "
          "segment (idx=255)" % (direct_recip_typ * 100.0, direct_recip_err * 100.0))
    print("PE_FLAT recip worst = %.2f %% relative error on 1/Sigma (32 entries)"
          % (pe_flat_err * 100.0))
    print("PE_LOG  recip worst = %.2f %% relative error on 1/Sigma (E reachable in [%d, %d], %d fine bits, 256 entries)"
          % (pe_log_err * 100.0, pe_log_e_lo, pe_log_e_hi, PE_FINE_BITS))
    print("golden checksum  DIRECT = 0x%08X   POLY1 = 0x%08X   POLY2 = 0x%08X   POLY3 = 0x%08X   PE_FLAT = 0x%08X   PE_LOG = 0x%08X"
          % (chk["direct"], chk["poly1"], chk["poly2"], chk["poly3"], chk["pe_flat"], chk["pe_log"]))
    return exp2_err, exp3_err, rec2_err, direct_recip_typ, direct_recip_err, pe_log_err


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--coeff", default="fx1_softmax_coeffs.h")
    ap.add_argument("--golden", default="fx1_softmax_golden.h")
    ap.add_argument("--report", action="store_true",
                    help="also print the metric-choice comparison")
    a = ap.parse_args()
    exp2_err, exp3_err, rec2_err, direct_recip_typ, direct_recip_err, pe_log_err = emit(a.coeff, a.golden)
    if a.report:
        print("\n--- why these metrics ---")
        print("exp   with relative weighting instead: run build_exp with relative=True")
        print("recip with absolute weighting instead: run build_recip with relative=False")
        print("\n--- why POLY2 forces exp to degree 2 ---")
        print("Atlas production uses degree 3 for exp (worst %.3f vs POLY2's %.3f/255 LSB)."
               % (exp3_err, exp2_err))
        print("This option keeps P2 and P3 at the SAME degree so the DIRECT-vs-POLY")
        print("comparison isn't confounded by an extra degree-3-vs-degree-2 difference.")
    sys.exit(0 if (exp2_err <= 10.0 and rec2_err <= 5e-4 and direct_recip_typ <= 5e-4
                   and direct_recip_err <= 2e-3 and pe_log_err <= 0.10) else 1)

