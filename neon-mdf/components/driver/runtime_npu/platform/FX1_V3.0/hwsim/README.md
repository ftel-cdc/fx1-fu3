# FX1 hardware block models — RDU, VLU, VPU

Bit-exact C99 behavioural models of three of the seven blocks specified in
`MARKDOWN/FX1_Quantized_Operator_Atlas.md`, brought up on Softmax.

## Build and run

```sh
make -C host run          # host, seconds, includes a float reference check
./run_hwsim_vp.sh         # cross-build + run on vp_fx1_full_soc
python3 tools/fit_softmax_poly.py --coeff fx1_softmax_coeffs.h \
                                  --golden fx1_softmax_golden.h
```

## Traceability — every config register maps to an Atlas row

| Model symbol | Atlas section | Atlas row |
|---|---|---|
| `fx1_round_shift` | 01 — The numerical contract | "The one rounding rule" |
| `fx1_clz32` | Part 3 — RDU | `y_clz` |
| `fx1_dynnorm_bus_t` | Part 3 — dynamic range normalization | `rdu_clz_tdata` / `rdu_clz_tvalid` |
| `cfg_op` `cfg_axis` `cfg_init` `cfg_active_lanes` `cfg_bcast` | Part 3 — RDU | configuration registers |
| `FX1_RDU_OP_SUMSQ` | Part 3 — RDU | "Two features that remove whole passes" |
| `cfg_eval_mode` `cfg_poly_deg` `cfg_num_segments` `cfg_seg_shift` `cfg_coeff_base` | Part 3 — VLU | Interface / Configuration |
| `cfg_idx_mode` = `RAW8` `OFFSET` `INTERP` | Part 3 — VLU | "Formats and index modes", Stage 1 / Stage 2a |
| `cfg_idx_mode` = `IDX_NORM`, `cfg_e_bias`, `cfg_table_sel_dyn_en` | Part 3 — dynnorm | "VLU addition — IDX_NORM index mode" |
| `vlu_split` for `POLY` | Part 3 — dynnorm | "VLU addition — POLY segment and fraction resolution" |
| `vlu_horner` | Part 3 — VLU | "Polynomial evaluation datapath" |
| `twr_*` (`fx1_vlu_write_direct` / `_coeff` / `_sout`) | Part 3 — VLU | Table / coefficient load |
| `cfg_za` `cfg_zb` `cfg_zo` `cfg_m1_sel` `cfg_ma` `cfg_sb` `cfg_comb` `cfg_act` `cfg_lo` `cfg_hi` `cfg_out_bytes` | Part 3 — VPU | configuration registers |
| `fx1_vpu_pb_entry_t {m_o, n_o, b_o}` | Part 3 — VPU | `pb_wr_*`, 96-bit entry |
| `cfg_shift_src` `cfg_shift_bias` `cfg_shift_halve` | Part 3 — dynnorm | "VPU addition — dynamic shift on M2" |
| `b_o[c]` | Part 3 — dynnorm | "VPU addition — per-channel additive term" |
| `perf_sat_cnt` `err_ovf` | Part 3 — VPU | stream interface, status |
| Softmax P1–P4 | Part 1 — Softmax | "Four passes" |
| `fx1_softmax_vlu_mode_t`, `fx1_softmax_desc_t.vlu_mode` | *(test option, not an Atlas row)* | selects P2/P3's evaluator: `DIRECT` (256-entry table, P3 via `IDX_NORM` + linear interp) or `POLY2` (16-seg degree-2 Horner, both passes), or `PE` (32-entry table, idx = E directly, no interpolation — see "VLU testing option" below) |
| `FX1_LUT_DEPTH`-entry read at `IDX_NORM` inside `cfg_eval_mode = DIRECT` | Part 3 — VLU / dynnorm, composed | new composition of two existing mechanisms: `vlu_split()`'s segment/fraction split (dynnorm) feeding a two-entry table blend (`IDX_INTERP`'s blend, generalized) instead of a Horner chain |

## VLU testing option — DIRECT ("1st-order") vs POLY2 ("2nd-order")

`fx1_softmax_desc_t.vlu_mode` selects, for the WHOLE Softmax pass (both P2 and P3), which VLU
evaluation strategy runs:

