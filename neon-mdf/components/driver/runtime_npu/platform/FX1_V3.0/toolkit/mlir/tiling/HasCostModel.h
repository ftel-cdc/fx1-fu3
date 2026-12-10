//===- HasCostModel.h - cycle model and tile search for HasNpuTop ---*- C++ -*-===//
//
// Predicted cycles of one HasNpuTop GEMM_FUSED (HAS_CONV2D) instruction for a given tiling,
// and the exhaustive per-layer search that minimizes them (PLAN_has_tiling_search.md §1,
// extended by PLAN_has_tiling_search_v2.md: hardware padding, PAD_TAIL, DDR weight, row stacking,
// depthwise channel groups).
//
// The model mirrors the V4.7 controller as VP_FX1_V2.0 runs it (profile Recommended):
//   has/has_tile_iter.h   tile grid, input window (may reach into the padding), X_used, Y_used,
//                         PAD_TAIL (edge tiles computed at TILE_COUT channels / width rounded to Y)
//   has/has_npu_top.h     exec_tiles_ovl (one step per tile pass), pick_spatial_outer,
//                         weight-block reuse keyed (band, pass), prefetch / write-back overlap
//   has/has_dma.h         one read port and one write port, 8 cycles per 128-byte burst; 3-D
//                         descriptors move only the in-bounds part of a window
// Core time per pass:     n_ctx * max(stall * Kt, 230) + 281        (TILING_GUIDE.md §4)
// Reference implementation: SCRATCH/has_tiling/has_cost.py (simulate with c_layer = 0, act = False).
// Pure C++: no MLIR, so the same header builds in the compiler and in a host test.
//===----------------------------------------------------------------------===//
#pragma once

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <vector>

