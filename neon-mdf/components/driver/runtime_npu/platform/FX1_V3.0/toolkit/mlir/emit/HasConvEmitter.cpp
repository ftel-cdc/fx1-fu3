#include "HasConvEmitter.h"
#include "SauriaWeights.h"
#include <algorithm>
#include <cstdio>

namespace npu_mlir {

bool emitHasConv(const HasConvLayer &L, const HasTilePlan &p, NSMEmitContext &ctx,
                     std::string &why) {
  const uint64_t K = uint64_t(L.in_c) * L.kh * L.kw;
  if (L.w_oihw.size() < L.out_c * K || L.bias.size() < L.out_c || L.mult.size() < L.out_c) {
    why = "missing weight / bias / multiplier data";
    return false;
  }
  // Row stacking (PLAN_has_tiling_search_v2.md §1.4): the hardware runs a 1 x kw conv over
  // C' = in_c * kh stacked channels; OIHW [O][C][kh][kw] is byte-identical to [O][C*kh][1][kw].
  // The instruction keeps the original layer; NPUV4Runtime::triggerHasConvRowStack stages X'.
  // Any stride (§16.2); rp = r output rows packed into the channels (§16.3).
  const bool rowstack = p.rowstack != 0;
  const uint32_t rp = p.rowpack > 1 ? p.rowpack : 1u;
  if (rowstack) {
    HasCostLayer o, stk;
    o.cin = L.in_c; o.ih = L.in_h; o.iw = L.in_w; o.cout = L.out_c; o.oh = L.out_h; o.ow = L.out_w;
    o.kh = L.kh; o.kw = L.kw; o.s = L.stride; o.pad_t = p.pad_t; o.pad_l = p.pad_l;
    if (L.io_layout != NEON_HAS_IO_CHW || p.flat || p.tile_h != 1 ||
        !hasRowStackLayer(o, p.pad_b, p.pad_r, stk, rp)) {
      why = "rowstack has_tiling plan on a layer that is not a KxK CHW conv with the full output";
      return false;
    }
  }
  if (rp > 1 && (!rowstack || p.dw_group || p.pack || rp > 16 || p.tile_cout % rp)) {
    why = "rowpack has_tiling plan without row stacking, with groups / packing, or TILE_COUT not a multiple of r";
    return false;
  }
  // Depthwise groups (§9.2.3): ceil(C / g) dense convs of the g x g diagonal blocks, one
  // instruction (io_layout NEON_HAS_IO_DWGROUP[_ROWSTACK]); NPUV4Runtime::triggerHasConvGroups
  // runs the groups on the [g][H][W] slices. Only the diagonal blocks are written, so every
  // weight outside them must be 0 (the dense block-diagonal form of a DWCONV).
  const uint32_t g = p.dw_group;
  if (g && (L.in_c != L.out_c || g > kHasOutLanes || g >= L.in_c || p.tile_cout != g ||
            p.pad_tail || p.pack || L.io_layout != NEON_HAS_IO_CHW)) {
    why = "dw_group has_tiling plan on a layer that is not a CHW depthwise conv with in_c > group";
    return false;
  }
  if (g)
    for (uint32_t o = 0; o < L.out_c; ++o)
      for (uint32_t c = 0; c < L.in_c; ++c)
        if (o / g != c / g)
          for (uint64_t t = 0; t < uint64_t(L.kh) * L.kw; ++t)
            if (L.w_oihw[(uint64_t(o) * L.in_c + c) * L.kh * L.kw + t] != 0) {
              why = "dw_group plan on weights that are not block-diagonal";
              return false;
            }
  // Packing (§9.2.2): r copies of the 1x1 layer side by side; the CHW tensors are reinterpreted
  // as [r*Cin][N/r] / [r*Cout][N/r] (N = H*W), the weights are W'[r*o+a][r*c+b] = W[o][c] (a == b).
  const uint32_t r = p.pack > 1 ? p.pack : 1u;
  const uint64_t nPos = uint64_t(L.out_h) * L.out_w;
  if (r > 1 && (!p.flat || nPos % r || uint64_t(r) * L.out_c > kHasOutLanes ||
                p.tile_cout != r * L.out_c || p.pad_tail)) {
    why = "pack has_tiling plan on a layer that is not a flat 1x1 layer with pack * out_c <= 32";
    return false;
  }
  const uint32_t gC = g ? g : L.in_c * r;                     // input channels of a full group
  const uint32_t J = L.kh + L.stride * (rp - 1);              // stacked rows per input channel
  const uint32_t eC = rowstack ? gC * J : gC;                 // ... as the hardware sees them
  const uint32_t eKh = rowstack ? 1u : L.kh, eKw = L.kw;

  // The plan was made by --compute-tile-sizes; re-check the invariants the weight layout and
  // the hardware rely on, so a stale or hand-edited attribute fails here, not on the VP.
  if (!p.tile_cout || p.tile_cout > kHasOutLanes || !p.tile_cin || eC % p.tile_cin != 0 ||
      !p.tile_h || !p.tile_w || p.y_used > kHasMaxYUsed ||
      uint64_t(p.tile_cout) * eKh * eKw * p.tile_cin > ctx.b_bank_size_) {
    why = "has_tiling plan violates the HasNpuTop limits";
    return false;
  }

  // TILING_GUIDE.md §6 rule 2: a flat plan is legal only on a 1x1 / stride 1 / unpadded CHW
  // layer, whose [C][H][W] bytes are those of [C][1][H*W] (NPUV4Runtime stages them unchanged).
  if (p.flat && (L.kh != 1 || L.kw != 1 || L.stride != 1 || L.in_h != L.out_h ||
                 L.in_w != L.out_w || (p.pad_t | p.pad_b | p.pad_l | p.pad_r) != 0 ||
                 L.io_layout != NEON_HAS_IO_CHW || p.tile_h != 1)) {
    why = "flat has_tiling plan on a layer that is not 1x1 / stride 1 / unpadded CHW";
    return false;
  }

  // Weights in SAURIA order. Geometry = what the hardware runs (eC / eKh / eKw); the OIHW index
  // of a row-stacked channel cs is (cs / kh, ky = cs % kh), since [O][C][kh][kw] is
  // [O][C*kh][1][kw]. Groups follow each other; a narrower last group uses hasDwGroupTileCin.
  std::vector<int8_t> w;
  if (g) {
    for (uint32_t c0 = 0; c0 < L.in_c; c0 += g) {
      const uint32_t gi = std::min(g, L.in_c - c0), eCi = rowstack ? gi * L.kh : gi;
      appendSauriaWeights(w, gi, eCi, eKh, eKw, gi, hasDwGroupTileCin(p.tile_cin, eCi), false,
                          [&](uint32_t o, uint32_t cs, uint32_t y, uint32_t x) {
                            const uint32_t c = rowstack ? cs / L.kh : cs, ky = rowstack ? cs % L.kh : y;
                            return L.w_oihw[((uint64_t(c0 + o) * L.in_c + c0 + c) * L.kh + ky) * L.kw + x];
                          });
    }
  } else if (rp > 1) {
    // Row packing (§16.3): W'[(o, d)][(c, j)][kx] = W[o][c][j - d * s][kx] for 0 <= j - d * s < kh.
    appendSauriaWeights(w, rp * L.out_c, eC, 1, L.kw, p.tile_cout, p.tile_cin, p.pad_tail != 0,
                        [&](uint32_t o, uint32_t cs, uint32_t, uint32_t x) -> int8_t {
                          const uint32_t c = cs / J, j = cs % J, d = o % rp;
                          const int ky = int(j) - int(d * L.stride);
                          return (ky >= 0 && ky < int(L.kh))
                                     ? L.w_oihw[((uint64_t(o / rp) * L.in_c + c) * L.kh + ky) * L.kw + x]
                                     : int8_t(0);
                        });
  } else if (r > 1) {
    appendSauriaWeights(w, r * L.out_c, eC, 1, 1, p.tile_cout, p.tile_cin, false,
                        [&](uint32_t o, uint32_t c, uint32_t, uint32_t) -> int8_t {
                          return (o % r == c % r) ? L.w_oihw[uint64_t(o / r) * L.in_c + c / r] : 0;
                        });
  } else {
    appendSauriaWeights(w, L.out_c, eC, eKh, eKw, p.tile_cout, p.tile_cin, p.pad_tail != 0,
                        [&](uint32_t o, uint32_t c, uint32_t y, uint32_t x) {
                          return L.w_oihw[((uint64_t(o) * eC + c) * eKh + y) * eKw + x];
                        });
  }

  // Weight section: weights, then bias / scale / shift (int32 per channel) and the LUT. A packed
  // layer repeats each channel's entries r times (channel r*o + a is channel o).
  const uint32_t rep = r > 1 ? r : rp;                      // channel rep * o + a is channel o
  const uint32_t outC = rep * L.out_c;
  std::vector<int32_t> bias(outC), mult(outC);
  for (uint32_t o = 0; o < outC; ++o) { bias[o] = L.bias[o / rep]; mult[o] = L.mult[o / rep]; }
  BinaryEmitter &E = *ctx.activeEmitter;
  E.alignWeights(16);
  const uint64_t wOff = E.appendWeights(w.data(), w.size());
  E.alignWeights(16);
  const uint64_t bOff = E.appendWeights(bias.data(), outC * sizeof(int32_t));
  const uint64_t sOff = E.appendWeights(mult.data(), outC * sizeof(int32_t));
  const std::vector<uint32_t> shifts(outC, L.shift);
  const uint64_t shOff = E.appendWeights(shifts.data(), shifts.size() * sizeof(uint32_t));
  const uint64_t lutOff = L.use_lut ? E.appendWeights(L.lut.data(), L.lut.size()) : 0;

  NeonHasConv2DInstr ins = {};
  ins.opcode = NeonOpcode::HAS_CONV2D;
  ins.act_type = L.use_lut ? 2 : 0;
  ins.flags = uint8_t((p.pad_tail ? 1u : 0u) |            // FLAGS bit 0 PAD_TAIL
                      ((rp - 1) << NEON_HAS_FLAGS_ROWPACK_SHIFT));   // bits 7:4 row packing (§16.3)
  ins.io_layout = g ? uint8_t(rowstack ? NEON_HAS_IO_DWGROUP_ROWSTACK : NEON_HAS_IO_DWGROUP)
                    : rowstack ? uint8_t(NEON_HAS_IO_ROWSTACK) : L.io_layout;
  // Flat plan: the instruction describes the layer as one row of H x W positions (packed: of
  // H x W / r positions with r times the channels -- the same bytes).
  ins.in_c = L.in_c * r;
  ins.in_h = p.flat ? 1u : L.in_h;
  ins.in_w = p.flat ? uint32_t(nPos / r) : L.in_w;
  ins.out_c = r * L.out_c;                                 // row packing keeps the layer's out_c
  ins.out_h = p.flat ? 1u : L.out_h;
  ins.out_w = p.flat ? uint32_t(nPos / r) : L.out_w;
  ins.kernel_h = static_cast<uint16_t>(L.kh);
  ins.kernel_w = static_cast<uint16_t>(L.kw);
  ins.stride = static_cast<uint16_t>(L.stride);
  ins.pad_t = static_cast<uint16_t>(p.pad_t); ins.pad_b = static_cast<uint16_t>(p.pad_b);
  ins.pad_l = static_cast<uint16_t>(p.pad_l); ins.pad_r = static_cast<uint16_t>(p.pad_r);
  ins.tile_cout = p.tile_cout; ins.tile_h = p.tile_h; ins.tile_w = p.tile_w;
  ins.tile_cin = p.tile_cin;   ins.y_used = p.y_used;
  ins.input_zero_point = L.in_zp;
  ins.output_zero_point = L.out_zp;
  ins.weight_offset = wOff; ins.weight_bytes = w.size();
  ins.bias_offset = bOff;   ins.scale_offset = sOff;
  ins.shift_offset = shOff; ins.lut_offset = lutOff;
  E.appendHasConv2D(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

  std::printf("[HasConv] %ux%ux%u -> %ux%ux%u k%ux%u s%u pad t%u b%u l%u r%u | "
              "TILE_COUT %u TILE_CIN %u (%u passes) TILE_H %u TILE_W %u Y_USED %u act %u zp %d%s%s%s%s",
              L.in_c, L.in_h, L.in_w, L.out_c, L.out_h, L.out_w, L.kh, L.kw, L.stride,
              p.pad_t, p.pad_b, p.pad_l, p.pad_r, p.tile_cout, p.tile_cin, eC / p.tile_cin,
              p.tile_h, p.tile_w, p.y_used, unsigned(ins.act_type),
              L.out_zp,
              L.io_layout == NEON_HAS_IO_ROWMAJOR ? " FC" : "",
              p.flat ? " FLAT (one row)" : "", rowstack ? " ROWSTACK" : "",
              p.pad_tail ? " PAD_TAIL" : "");
  if (g)
    std::printf(" DWGROUP %u (%u instr)", g, (L.in_c + g - 1) / g);
  if (r > 1)
    std::printf(" PACK %u", r);
  if (rp > 1)
    std::printf(" ROWPACK %u", rp);
  std::printf("\n");
  return true;
}

} // namespace npu_mlir