- **`FX1_SM_VLU_DIRECT`** — 256-entry stored tables. P2 (exp) reads its exact table directly: the
  argument `m - q[a]` is already an integer 0..255, so there is no fractional part for interpolation
  to act on and `DIRECT` is the zero-error case by construction (Atlas: "Discrete INT8 code ->
  DIRECT, mandatory"). P3 (reciprocal) reads a 256-entry table over the wide accumulator's mantissa
  through `IDX_NORM` + linear interpolation between adjacent entries — the genuinely "1st-order"
  part, and the only place the two modes differ in behaviour.
- **`FX1_SM_VLU_POLY2`** — 16-segment fitted quadratics via VLU's Horner engine, both P2 and P3.
  Forcing P2 to degree 2 here (rather than the Atlas's production degree 3) is deliberate: mixing
  degrees would confound a "1st order vs 2nd order" comparison. The Atlas's own degree-3 exp bank
  (`fx1_sm_exp_coeff` / `FX1_SM_EXP_DEG`) is still generated and still the one loaded by
  `NEON_CPU_FALLBACK_SOFTMAX`-style production paths elsewhere — it just isn't one of this option's
  two selectable modes. Both DIRECT tables and both POLY2 coefficient banks (plus the untouched
  production degree-3 bank) are all loaded by one `fx1_softmax_load_banks()` call; `vlu_mode` is a
  config-register choice, not a reload.

Run `python3 tools/fit_softmax_poly.py --report` to see why P2 and P3 use *different* least-squares
error metrics, and why POLY2 deliberately does not use the Atlas's production degree-3 exp fit.

## VLU testing option — PE reciprocal (PE_FLAT vs PE_LOG)

Softmax brings two priority-encoder-based reciprocal options for P3:
- `FX1_SM_VLU_PE_FLAT`: `idx = E` (position of the accumulator's MSB, from RDU's existing CLZ output `y_clz`). Drives a flat 32-entry table read with no interpolation and no mantissa extraction. One stored value covers a full octave of `Sigma` (a 2x range), with ~33.85% worst-case relative error on `1/Sigma`. In exchange, storage is only 32 entries (512 b) with zero interpolation logic.
- `FX1_SM_VLU_PE_LOG`: Log-scale index `idx = [coarse E | fine mantissa bits]`. 4 coarse bits (`E - FX1_SM_PE_E_LO`) concatenated with 4 fine bits taken directly from below the leading bit via `vlu_split(F=0)`. One flat 256-entry table read, no interpolation, no Horner chain. Worst-case relative error on `1/Sigma` is reduced ~10x down to ~3.12%, bringing end-to-end golden accuracy to 2 LSB (comparable to POLY2's 2 LSB and DIRECT's 1 LSB).

Both PE options leave P2 (exp) at the exact `DIRECT` table so the comparison is isolated to P3's reciprocal, and both use a fixed VPU M2 shift (`FX1_SM_PE_SHIFT = 7`).

## Not implemented in this phase

`MXU`, `BUF`, `AGU`, `DMU`, `SWX`, `SEQ`. Every place where the driver stands in for one of them is
marked `/* MODELLED BY DRIVER: <block> */` in `fx1_softmax_seq.c`.

## Measured

| Check | Result | Budget |
|---|---|---|
| VLU POLY deg3 exp, full 8-bit domain (Atlas production bank) | 1.000 / 255 LSB | 2 LSB |
| VLU POLY deg2 reciprocal, mantissa [1,2) | 0.0074 % | 0.05 % |
| Softmax[DIRECT] end-to-end vs float reference, 8 x 77 rows | 1 LSB | 2 LSB |
| Softmax[POLY2] end-to-end vs float reference, 8 x 77 rows | 2 LSB | 8 LSB |
| Softmax[PE_FLAT] end-to-end vs float reference, 8 x 77 rows | 31 LSB | 40 LSB |
| Softmax[PE_LOG] end-to-end vs float reference, 8 x 77 rows | 2 LSB | 8 LSB |

### Comparison of Softmax Evaluation Modes

| Metric / Function | DIRECT (256-entry table) | POLY2 (16-seg deg 2 Horner) | PE_FLAT (32-entry octave) | PE_LOG (256-entry log-scale) |
|---|---|---|---|---|
| P2 exp | 0 LSB, exact | 7.0 / 255 LSB | 0 LSB (reuses DIRECT) | 0 LSB (reuses DIRECT) |
| P3 reciprocal, typical | 0.0084 % (lerp) | 0.0076 % | ~33.85 % | ~3.12 % |
| P3 reciprocal, worst | 0.19 % (idx=255) | 0.0076 % | ~33.85 % | ~3.12 % |
| Storage per lane (P3 table) | 256 x 16 b = 4 Kb | 16 x 3 x 16 b = 768 b | 32 x 16 b = 512 b | 256 x 16 b = 4 Kb |
| Evaluator hardware | 1 read + lerp MAC | 2-cycle Horner MAC | 1 flat read, no MAC | 1 flat read, no MAC |
| Golden 8x77 max diff | 1 LSB | 2 LSB | 31 LSB | 2 LSB |
| Golden 8x77 exact match | 98.54 % | 89.45 % | 61.36 % | 95.29 % |

The reciprocal's typical-segment numbers land close (0.0084% vs 0.0076%) because 256 linearly
interpolated anchor points and 16 quadratically fitted segments happen to sit in a similar accuracy
regime for this particular smooth function — not a foregone conclusion, and exactly the kind of
result this option exists to let a caller re-measure rather than assume. The two real, structural
differences this comparison surfaces are P2 (DIRECT is exact, POLY2 is forced off the Atlas's own
production choice for this test) and P3's boundary segment (DIRECT has one, POLY2 does not, by
construction of what each representation is).