namespace npu_mlir {

/// Stall factors of the core law. target: a partially filled array is not penalized (planning
/// default). vp47: the VP V4.7 model (H28 x2 when X_used < 32 or a 1x1 tile has Y_used < 32).
/// Both keep the measured 3x3 stride-2 / Y_used = 32 context cost (H29).
struct HasStallProfile {
  double xStall = 1.0;     // X_used < 32
  double y1x1Stall = 1.0;  // 1x1 kernel with Y_used < 32
  double s2Y32 = 1.32;     // 3x3 stride 2 with Y_used = 32
  // The VP runs with SAURIA_CORE_RTL_C_BCAST=1 (vendor proposal "bias broadcast", has_npu_top.h
  // prefetch_c): CH3 moves 4 B per channel of a tile instead of 4 B per output element
  // (PLAN_has_tiling_search_v2.md §16.4; option has-bias-bcast).
  bool biasBcast = false;
};
inline constexpr HasStallProfile kHasProfileTarget{1.0, 1.0, 1.32};
inline constexpr HasStallProfile kHasProfileVp47{2.0, 2.0, 1.32};

/// The layer as the controller sees it. ih / iw are the sizes of the input in the window;
/// pad_t / pad_l the top / left padding the hardware inserts (PAD_T / PAD_L). Bottom / right
/// padding follow from the output size (windows are clipped to the input). A pre-padded or flat
/// (rule 2) or row-stacked layer has pad_t = pad_l = 0.
struct HasCostLayer {
  uint32_t cin = 0, ih = 0, iw = 0, cout = 0, oh = 0, ow = 0, kh = 1, kw = 1, s = 1;
  uint32_t pad_t = 0, pad_l = 0;
};

/// One candidate tiling (the TILE_* / Y_USED registers and FLAGS.PAD_TAIL; Y_USED 0 = not written).
struct HasCostTiling {
  uint32_t cout_t = 0, cin_t = 0, h_t = 0, w_t = 0, y_used = 0;
  bool pad_tail = false;
};

struct HasCostResult {
  double cycles = 0;       // predicted instruction cycles without the per-layer constant
  double core = 0;         // sum of core pass cycles
  uint64_t steps = 0;      // tile passes
  uint64_t tiles = 0;
  uint64_t readBytes = 0;  // bytes over the read port (A windows, weight blocks, bias preload)
};

/// Bytes of ONE ping-pong buffer of each SRAM (PLAN_sram_dse.md). The defaults are the built
/// instance (TILING_GUIDE.md §3, hw_config/FX1_acc.json bank_size): A 79 KB, B 81 KB, C 96 KB.
struct HasSramConfig {
  uint64_t aBytes = 80896;   // SRAM-A (input windows, int8)
  uint64_t bBytes = 82944;   // SRAM-B (weight blocks, int8)
  uint64_t cBytes = 98304;   // SRAM-C (int32 partial sums)
};

/// Search controls. ddrWeight adds ddrWeight cycles per read-port byte to the objective
/// (0 = cycles only); padTail lets the search try FLAGS.PAD_TAIL (it wins only when the
/// profile stalls partially filled arrays, i.e. vp47); sram = the capacities to plan for.
struct HasSearchOptions {
  HasStallProfile prof = kHasProfileTarget;
  double ddrWeight = 0.0;
  bool padTail = false;
  HasSramConfig sram{};
  // PLAN_has_tiling_search_v2.md Part 3: row stacking of stride >= 2 layers (has-row-stack-s2)
  // and the largest row packing r tried (has-row-pack; 1 = off).
  bool rowStackStride2 = false;
  uint32_t rowPackMax = 1;
  // PAD_TAIL candidates for layers with stride >= 2 (has-pad-tail-s2): with Y_USED 31 they avoid
  // the H29 context, and a row-stacked row rarely is a multiple of Y (§16.5).
  bool padTailStride2 = false;
  // HAS_CPU_DIRECT=1 target: sram_limits_rev(NEO_REV_2), <=613 packets/tile, CPU+GVU+DMA model
  bool cpuDirect = false;
  uint32_t cdMaxPackets = 613; // sbank max packets per enable minus closing packet (614 - 1)
  bool cdOpgen = true;         // HAS_DMA_OPGEN=1 available (PAD2D for A, COPY3 for vbank2 scatter)
};

namespace hascost {
inline constexpr uint64_t kSramA = 80896, kSramB = 82944, kSramCElems = 24576;   // built instance (= HasSramConfig{})
inline constexpr uint64_t kBurstBytes = 128, kBurstCycles = 8;   // 8 beats x 16 B (AXI-128)
inline constexpr double kCtxFloor = 230.0, kPassCost = 281.0;     // TILING_GUIDE.md §4
inline constexpr double kCoreTail = 18.0;                         // done wait (8) + OBP latency (10)
inline constexpr double kStepCost = 56.5;                         // fitted on YOLOv8m (SCRATCH/has_tiling/calib.json)
inline constexpr double kInstrConst = -1260.6;                    // per instruction, fitted with kStepCost (c_layer)
inline constexpr double kLutLoad = 2.0 * 32 * 64 * 2;             // ACT LUT: 32 lanes x 64 OBP writes x 2 cycles
inline constexpr uint64_t kWinBytes = 0x01000000;                 // FX1_HAS_WIN_SIZE: the firmware's HasNpuTop window

struct Tile {
  int64_t c0, c1, oy0, oy1, ox0, ox1, iy0, iy1, ix0, ix1;
  uint32_t xu, yu;
  uint64_t realC, realW;   // channels / positions written back (PAD_TAIL computes more)
};

inline uint64_t burst(uint64_t bytes) {
  return bytes ? (bytes + kBurstBytes - 1) / kBurstBytes * kBurstCycles : 0;
}
inline uint64_t ceilDiv(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

/// Tile i of the walk; order 0 = channel tile outermost (planner order), 1 = spatial outermost.
inline Tile tileAt(const HasCostLayer &L, const HasCostTiling &T, uint64_t i, int order) {
  const uint64_t nc = ceilDiv(L.cout, T.cout_t), ny = ceilDiv(L.oh, T.h_t), nx = ceilDiv(L.ow, T.w_t);
  uint64_t ci, yi, xi;
  if (order == 1) { ci = i % nc; xi = (i / nc) % nx; yi = i / (nc * nx); }
  else            { xi = i % nx; yi = (i / nx) % ny; ci = i / (nx * ny); }
  Tile t;
  t.c0 = int64_t(ci * T.cout_t);  t.c1 = std::min<int64_t>(t.c0 + T.cout_t, L.cout);
  t.oy0 = int64_t(yi * T.h_t);    t.oy1 = std::min<int64_t>(t.oy0 + T.h_t, L.oh);
  t.ox0 = int64_t(xi * T.w_t);    t.ox1 = std::min<int64_t>(t.ox0 + T.w_t, L.ow);
  const uint32_t wt = uint32_t(t.ox1 - t.ox0);
  t.yu = (T.y_used > 0 && T.y_used <= 32 && wt % T.y_used == 0) ? T.y_used : std::gcd(wt, 32u);
  t.xu = uint32_t(t.c1 - t.c0);
  if (T.pad_tail) {                       // has_tile_iter.h: computed extents, real ones written back
    const uint32_t y = (T.y_used > 0 && T.y_used <= 32) ? T.y_used : 32u;
    if (wt % y) t.ox1 = t.ox0 + int64_t(ceilDiv(wt, y) * y);
    t.c1 = t.c0 + T.cout_t; t.xu = T.cout_t; t.yu = y;
  }
  t.iy0 = t.oy0 * L.s - int64_t(L.pad_t);  t.iy1 = (t.oy1 - 1) * L.s - int64_t(L.pad_t) + L.kh;
  t.ix0 = t.ox0 * L.s - int64_t(L.pad_l);  t.ix1 = (t.ox1 - 1) * L.s - int64_t(L.pad_l) + L.kw;
  t.realC = uint64_t(std::max<int64_t>(0, std::min<int64_t>(t.c1, L.cout) - t.c0));
  t.realW = uint64_t(std::max<int64_t>(0, std::min<int64_t>(t.ox1, L.ow) - t.ox0));
  return t;
}

/// In-bounds bytes of the tile's input window for nc channels (3-D descriptor: the padding is
/// inserted by the hardware, only the real part crosses the bus).
inline uint64_t aBytes(const HasCostLayer &L, const Tile &t, uint64_t nc) {
  const int64_t y = std::min<int64_t>(t.iy1, L.ih) - std::max<int64_t>(t.iy0, 0);
  const int64_t x = std::min<int64_t>(t.ix1, L.iw) - std::max<int64_t>(t.ix0, 0);
  return (y > 0 && x > 0) ? nc * uint64_t(y) * uint64_t(x) : 1;
}

inline uint64_t nel(const Tile &t) { return uint64_t(t.xu) * uint64_t(t.oy1 - t.oy0) * uint64_t(t.ox1 - t.ox0); }

/// has_npu_top.h::pick_spatial_outer (used only without an input-channel split).
inline bool pickSpatialOuter(const HasCostLayer &L, const HasCostTiling &T) {
  const uint64_t nc = ceilDiv(L.cout, T.cout_t);
  if (nc <= 1) return false;
  const uint64_t ns = ceilDiv(L.oh, T.h_t) * ceilDiv(L.ow, T.w_t);
  const uint64_t K = uint64_t(L.cin) * L.kh * L.kw;
  uint64_t a = 0, b = 0;
  for (uint64_t j = 0; j < ns; ++j) a += aBytes(L, tileAt(L, T, j, 0), L.cin);
  for (uint64_t c = 0; c < nc; ++c) b += uint64_t(tileAt(L, T, c * ns, 0).xu) * K;
  return a + b * ns < a * nc + b;
}

inline double coreCycles(const HasCostLayer &L, const Tile &t, uint64_t Kt, const HasStallProfile &P) {
  const uint64_t ht = uint64_t(t.oy1 - t.oy0), wt = uint64_t(t.ox1 - t.ox0);
  const double nctx = double(ht * (wt / t.yu));
  double pen = 1.0;
  if (t.xu < 32) pen = std::max(pen, P.xStall);
  if (L.kh == 1 && L.kw == 1 && t.yu < 32) pen = std::max(pen, P.y1x1Stall);
  // H29: the feeder sweeps (Y - 1) * s + Kw + 33 positions of a kernel row, 4 SRAM-A words for
  // Kw = 3, s = 2, Y = 32 instead of 3. It depends on the kernel width only, so it also holds for
  // the 1 x 3 stride-2 row-stacked layer (PLAN_has_tiling_search_v2.md §16.1).
  if (L.kw == 3 && L.s == 2 && t.yu == 32) pen = std::max(pen, P.s2Y32);
  return nctx * std::max(pen * double(Kt), kCtxFloor) + kPassCost;
}
} // namespace hascost

/// SRAM-A / SRAM-B / SRAM-C and register rules on the largest tile (TILING_GUIDE.md §3);
/// with PAD_TAIL the computed width (rounded up to Y_USED, or 32) is checked.
inline bool hasTilingLegal(const HasCostLayer &L, const HasCostTiling &T,
                           const HasSramConfig &S = HasSramConfig{}) {
  using namespace hascost;
  if (T.cout_t < 1 || T.cout_t > 32 || T.cin_t < 1 || L.cin % T.cin_t || T.h_t < 1 || T.w_t < 1 ||
      T.y_used > 32)
    return false;
  const uint64_t Kt = uint64_t(T.cin_t) * L.kh * L.kw;
  if (uint64_t(T.cout_t) * Kt > S.bBytes) return false;
  const uint64_t h = std::min(T.h_t, L.oh);
  uint64_t w = std::min(T.w_t, L.ow);
  if (T.pad_tail) {
    const uint64_t y = T.y_used ? T.y_used : 32;
    w = ceilDiv(T.w_t, y) * y;
  }
  const uint64_t aH = (h - 1) * L.s + L.kh, aW = (w - 1) * L.s + L.kw;
  return uint64_t(T.cin_t) * aH * aW <= S.aBytes && uint64_t(T.cout_t) * h * w * 4 <= S.cBytes;
}

/// Result packets of one tile pass (PSM order): contexts of y positions row by row, one packet per channel and SRAM-C row the
/// context's lanes touch (x * npos + p0 .. + y - 1). Exact, = cd_plan.py packets() = the DFC trace (PLAN_CPU_DIRECT_FLOW.md §0.3).
inline uint32_t hasTilePackets(uint32_t xu, uint32_t h, uint32_t w, uint32_t y = 0) {
  const uint32_t npos = h * w;
  if (xu == 0 || npos == 0) return 0;
  const uint32_t ye = (y > 0 && y <= 32 && (w % y) == 0) ? y : std::gcd(w, 32u);
  const uint32_t nct = (w + ye - 1) / ye;
  uint32_t n = 0;
  for (uint32_t r = 0; r < h; ++r)
    for (uint32_t j = 0; j < nct; ++j) {
      const uint32_t p0 = r * w + j * ye, len = std::min(ye, w - j * ye);
      for (uint32_t x = 0; x < xu; ++x) {
        const uint32_t e = x * npos + p0;
        n += (e + len - 1) / 32 - e / 32 + 1;
      }
    }
  return n;
}

/// hasTilingLegal plus the CpuDirect packet rule (one tile = one enable).
inline bool hasTilingLegalCd(const HasCostLayer &L, const HasCostTiling &T,
                             const HasSramConfig &S, uint32_t maxPackets = 613) {
  if (!hasTilingLegal(L, T, S)) return false;
  const uint32_t h = std::min(T.h_t, L.oh), w0 = std::min(T.w_t, L.ow);
  const uint32_t y = T.pad_tail ? (T.y_used ? T.y_used : 32)
                                : (T.y_used && w0 % T.y_used == 0 ? T.y_used : std::gcd(w0, 32u));
  const uint32_t w = T.pad_tail ? uint32_t(hascost::ceilDiv(w0, y) * y) : w0;
  const uint32_t xu = T.pad_tail ? T.cout_t : std::min(T.cout_t, L.cout);
  return hasTilePackets(xu, h, w, y) <= maxPackets;
}

/// Predicted cycles of the instruction (has_npu_top.h::exec_tiles_ovl, step by step).
inline HasCostResult hasPredictCycles(const HasCostLayer &L, const HasCostTiling &T,
                                      const HasStallProfile &P) {
  using namespace hascost;
  HasCostResult r;
  const uint64_t nsplit = L.cin / T.cin_t, Kt = uint64_t(T.cin_t) * L.kh * L.kw;
  const int order = (nsplit == 1 && pickSpatialOuter(L, T)) ? 1 : 0;
  const uint64_t n = ceilDiv(L.cout, T.cout_t) * ceilDiv(L.oh, T.h_t) * ceilDiv(L.ow, T.w_t);
  std::vector<Tile> tl(n);
  for (uint64_t i = 0; i < n; ++i) tl[i] = tileAt(L, T, i, order);
  auto wkey = [&](const Tile &t, uint64_t p) { return int64_t(t.c0) * int64_t(nsplit) + int64_t(p); };
  auto preload = [&](const Tile &t) {                                        // int32 psums on CH3
    return P.biasBcast ? uint64_t(4) * t.xu : ceilDiv(nel(t), 32) * 128;
  };
  auto outBytes = [&](const Tile &t) {                                       // int8, real elements only
    return std::max<uint64_t>(1, t.realC * uint64_t(t.oy1 - t.oy0) * t.realW);
  };

  double cyc = double(burst(aBytes(L, tl[0], T.cin_t)) + burst(uint64_t(tl[0].xu) * Kt) + burst(preload(tl[0])));
  int64_t keyNpu = -1, keyHost = wkey(tl[0], 0);
  bool wNew = true;
  const Tile *prev = nullptr;
  const uint64_t steps = n * nsplit;
  for (uint64_t s = 0; s < steps; ++s) {
    const uint64_t i = s / nsplit, p = s % nsplit;
    const bool first = p == 0;
    const Tile &cur = tl[i];
    if (wNew) std::swap(keyNpu, keyHost);
    const double core = coreCycles(L, cur, Kt, P);
    r.core += core;
    uint64_t ab = 0;
    wNew = false;
    if (s + 1 < steps) {
      const uint64_t ni = (s + 1) / nsplit, np = (s + 1) % nsplit;
      const Tile &nx = tl[ni];
      const int64_t nk = wkey(nx, np);
      bool loadW = false;
      if (nk == keyNpu) wNew = false;
      else if (nk == keyHost) wNew = true;
      else { wNew = loadW = true; keyHost = nk; }
      const bool nextA = nsplit > 1 || nx.iy0 != cur.iy0 || nx.iy1 != cur.iy1 || nx.ix0 != cur.ix0 ||
                         nx.ix1 != cur.ix1;
      if (nextA) { ab += burst(aBytes(L, nx, T.cin_t)); r.readBytes += aBytes(L, nx, T.cin_t); }
      if (loadW) { ab += burst(uint64_t(nx.xu) * Kt); r.readBytes += uint64_t(nx.xu) * Kt; }
    }
    uint64_t wb = 0, cpre = 0;
    if (first && prev) wb = burst(outBytes(*prev)) + 1;
    if (first && i + 1 < n) { cpre = burst(preload(tl[i + 1])); r.readBytes += preload(tl[i + 1]); }
    const double rdDone = cpre ? double(std::max(ab, wb) + cpre) : double(ab);
    cyc += kStepCost + std::max({core + kCoreTail, rdDone, double(wb)});
    if (p + 1 == nsplit) prev = &cur;
  }
  cyc += double(burst(outBytes(*prev)) + 3);
  r.cycles = cyc;
  r.steps = steps;
  r.tiles = n;
  return r;
}

/// CpuDirect: predicted cycles of the CPU-played layer (PLAN_CPU_DIRECT_FLOW.md §4.1). Per call: the CPU writes 29 words and polls
/// (kCdCallCpu), the loads of the next call run while the core works (max(core, loads)); per enable: tables + sbank DMA, the closing
/// call and the write-back of its rows. DMA cost = commands x kCdCmd + bytes / 16 (1-D) or descriptors x kCdDesc + bytes / 16 (opgen).
/// Constants: fitted on the 5-layer suite (§0.2) and refitted on the YOLOv8n per-layer runs of G5 (SCRATCH/cpu_direct/calib.json).
inline constexpr double kCdCallCpu = 900.0, kCdCmd = 60.0, kCdDesc = 140.0, kCdEnable = 2400.0;
inline HasCostResult hasPredictCyclesCd(const HasCostLayer &L, const HasCostTiling &T,
                                        const HasSearchOptions &O) {
  using namespace hascost;
  HasCostResult r;
  const bool opgen = O.cdOpgen;
  const uint64_t nsplit = L.cin / T.cin_t, Kt = uint64_t(T.cin_t) * L.kh * L.kw;
  const uint64_t n = ceilDiv(L.cout, T.cout_t) * ceilDiv(L.oh, T.h_t) * ceilDiv(L.ow, T.w_t);
  double cyc = 0;
  uint64_t pkInEnable = 0, enables = 1;
  for (uint64_t i = 0; i < n; ++i) {
    const Tile t = tileAt(L, T, i, 0);
    const uint32_t h = uint32_t(t.oy1 - t.oy0), w = uint32_t(t.ox1 - t.ox0);
    const uint64_t a = aBytes(L, t, T.cin_t);
    // A window: rows x channels runs (1-D) or one PAD2D + one command (opgen); B: 1 command; C: 1 command on the first pass
    const double aCost = opgen ? kCdDesc + kCdCmd + a / 16.0 : double(uint64_t(T.cin_t) * (t.iy1 - t.iy0)) * kCdCmd + a / 16.0;
    const double load = aCost + kCdCmd + (uint64_t(t.xu) * Kt) / 16.0 + (kCdCmd + nel(t) * 4 / 16.0) / double(nsplit);
    const double core = coreCycles(L, t, Kt, O.prof);
    cyc += double(nsplit) * (kCdCallCpu + std::max(core, load));
    const uint32_t pk = hasTilePackets(t.xu, h, w, t.yu);
    if (pkInEnable + pk + 1 > 614) { ++enables; pkInEnable = 0; }
    pkInEnable += pk;
    // write-back: one run per packet and output row (1-D) or a few COPY descriptors per enable (opgen)
    cyc += opgen ? pk * 32 / 16.0 : pk * kCdCmd + pk * 32 / 16.0;
    r.core += core;
    r.readBytes += a + uint64_t(t.xu) * Kt;
  }
  cyc += double(enables) * (kCdEnable + (opgen ? 4 * kCdDesc : 0.0));
  r.cycles = cyc; r.tiles = n; r.steps = n * nsplit;
  return r;
}

/// Objective of the search: cycles plus the optional DDR weight.
inline double hasObjective(const HasCostResult &r, const HasSearchOptions &o) {
  return r.cycles + o.ddrWeight * double(r.readBytes);
}

/// Bytes NPUV4Runtime::triggerHasConvRowStack places in its HasNpuTop window for the hardware
/// layer R: stacked input, weights, bias / scale / shift, LUT and output, each 64-byte aligned.
inline uint64_t hasRowStackWindowBytes(const HasCostLayer &R) {
  auto a64 = [](uint64_t v) { return (v + 63) & ~uint64_t(63); };
  return a64(uint64_t(R.cin) * R.iw) + a64(uint64_t(R.cout) * R.cin * R.kh * R.kw) +
         3 * a64(4 * uint64_t(R.cout)) + a64(256) + a64(uint64_t(R.cout) * R.ow);
}

/// Row stacking (PLAN_has_tiling_search_v2.md §1.4, §16.2, §16.3). A KhxKw convolution with
/// stride s whose output is the full output of the padded input is the 1 x Kw convolution with
/// stride s over ONE row. With the output row pitch Wq = OW - 1 + ceil(Kw / s), the input row
/// pitch Wp = s * Wq, r output rows packed into the channels (r = 1: plain row stacking) and
/// J = Kh + s * (r - 1) stacked input rows per super-row Y < Hq = ceil(OH / r):
///   X'[(c, j)][Y * Wp + x] = Xpad[c][Y * r * s + j][x],                 C'    = J * Cin
///   O'[(o, d)][Y * Wq + x] = O[o][Y * r + d][x]          (x < OW),      Cout' = r * Cout
///   W'[(o, d)][(c, j)][kx] = W[o][c][j - d * s][kx] if 0 <= j - d * s < Kh, else 0
/// IN_W = Hq * Wp + max(0, Kw - s), OUT_W = Hq * Wq; every output row has Wq - OW discarded
/// columns. s = 1, r = 1 is the stride-1 layer of §1.4 (Wq = Wp = OW + Kw - 1). Returns false
/// when the layer is not eligible (Kh == 1, or not the full output) or when the staged layer
/// does not fit the firmware's window (hasRowStackWindowBytes).
inline bool hasRowStackLayer(const HasCostLayer &L, uint32_t padB, uint32_t padR, HasCostLayer &R,
                             uint32_t r = 1) {
  if (L.kh < 2 || L.s < 1 || r < 1 || L.oh < 1 || L.ow < 1) return false;
  const uint64_t s = L.s, hp = uint64_t(L.ih) + L.pad_t + padB, wp = uint64_t(L.iw) + L.pad_l + padR;
  if (hp < (L.oh - 1) * s + L.kh || hp >= L.oh * s + L.kh || wp < (L.ow - 1) * s + L.kw ||
      wp >= L.ow * s + L.kw)
    return false;
  const uint64_t wq = uint64_t(L.ow) - 1 + (L.kw + s - 1) / s, hq = (uint64_t(L.oh) + r - 1) / r;
  const uint64_t J = uint64_t(L.kh) + s * (r - 1);
  const uint64_t len = hq * s * wq + (L.kw > s ? L.kw - s : 0);
  if (len > 0x7fffffffULL || uint64_t(L.cin) * J > 0xffffffffULL || uint64_t(L.cout) * r > 0xffffffffULL)
    return false;
  HasCostLayer T;
  T.cin = uint32_t(L.cin * J); T.ih = 1; T.iw = uint32_t(len);
  T.cout = L.cout * r; T.oh = 1; T.ow = uint32_t(hq * wq);
  T.kh = 1; T.kw = L.kw; T.s = L.s;
  if (hasRowStackWindowBytes(T) > hascost::kWinBytes) return false;
  R = T;
  return true;
}

/// Cycles one more instruction adds outside hasPredictCycles (PLAN_has_tiling_search_v2.md §9.5.4):
/// the fitted per-instruction constant and the load of the activation LUT. Never below 0: the
/// constant is negative because the model over-counts the prologue of large layers, and a split
/// into more instructions must not be rewarded for that.
inline double hasInstrCycles(bool lut) {
  return std::max(0.0, hascost::kInstrConst + (lut ? hascost::kLutLoad : 0.0));
}

/// TILE_CIN of one depthwise group whose hardware layer has groupCin input channels (gi, or
/// gi * Kh row-stacked): the plan's TILE_CIN where it divides, else the largest common divisor.
/// The compiler (weights), the firmware (registers) and the model use this same rule.
inline uint32_t hasDwGroupTileCin(uint32_t tileCin, uint32_t groupCin) {
  return std::gcd(tileCin, groupCin);
}

/// Depthwise channel groups (PLAN_has_tiling_search_v2.md §9.2.3). L is the depthwise layer in
/// its dense block-diagonal form (cin = cout = C, unpadded input + PAD_T / PAD_L). It runs as
/// ceil(C / g) dense convolutions; group i covers channels [i*g, i*g + g_i) with the g_i x g_i
/// diagonal block of the weights, and reads / writes the contiguous [g_i][H][W] slices of the
/// CHW tensors. T is the tiling of a full group (T.cout_t = g, no PAD_TAIL); a narrower last
/// group uses TILE_COUT g_i and hasDwGroupTileCin. rowstack: every group is row-stacked (padB /
/// padR as for hasRowStackLayer; the caller checked that L is eligible, which does not depend on
/// the channel count). The cycles include (groups - 1) x hasInstrCycles(lut).
inline HasCostResult hasPredictDwGroups(const HasCostLayer &L, uint32_t padB, uint32_t padR,
                                        bool rowstack, uint32_t g, const HasCostTiling &T,
                                        const HasStallProfile &P, bool lut,
                                        const HasSearchOptions *optPtr = nullptr) {
  HasCostResult r;
  for (uint32_t c0 = 0; c0 < L.cin; c0 += g) {
    const uint32_t gi = std::min(g, L.cin - c0);
    HasCostLayer S = L;
    S.cin = S.cout = gi;
    if (rowstack) {
      HasCostLayer R;
      hasRowStackLayer(S, padB, padR, R);
      S = R;
    }
    HasCostTiling Ti = T;
    Ti.cout_t = gi;
    Ti.cin_t = hasDwGroupTileCin(T.cin_t, S.cin);
    Ti.pad_tail = false;
    const HasCostResult ri = (optPtr && optPtr->cpuDirect)
                                 ? hasPredictCyclesCd(S, Ti, *optPtr)
                                 : hasPredictCycles(S, Ti, P);
    r.cycles += ri.cycles + (c0 ? hasInstrCycles(lut) : 0.0);
    r.core += ri.core;
    r.steps += ri.steps;
    r.tiles += ri.tiles;
    r.readBytes += ri.readBytes;
  }
  return r;
}

/// Pointwise packing (PLAN_has_tiling_search_v2.md §9.2.2). A 1x1 / stride-1 / unpadded conv over
/// N = H*W positions with r * Cout <= 32 equals the one-row 1x1 conv over N / r positions with
/// r * Cin input and r * Cout output channels and the weights W'[r*o + a][r*c + b] = W[o][c] if
/// a == b, else 0. Both tensors are byte-identical to the original CHW tensors:
///   X'[r*c + a][q] = X[c][a*N/r + q],   O'[r*o + a][q] = O[o][a*N/r + q].
/// Returns false when the layer is not eligible.
inline bool hasPackPointwiseLayer(const HasCostLayer &L, uint32_t r, HasCostLayer &R) {
  if (L.kh != 1 || L.kw != 1 || L.s != 1 || L.pad_t || L.pad_l || r < 2) return false;
  const uint64_t n = uint64_t(L.oh) * L.ow;
  if (uint64_t(L.ih) * L.iw != n || n % r || uint64_t(r) * L.cout > 32 || n / r < 1) return false;
  R = HasCostLayer{};
  R.cin = L.cin * r; R.ih = 1; R.iw = uint32_t(n / r);
  R.cout = L.cout * r; R.oh = 1; R.ow = uint32_t(n / r);
  return true;
}

/// Exhaustive search (PLAN_has_tiling_search_v2.md §1.6). cout_t is fixed by the caller
/// (min(32, Cout)); forcedTileCin > 0 caps TILE_CIN; useYUsed = false keeps Y_USED = 0.
/// Returns false when no candidate is legal. Ties: fewer read bytes, then fewer tiles.
inline bool hasSearchTiles(const HasCostLayer &L, uint32_t coutT, uint32_t forcedTileCin,
                           bool useYUsed, const HasSearchOptions &O, HasCostTiling &best,
                           HasCostResult &bestR) {
  using namespace hascost;
  const bool flat = L.oh == 1 && L.kh == 1 && L.kw == 1 && L.s == 1;
  // TILE_CIN: the 4 largest divisors whose weight block fits SRAM-B.
  std::vector<uint32_t> cins;
  for (uint32_t d = L.cin; d >= 1; --d)
    if (L.cin % d == 0 && uint64_t(coutT) * d * L.kh * L.kw <= O.sram.bBytes &&
        (forcedTileCin == 0 || d <= forcedTileCin)) {
      cins.push_back(d);
      if (cins.size() == 4) break;
    }
  // Y_USED: 0 (gcd rule), the usual values, and the divisors of the width in [8, 32].
  std::vector<uint32_t> ys = {0};
  if (useYUsed) {
    if (flat) ys.push_back(32);
    else {
      // A row-stacked layer with stride >= 2 (§16.2) longer than one SRAM-C row is one row of up to
      // ~10^5 positions: contexts of 24 to 32 positions only, and no narrow widths (§16.6, compile time).
      const bool longRow = L.oh == 1 && L.kh == 1 && L.s >= 2 && L.ow > O.sram.cBytes / 128;
      for (uint32_t y : {16u, 20u, 24u, 31u, 32u}) if (!longRow || y >= 24) ys.push_back(y);
      if (longRow) { ys.push_back(28); ys.push_back(30); }
      for (uint32_t d = longRow ? 24 : 8; d <= 32; ++d) if (L.ow % d == 0) ys.push_back(d);
      std::sort(ys.begin(), ys.end());
      ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    }
  }
  std::vector<bool> taus = {false};
  if (O.padTail || (O.padTailStride2 && L.s >= 2)) taus.push_back(true);
  bool found = false;
  double bestJ = 0;
  for (bool tau : taus)
  for (uint32_t ct : cins) {
    for (uint32_t y : ys) {
      const uint32_t ystep = y ? y : 32;
      std::vector<uint32_t> ws;
      if (flat) {
        const uint32_t wmax = uint32_t(std::min<uint64_t>(L.ow, O.sram.cBytes / 128));   // SRAM-C: 4 x 32 x w
        for (uint32_t w = 32; w <= wmax; w += 32) ws.push_back(w);
        ws.push_back(wmax);                    // the whole row (or the SRAM-C row limit)
      } else {
        const uint32_t wcap = uint32_t(std::min<uint64_t>(L.ow, O.sram.cBytes / 128));   // SRAM-C: 4 x 32 x 1 x w
        for (uint32_t w = ystep; w <= wcap; w += ystep) ws.push_back(w);
        const bool longRow = L.oh == 1 && L.kh == 1 && L.s >= 2 && L.ow > wcap;   // §16.6
        for (uint32_t d = 1; !longRow && d <= std::min<uint32_t>(L.ow, 64); ++d) if (L.ow % d == 0) ws.push_back(d);
        if (L.ow <= wcap) ws.push_back(L.ow);
      }
      std::sort(ws.begin(), ws.end());
      ws.erase(std::unique(ws.begin(), ws.end()), ws.end());
      for (uint32_t w : ws) {
        const uint32_t wc = tau ? uint32_t(ceilDiv(w, ystep) * ystep) : w;   // computed width
        // Largest legal TILE_H for this width, then the balanced splits just below it.
        uint32_t hmax = 0;
        for (uint32_t h = L.oh; h >= 1; --h) {
          const uint64_t aH = uint64_t(h - 1) * L.s + L.kh, aW = uint64_t(wc - 1) * L.s + L.kw;
          if (uint64_t(ct) * aH * aW <= O.sram.aBytes && uint64_t(coutT) * h * wc * 4 <= O.sram.cBytes &&
              (!O.cpuDirect || hasTilePackets(coutT, h, wc, ystep) <= O.cdMaxPackets)) {
            hmax = h;
            break;
          }
        }
        if (!hmax) continue;
        const uint32_t n0 = uint32_t(ceilDiv(L.oh, hmax));
        std::vector<uint32_t> hs = {hmax};
        for (uint32_t k = n0; k < n0 + 3; ++k) hs.push_back(uint32_t(ceilDiv(L.oh, k)));
        std::sort(hs.begin(), hs.end());
        hs.erase(std::unique(hs.begin(), hs.end()), hs.end());
        for (uint32_t h : hs) {
          const HasCostTiling T{coutT, ct, h, w, y, tau};
          if (O.cpuDirect ? !hasTilingLegalCd(L, T, O.sram, O.cdMaxPackets)
                          : !hasTilingLegal(L, T, O.sram))
            continue;
          const HasCostResult r = O.cpuDirect ? hasPredictCyclesCd(L, T, O)
                                              : hasPredictCycles(L, T, O.prof);
          const double J = hasObjective(r, O);
          const bool better = !found || J < bestJ ||
                              (J == bestJ && (r.readBytes < bestR.readBytes ||
                                              (r.readBytes == bestR.readBytes && r.tiles < bestR.tiles)));
          if (better) { best = T; bestR = r; bestJ = J; found = true; }
        }
      }
    }
  }
  return found;
}

/// Depthwise group sizes the search tries (PLAN_has_tiling_search_v2.md §9.7): 32 and the
/// balanced splits ceil(C / n) for the 3 smallest group counts n, kept in [8, 32] and < C.
inline std::vector<uint32_t> hasDwGroupSizes(uint32_t C) {
  std::vector<uint32_t> gs;
  const uint32_t n0 = uint32_t(hascost::ceilDiv(C, 32));
  for (uint32_t n = n0; n < n0 + 3; ++n) gs.push_back(uint32_t(hascost::ceilDiv(C, n)));
  gs.push_back(32);
  std::vector<uint32_t> out;
  for (uint32_t g : gs)
    if (g >= 8 && g <= 32 && g < C && std::find(out.begin(), out.end(), g) == out.end())
      out.push_back(g);
  return out;
}

/// Best channel grouping of a depthwise layer for one layout (rowstack or CHW), over the group
/// sizes of hasDwGroupSizes. L: dense block-diagonal form; for rowstack the caller checked
/// hasRowStackLayer(L, padB, padR, .). The objective is hasObjective of the total over all groups
/// (PAD_TAIL is not used: O.padTail is ignored). Returns false when no group size has a plan.
inline bool hasSearchDwGroups(const HasCostLayer &L, uint32_t padB, uint32_t padR, bool rowstack,
                              bool useYUsed, const HasSearchOptions &O, bool lut, uint32_t &bestG,
                              HasCostTiling &best, HasCostResult &bestR) {
  HasSearchOptions o = O;
  o.padTail = false;
  bool found = false;
  double bestJ = 0;
  for (uint32_t g : hasDwGroupSizes(L.cin)) {
    HasCostLayer S = L;
    S.cin = S.cout = g;
    if (rowstack) {
      HasCostLayer R;
      if (!hasRowStackLayer(S, padB, padR, R)) return false;
      S = R;
    }
    HasCostTiling T;
    HasCostResult r1;
    if (!hasSearchTiles(S, g, 0, useYUsed, o, T, r1)) continue;
    const HasCostResult r = hasPredictDwGroups(L, padB, padR, rowstack, g, T, o.prof, lut, &o);
    const double J = hasObjective(r, o);
    if (!found || J < bestJ) { bestG = g; best = T; bestR = r; bestJ = J; found = true; }
  }
  return found;
}

} // namespace npu_mlir
