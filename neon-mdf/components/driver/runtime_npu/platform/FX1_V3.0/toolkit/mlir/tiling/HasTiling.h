//===- HasTiling.h - K x C_in split plan for the V4.7 HasNpuTop -*- C++ -*-===//
//
// A Conv2D / FC GEMM anchor whose native weight block [K_padded][tile] does not fit one
// SRAM-B bank runs as ONE whole-layer extended GEMM_FUSED on HasNpuTop, which splits
// K = kh*kw*C_in into IN_C/TILE_CIN core passes accumulated in SRAM-C
// (SW_INTEGRATION_GUIDE.md §3.3, §6.1; TILING_GUIDE.md §3, §7).
//
// --compute-tile-sizes decides the routing and the plan and stores it as
// nsm_config["has_tiling"] on the anchor. Pass 9 copies nsm_config onto accel.compute
// (and leaves the anchor untiled), so Pass 10 reads the same dictionary and only serializes.
//===----------------------------------------------------------------------===//
#pragma once

#include "device/VP_FX1_V2.0/toolkit/mlir/tiling/HasCostModel.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "llvm/ADT/StringRef.h"
#include <algorithm>
#include <cstdint>
#include <string>

namespace npu_mlir {

/// Key inside npu_mlir.nsm_config of a GEMM anchor routed to HasNpuTop.
inline constexpr llvm::StringLiteral kHasTilingKey = "has_tiling";

/// HasNpuTop limits that npu_mlir.hw_config does not carry (TILING_GUIDE.md §3).
inline constexpr uint32_t kHasOutLanes   = 32;     // array columns = epilogue lanes -> TILE_COUT <= 32
inline constexpr uint32_t kHasMaxYUsed   = 32;     // array rows -> positions per context
inline constexpr uint64_t kHasSramCBytes = 98304;  // SRAM-C of the built instance, bytes per buffer
                                                   // (callers pass the configured size; PLAN_sram_dse.md §4)

/// One layer as the controller sees it: activations [C][H][W] (an FC is [K][1][M]).
struct HasLayerShape {
  uint32_t in_c = 0, in_h = 0, in_w = 0;      // unpadded input
  uint32_t out_c = 0, out_h = 0, out_w = 0;
  uint32_t kh = 1, kw = 1, stride = 1;
  uint32_t pad_t = 0, pad_l = 0;               // bottom/right are derived from the output shape
};

/// The plan: the TILE_* / Y_USED registers plus the padding the runtime applies with zp_in.
/// flat = 1: TILING_GUIDE.md §6 rule 2 -- the 1x1 / stride 1 / unpadded layer is written as ONE
/// row: the instruction carries IN_H = OUT_H = 1 and IN_W = OUT_W = H x W ([C][H][W] and
/// [C][1][H*W] are the same bytes), TILE_H = 1 and TILE_W a multiple of 32, so Y_used = 32.
struct HasTilePlan {
  uint32_t tile_cout = 0, tile_h = 0, tile_w = 0, tile_cin = 0, y_used = 0;
  uint32_t pad_t = 0, pad_b = 0, pad_l = 0, pad_r = 0;
  uint32_t flat = 0;
  // rowstack = 1: the stride-1 KhxKw conv runs as a 1 x Kw conv over one row of the
  // row-stacked input X'[(c, ky)][y * Wp + x] (PLAN_has_tiling_search_v2.md §1.4); TILE_CIN
  // then counts stacked channels (divides in_c * kh). pad_tail = 1: FLAGS.PAD_TAIL.
  uint32_t rowstack = 0;
  uint32_t pad_tail = 0;
  // dw_group = g > 0: a depthwise layer runs as ceil(C / g) dense convs of g channels (the last
  // one narrower), each over its [g][H][W] slices (io_layout NEON_HAS_IO_DWGROUP[_ROWSTACK]);
  // tile_cout = g, and a group with fewer channels uses hasDwGroupTileCin. pack = r >= 2: the
  // 1x1 layer runs flat with r * Cin / r * Cout channels over H*W / r positions
  // (PLAN_has_tiling_search_v2.md §9.2.3, §9.2.2); tile_cout and tile_cin count packed channels.
  uint32_t dw_group = 0;
  uint32_t pack = 0;
  // rowpack = r >= 2 (with rowstack = 1): r output rows side by side in the array columns, over
  // J = kh + stride * (r - 1) stacked input rows (PLAN_has_tiling_search_v2.md §16.3); tile_cout
  // counts packed channels (o, d), tile_cin stacked channels. rowstack = 1 with any stride: §16.2.
  uint32_t rowpack = 0;
  // cpu_direct = 1: target is HAS_CPU_DIRECT=1 (CD_PROGRAM 0x0B).
  uint32_t cpu_direct = 0;
  uint32_t cd_opgen = 0;
};

/// What the tile search needs to know about a layer beyond its shape (PLAN_has_tiling_search_v2.md §9.7).
/// depthwise: the shape is the dense block-diagonal form of a DWCONV on HasNpuTop (has-dw-backend=has);
/// lut: the instruction loads the activation LUT (cost of an extra instruction); dwGroups / pwSearch:
/// options has-dw-groups / has-pw-search.
struct HasLayerTraits {
  bool depthwise = false;
  bool lut = false;
  bool dwGroups = false;
  bool pwSearch = false;
};

/// The native serializers' refusal test (Conv2DOBPSerializer / FCParamSerializer,
/// OpParamSerializer.cpp): one [K_padded][tile] weight block does not fit one SRAM-B bank.
inline bool hasNeedsCinSplit(int64_t K, int64_t tile, int64_t bBank) {
  const int64_t kPadded = (K + tile - 1) / tile * tile;
  return kPadded * tile > bBank;
}

/// Largest divisor of n that is <= cap; 0 when cap == 0.
inline uint32_t hasLargestDivisorAtMost(uint32_t n, uint32_t cap) {
  for (uint32_t d = std::min(n, cap); d >= 1; --d)
    if (n % d == 0) return d;
  return 0;
}

/// TILING_GUIDE.md §6 rule 2 applies: 1x1, stride 1, no padding, a map of more than one row
/// and more than 32 positions, and at least one full band of 32 output channels. A layer with
/// fewer than 32 output channels (YOLOv8 DFL, Cout 1) keeps the 2-D plan: its cost is the
/// X_used < 32 stall (HAS_VALIDATION.md H28), which the one-row layout does not remove.
inline bool hasFlattenable(const HasLayerShape &L) {
  return L.kh == 1 && L.kw == 1 && L.stride == 1 && L.pad_t == 0 && L.pad_l == 0 &&
         L.in_h == L.out_h && L.in_w == L.out_w && L.out_h > 1 && L.out_c >= kHasOutLanes &&
         uint64_t(L.out_h) * L.out_w > kHasMaxYUsed &&
         uint64_t(L.out_h) * L.out_w <= UINT32_MAX;
}

/// The rules of TILING_GUIDE.md §7, restricted to what the controller needs to be correct:
/// at most 32 output channels per band; the largest Cin part whose weights fit SRAM-B
/// (<= forcedTileCin when the test hook is on); a 1x1 / stride 1 / unpadded layer on a map is
/// written as one row of H x W positions when flatten1x1 is set (rule 2, plan.flat = 1); a
/// one-row 1x1 layer (FC or flattened) gets TILE_W = a multiple of 32 up to
/// min(768, A / TILE_CIN, C / TILE_COUT) with Y_USED = 32; any other layer whole-row tiles of
/// <= 32 positions with Y_USED = width; then the tallest tile whose input window (one Cin part)
/// fits SRAM-A and whose int32 psums fit SRAM-C. Returns false with `why` set when no plan exists.
inline bool planHasTiles(const HasLayerShape &shape, uint64_t aBank, uint64_t bBank,
                         uint32_t forcedTileCin, bool useYUsed, bool flatten1x1,
                         HasTilePlan &p, std::string &why, uint64_t cBank = kHasSramCBytes,
                         uint32_t cdMaxPackets = 0) {
  p = HasTilePlan{};
  // SRAM-C: int32 partial sums of one tile; a one-row tile is at most cBank / (4 x 32) wide.
  const uint64_t cElems = cBank / 4, maxRowW = cBank / 128;
  HasLayerShape L = shape;
  if (flatten1x1 && hasFlattenable(shape)) {
    L.in_h = L.out_h = 1;
    L.in_w = L.out_w = shape.out_h * shape.out_w;
    p.flat = 1;
  }
  if (!L.in_c || !L.in_h || !L.in_w || !L.out_c || !L.out_h || !L.out_w || !L.kh || !L.kw ||
      !L.stride) {
    why = "incomplete geometry";
    return false;
  }
  // Padding: top/left from the conv; bottom/right = what the last window needs (TFLite SAME
  // may pad only there). Rows the last window never reads are not padded.
  const int64_t pb = std::max<int64_t>(0, int64_t(L.out_h - 1) * L.stride + L.kh - L.in_h - L.pad_t);
  const int64_t pr = std::max<int64_t>(0, int64_t(L.out_w - 1) * L.stride + L.kw - L.in_w - L.pad_l);
  if (L.pad_t >= L.kh || L.pad_l >= L.kw || pb >= int64_t(L.kh) || pr >= int64_t(L.kw)) {
    why = "pads inconsistent with the output shape";
    return false;
  }
  p.pad_t = L.pad_t; p.pad_l = L.pad_l;
  p.pad_b = uint32_t(pb); p.pad_r = uint32_t(pr);

  // SRAM-B: tile_cout * (kh*kw*tile_cin) <= one buffer; tile_cin must divide in_c.
  p.tile_cout = std::min(kHasOutLanes, L.out_c);
  const uint32_t ctB = uint32_t(bBank / (uint64_t(p.tile_cout) * L.kh * L.kw));
  p.tile_cin = hasLargestDivisorAtMost(L.in_c, forcedTileCin ? std::min(forcedTileCin, ctB) : ctB);
  if (!p.tile_cin) {
    why = "no TILE_CIN dividing IN_C fits SRAM-B";
    return false;
  }

  // Width candidates: preferred first, then halves (only if one row does not fit SRAM-A).
  uint32_t w0 = L.out_w;
  if (L.kh == 1 && L.kw == 1 && L.stride == 1 && L.out_h == 1 && L.out_w > kHasMaxYUsed) {
    const uint64_t cap = std::min<uint64_t>({maxRowW, aBank / p.tile_cin,
                                             cElems / p.tile_cout, L.out_w});
    w0 = cap >= kHasMaxYUsed ? uint32_t(cap / kHasMaxYUsed * kHasMaxYUsed) : kHasMaxYUsed;
  } else if (w0 > kHasMaxYUsed) {
    const uint32_t d = hasLargestDivisorAtMost(L.out_w, kHasMaxYUsed);
    w0 = (d >= 8) ? d : kHasMaxYUsed;
  }
  for (uint32_t w = w0; w >= 1; w = (w > 1) ? w / 2 : 0) {
    const uint64_t aW = uint64_t(w - 1) * L.stride + L.kw;
    for (uint32_t h = L.out_h; h >= 1; --h) {
      const uint64_t aH = uint64_t(h - 1) * L.stride + L.kh;
      const uint64_t cNeed = cdMaxPackets
                                 ? ((uint64_t(p.tile_cout) * h * w + 31ull) & ~31ull)
                                 : (uint64_t(p.tile_cout) * h * w);
      const bool pkOk = !cdMaxPackets || hasTilePackets(p.tile_cout, h, w) <= cdMaxPackets;
      if (uint64_t(p.tile_cin) * aH * aW <= aBank &&
          cNeed <= cElems && pkOk) {
        p.tile_w = w;
        p.tile_h = h;
        // Y_USED applies only to tiles whose width it divides; narrower edge tiles fall back
        // to gcd(width, 32) in the controller.
        const uint32_t y = (w <= kHasMaxYUsed) ? w : (w % kHasMaxYUsed == 0 ? kHasMaxYUsed : 0);
        p.y_used = useYUsed ? y : 0;
        return true;
      }
    }
  }
  why = "the input window of one output position does not fit SRAM-A";
  return false;
}

/// The layer as the controller executes a plan. The firmware stages the input UNPADDED and the
/// hardware inserts the border (PAD_T/L/B/R + PAD_VALUE, NPUV4Runtime::triggerHasConv); a flat
/// plan is one row of H x W positions; a row-stacked plan is the stacked 1 x Kw layer; a packed
/// plan is the packed one-row layer; a grouped depthwise plan is its first (full) group.
inline HasCostLayer hasCostLayerOf(const HasLayerShape &s, const HasTilePlan &p) {
  HasCostLayer L;
  L.cin = s.in_c; L.cout = s.out_c; L.kh = s.kh; L.kw = s.kw; L.s = s.stride;
  if (p.dw_group)
    L.cin = L.cout = std::min(p.dw_group, s.in_c);
  if (p.flat) {
    L.ih = 1; L.iw = s.out_h * s.out_w; L.oh = 1; L.ow = s.out_h * s.out_w;
    HasCostLayer R;
    if (p.pack > 1 && hasPackPointwiseLayer(L, p.pack, R))
      return R;
    return L;
  }
  L.ih = s.in_h; L.iw = s.in_w; L.oh = s.out_h; L.ow = s.out_w;
  L.pad_t = p.pad_t; L.pad_l = p.pad_l;
  if (p.rowstack) {
    HasCostLayer R;
    if (hasRowStackLayer(L, p.pad_b, p.pad_r, R, p.rowpack > 1 ? p.rowpack : 1u))
      return R;
  }
  return L;
}

/// Predicted cycles of the rule plan and of the plan finally chosen (PLAN_has_tiling_search_v2.md §1.7).
struct HasPlanPrediction {
  double rules = 0, chosen = 0, chosenVp47 = 0;
  bool searched = false;
};

/// planHasTiles (rules) as the seed and fallback, then the exhaustive search of HasCostModel.h:
///  1. the 2-D (or flat) layout, adopted when its objective is >= 1 % below the rule plan's;
///  2. when allowRowStack and the layer is a KxK conv (stride 1, or any stride with
///     opts.rowStackStride2), the row-stacked layout, adopted when its objective is >=
///     rowStackMargin below the best plan so far (staging cost of the K-fold input copy is not in
///     the model); 2b. CONV2D with stride >= 2, r = 2 .. opts.rowPackMax: the row-packed layout (§16.3), adopted
///     under the same margin rule;
///  3. traits.pwSearch, 1x1 / stride 1 / unpadded: the other layout (flat <-> 2-D), then the
///     packed layouts for TILE_COUT < 32 (§9.2.2), each adopted when >= 1 % better;
///  4. traits.depthwise && traits.dwGroups: channel groups, CHW and (allowRowStack) row-stacked
///     (§9.2.3, §9.7); a row-stacked candidate needs rowStackMargin when the best plan so far is
///     not row-stacked, any other candidate 1 %.
/// Every comparison includes the instructions a candidate adds (hasInstrCycles). TILE_COUT and
/// the padding stay those of the rule plan, except for groups and packing. Layers with
/// TILE_COUT < 8 (YOLOv8 DFL) keep the rule plan: the model is not calibrated for them. The search
/// plans for the SRAM sizes passed in (aBank, bBank, cBank: bytes of one ping-pong buffer; PLAN_sram_dse.md §4).
inline bool planHasTilesSearch(const HasLayerShape &shape, uint64_t aBank, uint64_t bBank,
                               uint32_t forcedTileCin, bool useYUsed, bool flatten1x1,
                               const HasSearchOptions &opts0, bool allowRowStack,
                               double rowStackMargin, const HasLayerTraits &traits,
                               HasTilePlan &p, HasPlanPrediction &pred,
                               std::string &why, uint64_t cBank = kHasSramCBytes) {
  pred = HasPlanPrediction{};
  HasSearchOptions opts = opts0;
  opts.sram = HasSramConfig{aBank, bBank, cBank};
  const uint32_t cdMaxPk = opts.cpuDirect ? opts.cdMaxPackets : 0u;
  if (!planHasTiles(shape, aBank, bBank, forcedTileCin, useYUsed, flatten1x1, p, why, cBank, cdMaxPk))
    return false;
  const HasCostLayer L = hasCostLayerOf(shape, p);
  const HasCostTiling rules{p.tile_cout, p.tile_cin, p.tile_h, p.tile_w, p.y_used, false};
  const HasCostResult rr = opts.cpuDirect ? hasPredictCyclesCd(L, rules, opts)
                                          : hasPredictCycles(L, rules, opts.prof);
  pred.rules = pred.chosen = rr.cycles;
  pred.chosenVp47 = opts.cpuDirect ? rr.cycles : hasPredictCycles(L, rules, kHasProfileVp47).cycles;
  if (p.tile_cout < 8)
    return true;
  double bestJ = hasObjective(rr, opts);
  HasCostTiling best;
  HasCostResult r;
  // Adopts `T` on the hardware layer `H` when its objective clears the margin of its kind.
  auto adopt = [&](const HasCostLayer &H, const HasCostTiling &T, const HasCostResult &res,
                   bool rowstack, double vp47) {
    const double J = hasObjective(res, opts);
    const double keep = (rowstack && !p.rowstack) ? 1.0 - rowStackMargin : 0.99;
    if (J > keep * bestJ)
      return false;
    p.tile_cout = T.cout_t; p.tile_cin = T.cin_t; p.tile_h = T.h_t; p.tile_w = T.w_t;
    p.y_used = T.y_used; p.pad_tail = T.pad_tail ? 1u : 0u;
    p.rowstack = rowstack ? 1u : 0u;
    pred.chosen = res.cycles;
    pred.chosenVp47 = vp47 >= 0 ? vp47 : (opts.cpuDirect ? res.cycles : hasPredictCycles(H, T, kHasProfileVp47).cycles);
    bestJ = J;
    return true;
  };
  if (hasSearchTiles(L, p.tile_cout, forcedTileCin, useYUsed, opts, best, r)) {
    pred.searched = true;
    adopt(L, best, r, false, -1);
  }
  // 2. Row stacking (§1.4); a layer with stride >= 2 only with has-row-stack-s2 (§16.2). The same
  // gate applies to the row-stacked depthwise groups of step 4.
  const bool rowStackOk = allowRowStack && (shape.stride == 1 || opts.rowStackStride2);
  HasCostLayer R;
  if (rowStackOk && forcedTileCin == 0 && !p.flat && hasRowStackLayer(L, p.pad_b, p.pad_r, R) &&
      hasSearchTiles(R, p.tile_cout, 0, useYUsed, opts, best, r)) {
    pred.searched = true;
    adopt(R, best, r, true, -1);
  }
  // 2b. Row packing (§16.3, CONV2D with stride >= 2): r output rows of floor(32 / r) channels
  // share the 32 array columns, TILE_COUT = r * min(Cout, floor(32 / r)).
  for (uint32_t k = 2; rowStackOk && shape.stride >= 2 && forcedTileCin == 0 && !p.flat &&
                       !traits.depthwise && k <= opts.rowPackMax && k <= kHasOutLanes; ++k) {
    HasCostLayer P;
    const uint32_t ct = k * std::min(shape.out_c, kHasOutLanes / k);
    if (!hasRowStackLayer(L, p.pad_b, p.pad_r, P, k) ||
        !hasSearchTiles(P, ct, 0, useYUsed, opts, best, r))
      continue;
    pred.searched = true;
    const HasTilePlan was = p;
    p.rowpack = k;
    if (!adopt(P, best, r, true, -1))
      p = was;
  }

  const bool pointwise = shape.kh == 1 && shape.kw == 1 && shape.stride == 1 && !p.pad_t &&
                         !p.pad_l && !p.pad_b && !p.pad_r && shape.in_h == shape.out_h &&
                         shape.in_w == shape.out_w && shape.out_h > 1 && !traits.depthwise &&
                         uint64_t(shape.out_h) * shape.out_w <= UINT32_MAX;
  if (traits.pwSearch && pointwise && forcedTileCin == 0) {
    // 3a. The other layout: flat <-> 2-D (the rule plan picks by hasFlattenable only).
    HasTilePlan q = p;
    q.flat = p.flat ? 0u : 1u;
    const HasCostLayer O = hasCostLayerOf(shape, q);
    if (hasSearchTiles(O, p.tile_cout, 0, useYUsed, opts, best, r)) {
      pred.searched = true;
      const uint32_t was = p.flat;
      p.flat = q.flat;
      if (!adopt(O, best, r, false, -1))
        p.flat = was;
    }
    // 3b. Packing: r copies of the output channels side by side in the array.
    const uint32_t cout = shape.out_c;
    HasCostLayer F;
    F.cin = shape.in_c; F.cout = cout; F.ih = F.oh = 1; F.iw = F.ow = shape.out_h * shape.out_w;
    for (uint32_t k = 2; cout < kHasOutLanes && k * cout <= kHasOutLanes; ++k) {
      HasCostLayer P;
      if (!hasPackPointwiseLayer(F, k, P) ||
          !hasSearchTiles(P, k * cout, 0, useYUsed, opts, best, r))
        continue;
      pred.searched = true;
      const HasTilePlan was = p;
      p.flat = 1; p.pack = k;
      if (!adopt(P, best, r, false, -1)) {
        p = was;
      }
    }
  }

  if (traits.depthwise && traits.dwGroups && forcedTileCin == 0 && shape.in_c > 8) {
    for (int rs = 0; rs < 2; ++rs) {
      const bool rowstack = rs == 1;
      if (rowstack && !(rowStackOk && hasRowStackLayer(L, p.pad_b, p.pad_r, R)))
        continue;
      uint32_t g = 0;
      if (!hasSearchDwGroups(L, p.pad_b, p.pad_r, rowstack, useYUsed, opts, traits.lut, g, best, r))
        continue;
      pred.searched = true;
      const double vp = hasPredictDwGroups(L, p.pad_b, p.pad_r, rowstack, g, best,
                                           kHasProfileVp47, traits.lut).cycles;
      const HasTilePlan was = p;
      if (adopt(L, best, r, rowstack, vp))
        p.dw_group = g;
      else
        p = was;
    }
  }
  return true;
}

/// nsm_config["has_tiling"] value of a plan. "flat" is written only when set, so the
/// attribute of every 2-D plan stays byte-identical to the one before rule 2.
inline mlir::DictionaryAttr hasPlanToAttr(mlir::Builder &b, const HasTilePlan &p) {
  auto n = [&](llvm::StringRef k, uint32_t v) { return b.getNamedAttr(k, b.getI64IntegerAttr(v)); };
  llvm::SmallVector<mlir::NamedAttribute, 10> a = {
      n("tile_cout", p.tile_cout), n("tile_h", p.tile_h), n("tile_w", p.tile_w),
      n("tile_cin", p.tile_cin),   n("y_used", p.y_used), n("pad_t", p.pad_t),
      n("pad_b", p.pad_b),         n("pad_l", p.pad_l),   n("pad_r", p.pad_r)};
  if (p.flat)
    a.push_back(n("flat", p.flat));
  if (p.rowstack)
    a.push_back(n("rowstack", p.rowstack));
  if (p.pad_tail)
    a.push_back(n("pad_tail", p.pad_tail));
  if (p.dw_group)
    a.push_back(n("dw_group", p.dw_group));
  if (p.pack)
    a.push_back(n("pack", p.pack));
  if (p.rowpack)
    a.push_back(n("rowpack", p.rowpack));
  if (p.cpu_direct) {
    a.push_back(n("cpu_direct", p.cpu_direct));
    a.push_back(n("cd_opgen", p.cd_opgen));
  }
  return b.getDictionaryAttr(a);
}

/// True when nsm_config carries a HasNpuTop plan (cheap test for Pass 9 / Pass 10).
inline bool hasTilingPresent(mlir::DictionaryAttr nsmConfig) {
  return nsmConfig && nsmConfig.get(kHasTilingKey);
}

/// Reads the plan back from nsm_config; false when absent or incomplete. "flat" is optional
/// (absent = 0: plans written before rule 2).
inline bool hasPlanFromConfig(mlir::DictionaryAttr nsmConfig, HasTilePlan &p) {
  if (!nsmConfig)
    return false;
  auto d = nsmConfig.getAs<mlir::DictionaryAttr>(kHasTilingKey);
  if (!d)
    return false;
  bool ok = true;
  auto g = [&](llvm::StringRef k, uint32_t &v) {
    if (auto a = d.getAs<mlir::IntegerAttr>(k)) v = uint32_t(a.getInt());
    else ok = false;
  };
  g("tile_cout", p.tile_cout); g("tile_h", p.tile_h); g("tile_w", p.tile_w);
  g("tile_cin", p.tile_cin);   g("y_used", p.y_used);
  g("pad_t", p.pad_t); g("pad_b", p.pad_b); g("pad_l", p.pad_l); g("pad_r", p.pad_r);
  auto f = d.getAs<mlir::IntegerAttr>("flat");
  p.flat = f ? uint32_t(f.getInt()) : 0u;
  auto rs = d.getAs<mlir::IntegerAttr>("rowstack");
  p.rowstack = rs ? uint32_t(rs.getInt()) : 0u;
  auto pt = d.getAs<mlir::IntegerAttr>("pad_tail");
  p.pad_tail = pt ? uint32_t(pt.getInt()) : 0u;
  auto dg = d.getAs<mlir::IntegerAttr>("dw_group");
  p.dw_group = dg ? uint32_t(dg.getInt()) : 0u;
  auto pk = d.getAs<mlir::IntegerAttr>("pack");
  p.pack = pk ? uint32_t(pk.getInt()) : 0u;
  auto rp = d.getAs<mlir::IntegerAttr>("rowpack");
  p.rowpack = rp ? uint32_t(rp.getInt()) : 0u;
  auto cd = d.getAs<mlir::IntegerAttr>("cpu_direct");
  p.cpu_direct = cd ? uint32_t(cd.getInt()) : 0u;
  auto og = d.getAs<mlir::IntegerAttr>("cd_opgen");
  p.cd_opgen = og ? uint32_t(og.getInt()) : 0u;
  return ok;
}

} // namespace npu_mlir
