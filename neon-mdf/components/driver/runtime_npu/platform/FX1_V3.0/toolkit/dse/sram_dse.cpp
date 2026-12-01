// sram_dse.cpp (v2) -- exact SRAM A / B / C design-space search for HasNpuTop, CNN AND transformer
// workloads (PLAN_sram_dse_v2_transformer.md; v1 = PLAN_sram_dse.md §2-§3).
// Build: make -C neon_studio/device/VP_FX1_V2.0/toolkit/dse   (includes ../mlir/tiling/HasCostModel.h)
//
//   min_{A,B,C}  sum_n w_n * sum_{l in net n} mult_l * T_l(A, B, C) / rho_n     s.t.  2 (A + B + C) <= S
//
// Layer kinds (one row each in layers.txt, see readLayers):
//   conv   HAS_CONV2D (v1): T = first Pareto tiling that fits, + per-instruction constant (+ LUT load)
//   fc     MatMul [M][K] x [K][N]. Two backends:
//            HAS    the flat 1x1 layer cin K, M positions, cout N (ComputeTileSizesPass::planHasAnchor),
//                   tilings incl. PAD_TAIL (--pad-tail)
//            native GEMM_FUSED path, ceil(M/32) ceil(N/32) jobs of (c0 + c1 K) cycles (VP-measured,
//                   SRAM-independent); legal while 32 ceil32(K) <= 2A and <= 2B (computeGemmTiles)
//          --fc-route rule: the compiler today: HAS iff 32 ceil32(K) > B (hasNeedsCinSplit), else native
//                     has:  every FC on HAS (proposed compiler policy, PLAN v2 §5)
//                     best: the faster legal backend (bound for any routing policy)
//   attn   HAS_ATTN (FUSED_ATTN 0x13): measured cycles (VP estimate, SRAM-independent), legal while
//          A >= 32 max(D, L) and B >= 32 max(D, L) (has_npu_top.h core_dot: >= 32 positions, 32 x cin weights)
//   const  GVU / CPU fragments (LayerNorm, Add, Softmax outside attention, QuickGELU, ...): measured
//          cycles, SRAM-independent (GVU scratchpad is a separate SRAM)
//
// Exactness. T_l is piecewise constant in A, B, C. It is non-increasing in A and C for every kind and
// policy, and in B for conv / attn / fc under has|best. Under rule, an FC switches HAS -> native at
// B = 32 ceil32(K): not monotone in B. Every T_l is constant on each interval [p_i, p_{i+1}) of the
// sorted B candidate set  Bc = {b(x) of Pareto tilings} U {32 ceil32(K) of fc} U {32 max(D, L) of attn};
// the left end p_i leaves the most budget to A, and J is non-increasing in A. Hence exhaustive search over
// Bc x Cc with A = S/2 - B - C is exact for every policy (v1 Theorems 1-2, with the routing points added).
//
// Usage: sram_dse layers.txt [--budget-kb 512] [--rowstack 0|1] [--weights yolov8m=1,clip=1]
//          [--normalize 0|1] [--top 10] [--sweep 256,384,448,512,576,640,768,1024] [--eval A,B,C]
//          [--dump-layers best|current|A,B,C] [--grain-a 32] [--grain-b 32] [--grain-c 128] [--csv out.csv]
//          [--eps 0.002] [--match-ref 1] [--fc-route rule|has|best] [--pad-tail none|fc|all]
//          [--native-c0 47614] [--native-c1 21.58] [--dump-pareto-csv fronts.csv] [--pareto-only 0|1]
#include "HasCostModel.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace npu_mlir;

enum Kind { kConv, kFc, kAttn, kConst };
enum Route { kRule, kHas, kBest };
enum PadTail { kPtNone, kPtFc, kPtAll };

struct LayerIn {
  std::string net; int frag = 0; Kind kind = kConv; double mult = 1;
  HasCostLayer L; uint32_t pb = 0, pr = 0; uint64_t macs = 0; bool act = false;   // conv; fc: L = flat layer
  uint32_t M = 0, K = 0, N = 0;                                                   // fc
  uint32_t heads = 0, nq = 0, len = 0, dim = 0;                                   // attn
  double cyc = 0;                                                                 // attn / const (measured)
};
struct Cand { uint32_t a, b, c; double cyc; HasCostTiling T; bool rs; };

static constexpr double kLayerConst = -1260.6;   // calib.json c_layer (per HAS instruction, SRAM-independent)
static constexpr double kLutCycles = 4096.0;     // LUT load when act != 0
static double gNatC0 = 47614.0, gNatC1 = 21.58;  // native FC job = c0 + c1 K (VP_FX1_V2.0, RE-FULL/new, PLAN v2 §1.3)
static uint32_t up(uint64_t v, uint32_t g) { return uint32_t((v + g - 1) / g * g); }
static uint32_t ceil32(uint32_t v) { return (v + 31) / 32 * 32; }

static std::vector<uint32_t> divisors(uint32_t n) {
  std::vector<uint32_t> d;
  for (uint32_t i = 1; i <= n; ++i) if (n % i == 0) d.push_back(i);
  return d;
}

// Capacity-independent enumeration of the tilings of one geometry (v1 §2.2; v2 adds PAD_TAIL: edge tiles
// computed at the width rounded up to Y_USED (or 32), demands taken at the computed width, hasTilingLegal).
static void enumerate(const HasCostLayer &L, bool rs, uint32_t cap, bool padTail, std::vector<Cand> &out) {
  const uint32_t ct = std::min<uint32_t>(32, L.cout);
  const bool flat = L.oh == 1 && L.kh == 1 && L.kw == 1 && L.s == 1;
  std::vector<uint32_t> ys = {0};
  if (!flat) {
    for (uint32_t y : {16u, 20u, 24u, 31u, 32u}) ys.push_back(y);
    for (uint32_t d = 8; d <= 32; ++d) if (L.ow % d == 0) ys.push_back(d);
    std::sort(ys.begin(), ys.end()); ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
  }
  const uint32_t wcap = std::min<uint32_t>(L.ow, cap / (4u * ct));   // SRAM-C: 4 ct h w <= cap
  std::vector<uint32_t> hs;
  if (L.oh == 1) hs = {1};
  else { for (uint32_t n = 1; n <= L.oh; ++n) hs.push_back((L.oh + n - 1) / n);
         std::sort(hs.begin(), hs.end()); hs.erase(std::unique(hs.begin(), hs.end()), hs.end()); }
  for (uint32_t kt : divisors(L.cin)) {
    const uint64_t b = uint64_t(ct) * kt * L.kh * L.kw;
    if (b > cap) continue;
    for (uint32_t y : ys) {
      const uint32_t ystep = y ? y : 32;
      std::vector<uint32_t> ws;
      if (flat) { for (uint32_t w = 32; w <= wcap; w += 32) ws.push_back(w); ws.push_back(wcap); }
      else {
        for (uint32_t w = ystep; w <= wcap; w += ystep) ws.push_back(w);
        for (uint32_t d : divisors(L.ow)) if (d <= 64 && d <= wcap && d >= std::min<uint32_t>(L.ow, 4)) ws.push_back(d);
        if (L.ow <= wcap) ws.push_back(L.ow);
      }
      std::sort(ws.begin(), ws.end()); ws.erase(std::unique(ws.begin(), ws.end()), ws.end());
      for (uint32_t w : ws) {
        if (!w) continue;
        for (int tau = 0; tau <= (padTail ? 1 : 0); ++tau) {
          const uint32_t wc = tau ? (w + ystep - 1) / ystep * ystep : w;   // computed width
          if (tau && wc == w && w % ystep == 0 && L.ow % w == 0) continue;  // PAD_TAIL changes nothing
          for (uint32_t h : hs) {
            const uint64_t hh = std::min(h, L.oh);
            const uint64_t aH = (hh - 1) * L.s + L.kh, aW = uint64_t(wc - 1) * L.s + L.kw;
            const uint64_t a = uint64_t(kt) * aH * aW, c = 4ull * ct * hh * wc;
            if (a > cap || c > cap) continue;
            const HasCostTiling T{ct, kt, h, w, y, tau != 0};
            const double cyc = hasPredictCycles(L, T, kHasProfileTarget).cycles;
            out.push_back(Cand{up(a, 32), up(b, 32), up(c, 128), cyc, T, rs});
          }
        }
      }
    }
  }
}

static std::vector<Cand> pareto(std::vector<Cand> v) {
  std::sort(v.begin(), v.end(), [](const Cand &x, const Cand &y) {
    if (x.cyc != y.cyc) return x.cyc < y.cyc;
    return uint64_t(x.a) + x.b + x.c < uint64_t(y.a) + y.b + y.c;
  });
  std::vector<Cand> keep;
  for (const Cand &c : v) {
    bool dom = false;
    for (const Cand &k : keep) if (k.a <= c.a && k.b <= c.b && k.c <= c.c) { dom = true; break; }
    if (!dom) keep.push_back(c);
  }
  return keep;   // sorted by cycles: the first one that fits a capacity is the layer's best
}

// layers.txt rows (# comments):
//   conv (v1, 17 fields): net frag cin ih iw cout oh ow kh kw s pad_t pad_l pad_b pad_r macs act
//   @fc    net frag mult M K N act
//   @attn  net frag mult heads NQ L D cycles
//   @const net frag mult cycles label
static bool readLayers(const char *path, std::vector<LayerIn> &layers) {
  std::ifstream in(path); std::string line; int ln = 0;
  if (!in) { std::fprintf(stderr, "cannot open %s\n", path); return false; }
  while (std::getline(in, line)) {
    ++ln;
    if (line.empty() || line[0] == '#') continue;
    std::istringstream s(line); LayerIn l;
    if (line[0] == '@') {
      std::string tag; s >> tag >> l.net >> l.frag >> l.mult;
      if (tag == "@fc") {
        int act = 0; s >> l.M >> l.K >> l.N >> act; l.kind = kFc; l.act = act != 0;
        l.L.cin = l.K; l.L.ih = 1; l.L.iw = l.M; l.L.cout = l.N; l.L.oh = 1; l.L.ow = l.M;
        l.macs = uint64_t(l.M) * l.K * l.N;
      } else if (tag == "@attn") {
        s >> l.heads >> l.nq >> l.len >> l.dim >> l.cyc; l.kind = kAttn;
      } else if (tag == "@const") {
        s >> l.cyc; l.kind = kConst;
      } else { std::fprintf(stderr, "%s:%d: unknown row %s\n", path, ln, tag.c_str()); return false; }
    } else {
      uint32_t pt, pl; int act;
      s >> l.net >> l.frag >> l.L.cin >> l.L.ih >> l.L.iw >> l.L.cout >> l.L.oh >> l.L.ow >> l.L.kh >> l.L.kw >> l.L.s
        >> pt >> pl >> l.pb >> l.pr >> l.macs >> act;
      l.L.pad_t = pt; l.L.pad_l = pl; l.act = act != 0; l.kind = kConv;
    }
    if (s.fail()) { std::fprintf(stderr, "%s:%d: malformed row\n", path, ln); return false; }
    layers.push_back(l);
  }
  return true;
}

struct Net { std::string name; double w = 1; std::vector<int> layers; };
struct Eval { double cyc = -1; const Cand *pick = nullptr; bool native = false; };

int main(int argc, char **argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: %s layers.txt [options]\n", argv[0]); return 2; }
  double budgetKB = 512; bool rowstack = true, normalize = true, matchRef = false; int top = 10;
  std::string sweep, evalS, dump, weightS, csvPath, paretoCsvPath;
  bool paretoOnly = false;
  uint32_t gA = 32, gB = 32, gC = 128; double eps = 0.002;
  Route route = kRule; PadTail padTail = kPtFc;
  for (int i = 2; i + 1 < argc; i += 2) {
    std::string k = argv[i], v = argv[i + 1];
    if (k == "--budget-kb") budgetKB = std::atof(v.c_str());
    else if (k == "--rowstack") rowstack = v != "0";
    else if (k == "--normalize") normalize = v != "0";
    else if (k == "--top") top = std::atoi(v.c_str());
    else if (k == "--sweep") sweep = v;
    else if (k == "--eval") evalS = v;
    else if (k == "--dump-layers") dump = v;
    else if (k == "--weights") weightS = v;
    else if (k == "--grain-a") gA = uint32_t(std::atoi(v.c_str()));
    else if (k == "--grain-b") gB = uint32_t(std::atoi(v.c_str()));
    else if (k == "--grain-c") gC = uint32_t(std::atoi(v.c_str()));
    else if (k == "--csv") csvPath = v;
    else if (k == "--eps") eps = std::atof(v.c_str());
    else if (k == "--match-ref") matchRef = v != "0";
    else if (k == "--fc-route") route = v == "has" ? kHas : v == "best" ? kBest : kRule;
    else if (k == "--pad-tail") padTail = v == "none" ? kPtNone : v == "all" ? kPtAll : kPtFc;
    else if (k == "--native-c0") gNatC0 = std::atof(v.c_str());
    else if (k == "--native-c1") gNatC1 = std::atof(v.c_str());
    else if (k == "--dump-pareto-csv") paretoCsvPath = v;
    else if (k == "--pareto-only") paretoOnly = v != "0";
    else { std::fprintf(stderr, "unknown option %s\n", k.c_str()); return 2; }
  }
  std::vector<LayerIn> layers;
  if (!readLayers(argv[1], layers)) return 2;
  std::vector<Net> nets;
  for (size_t i = 0; i < layers.size(); ++i) {
    if (layers[i].kind == kConv && layers[i].L.cout < 8) continue;   // DFL (Cout 1): model not calibrated
    auto it = std::find_if(nets.begin(), nets.end(), [&](const Net &n) { return n.name == layers[i].net; });
    if (it == nets.end()) { nets.push_back(Net{layers[i].net, 1, {}}); it = nets.end() - 1; }
    it->layers.push_back(int(i));
  }
  if (!weightS.empty()) {
    std::istringstream s(weightS); std::string kv;
    while (std::getline(s, kv, ',')) { auto p = kv.find('='); for (Net &n : nets) if (n.name == kv.substr(0, p)) n.w = std::atof(kv.substr(p + 1).c_str()); }
  }
  const uint32_t maxCap = uint32_t(1024 * 1024 / 2);   // enumerate demands up to the largest budget swept (1 MB)
  // ---- Phase 1: Pareto fronts per unique HAS geometry (conv and fc)
  auto t0 = std::chrono::steady_clock::now();
  std::map<std::string, std::vector<Cand>> cache; std::vector<const std::vector<Cand> *> front(layers.size(), nullptr);
  std::map<std::string, std::vector<std::string>> geomLayers;   // geometry -> "<net>_f<frag>" (--dump-pareto-csv)
  size_t nCand = 0;
  for (const Net &n : nets) for (int i : n.layers) {
    const LayerIn &l = layers[i];
    if (l.kind != kConv && l.kind != kFc) continue;
    const bool pt = padTail == kPtAll || (padTail == kPtFc && l.kind == kFc);
    const bool rs = rowstack && l.kind == kConv;
    char key[256]; std::snprintf(key, sizeof key, "%u %u %u %u %u %u %u %u %u %u %u %u %u %d %d", l.L.cin, l.L.ih, l.L.iw, l.L.cout,
                                 l.L.oh, l.L.ow, l.L.kh, l.L.kw, l.L.s, l.L.pad_t, l.L.pad_l, l.pb, l.pr, int(rs), int(pt));
    auto it = cache.find(key);
    if (it == cache.end()) {
      std::vector<Cand> v;
      enumerate(l.L, false, maxCap, pt, v);
      HasCostLayer R;
      if (rs && !(l.L.oh == 1 && l.L.kh == 1) && hasRowStackLayer(l.L, l.pb, l.pr, R)) enumerate(R, true, maxCap, pt, v);
      nCand += v.size();
      it = cache.emplace(key, pareto(std::move(v))).first;
    }
    front[i] = &it->second;
    geomLayers[key].push_back(n.name + "_f" + std::to_string(l.frag));
  }
  size_t nPareto = 0; for (auto &kv : cache) nPareto += kv.second.size();
  const double t1 = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("phase 1: %zu unique HAS geometries, %zu tilings enumerated, %zu on the Pareto fronts (%.1f s), rowstack %d, "
              "fc-route %s, pad-tail %s\n", cache.size(), nCand, nPareto, t1, int(rowstack),
              route == kRule ? "rule" : route == kHas ? "has" : "best", padTail == kPtNone ? "none" : padTail == kPtAll ? "all" : "fc");

  // Pareto fronts for visualize_pareto.py / run_pareto_gui.py. Columns as v1 (`ct` = cin_t, `kt` = cout_t: the
  // readers map them so), plus pad_tail at the end (FC geometries; 0 for every conv row under --pad-tail fc).
  if (!paretoCsvPath.empty()) {
    FILE *fp = std::fopen(paretoCsvPath.c_str(), "w");
    if (fp) {
      std::fprintf(fp, "geom_id,desc,layers_count,layer_examples,cin,ih,iw,cout,oh,ow,kh,kw,stride,pad_t,pad_l,pad_b,pad_r,rowstack,cand_idx,a_bytes,b_bytes,c_bytes,total_sram_kb,cyc,ct,kt,ht,wt,y,rs_used,pad_tail\n");
      int geomId = 0;
      for (const auto &kv : cache) {
        uint32_t cin, ih, iw, cout, oh, ow, kh, kw, s, pt, pl, pb, pr;
        int rs, ptk;
        std::sscanf(kv.first.c_str(), "%u %u %u %u %u %u %u %u %u %u %u %u %u %d %d",
                    &cin, &ih, &iw, &cout, &oh, &ow, &kh, &kw, &s, &pt, &pl, &pb, &pr, &rs, &ptk);
        char desc[128];
        std::snprintf(desc, sizeof desc, "%ux%ux%u->%ux%ux%u_k%us%u", cin, ih, iw, cout, oh, ow, kh, s);
        const auto &lyrs = geomLayers[kv.first];
        std::string ex;
        for (size_t li = 0; li < lyrs.size() && li < 3; ++li) { if (li > 0) ex += ";"; ex += lyrs[li]; }
        for (size_t cidx = 0; cidx < kv.second.size(); ++cidx) {
          const Cand &c = kv.second[cidx];
          const double total_kb = 2.0 * (c.a + c.b + c.c) / 1024.0;
          std::fprintf(fp, "%d,\"%s\",%zu,\"%s\",%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%zu,%u,%u,%u,%.2f,%.0f,%u,%u,%u,%u,%u,%d,%d\n",
                       geomId, desc, lyrs.size(), ex.c_str(), cin, ih, iw, cout, oh, ow, kh, kw, s, pt, pl, pb, pr, rs,
                       cidx, c.a, c.b, c.c, total_kb, c.cyc, c.T.cin_t, c.T.cout_t, c.T.h_t, c.T.w_t, c.T.y_used, c.rs ? 1 : 0,
                       c.T.pad_tail ? 1 : 0);
        }
        geomId++;
      }
      std::fclose(fp);
      std::printf("Dumped %zu Pareto points across %d geometries to %s\n", nPareto, geomId, paretoCsvPath.c_str());
    }
    if (paretoOnly) return 0;
  }

  // ---- evaluation of one layer at (A, B, C): cycles of ONE instance (mult applied by the caller), -1 = illegal
  auto hasFit = [&](int i, uint32_t A, uint32_t B, uint32_t C, Eval &e) {
    for (const Cand &c : *front[i]) if (c.a <= A && c.b <= B && c.c <= C) {
      e.cyc = c.cyc + kLayerConst + (layers[i].act ? kLutCycles : 0); e.pick = &c; return; }
  };
  auto layerEval = [&](int i, uint32_t A, uint32_t B, uint32_t C) -> Eval {
    const LayerIn &l = layers[i];
    Eval e;
    switch (l.kind) {
    case kConst: e.cyc = l.cyc; break;
    case kAttn: {
      const uint64_t need = 32ull * std::max(l.len, l.dim);
      if (A >= need && B >= need) e.cyc = l.cyc;
      break;
    }
    case kConv: hasFit(i, A, B, C, e); break;
    case kFc: {
      const uint64_t wk = 32ull * ceil32(l.K);
      Eval h; hasFit(i, A, B, C, h);
      Eval n;
      if (wk <= 2ull * A && wk <= 2ull * B) {
        n.cyc = double((l.M + 31) / 32) * double((l.N + 31) / 32) * (gNatC0 + gNatC1 * double(l.K)); n.native = true; }
      if (route == kHas) e = h;
      else if (route == kRule) e = wk > B ? h : n;
      else e = (h.cyc >= 0 && (n.cyc < 0 || h.cyc <= n.cyc)) ? h : n;
      break;
    }
    }
    return e;
  };
  auto netCycles = [&](const Net &n, uint32_t A, uint32_t B, uint32_t C) -> double {
    double s = 0;
    for (int i : n.layers) { const Eval e = layerEval(i, A, B, C); if (e.cyc < 0) return -1; s += layers[i].mult * e.cyc; }
    return s;
  };
  const uint32_t A0 = 80896, B0 = 82944, C0 = 98304;   // the built instance (TILING_GUIDE.md §3)
  std::vector<double> ref(nets.size());
  for (size_t k = 0; k < nets.size(); ++k) {
    ref[k] = netCycles(nets[k], A0, B0, C0);
    if (ref[k] <= 0) { std::fprintf(stderr, "network %s has an illegal layer at the built instance\n", nets[k].name.c_str()); return 1; }
  }
  auto objective = [&](uint32_t A, uint32_t B, uint32_t C, std::vector<double> *per) -> double {
    double J = 0;
    for (size_t k = 0; k < nets.size(); ++k) {
      const double c = netCycles(nets[k], A, B, C); if (c < 0) return -1;
      if (per) per->push_back(c);
      J += nets[k].w * (normalize ? c / ref[k] : c);
    }
    return J;
  };
  // jump points of B and C (rounded up to the macro grain), plus the routing / legality points of B (header)
  std::vector<uint32_t> Bs, Cs;
  for (auto &kv : cache) for (const Cand &c : kv.second) { Bs.push_back(up(c.b, gB)); Cs.push_back(up(c.c, gC)); }
  for (const Net &n : nets) for (int i : n.layers) {
    const LayerIn &l = layers[i];
    if (l.kind == kFc) Bs.push_back(up(32ull * ceil32(l.K), gB));
    if (l.kind == kAttn) Bs.push_back(up(32ull * std::max(l.len, l.dim), gB));
  }
  if (Cs.empty()) Cs.push_back(gC);
  std::sort(Bs.begin(), Bs.end()); Bs.erase(std::unique(Bs.begin(), Bs.end()), Bs.end());
  std::sort(Cs.begin(), Cs.end()); Cs.erase(std::unique(Cs.begin(), Cs.end()), Cs.end());
  std::printf("jump points: |B| = %zu, |C| = %zu\n", Bs.size(), Cs.size());

  auto report = [&](const char *tag, uint32_t A, uint32_t B, uint32_t C) {
    std::vector<double> per; const double J = objective(A, B, C, &per);
    std::printf("%-26s A %6u B %6u C %6u (KB/buffer %6.2f %6.2f %6.2f, total %6.1f KB) J %.4f",
                tag, A, B, C, A / 1024.0, B / 1024.0, C / 1024.0, 2.0 * (A + B + C) / 1024, J);
    for (size_t k = 0; k < per.size(); ++k) {
      int nh = 0, nn = 0;
      for (int i : nets[k].layers) if (layers[i].kind == kFc) { (layerEval(i, A, B, C).native ? nn : nh)++; }
      std::printf(" | %s %.3f M (%+.2f %%)", nets[k].name.c_str(), per[k] / 1e6, (per[k] / ref[k] - 1) * 100);
      if (nh + nn) std::printf(" fc has/native %d/%d", nh, nn);
    }
    std::printf("\n");
  };
  FILE *csv = csvPath.empty() ? nullptr : std::fopen(csvPath.c_str(), "w");
  if (csv) { std::fprintf(csv, "budget_kb,A_bytes,B_bytes,C_bytes,J"); for (const Net &n : nets) std::fprintf(csv, ",%s_cycles", n.name.c_str()); std::fprintf(csv, "\n"); }
  auto search = [&](double kb, bool print, uint32_t &bA, uint32_t &bB, uint32_t &bC) -> double {
    const uint64_t half = uint64_t(kb * 1024 / 2);
    struct R { double J; uint32_t A, B, C; };
    std::vector<R> best;
    for (uint32_t B : Bs) for (uint32_t C : Cs) {
      if (uint64_t(B) + C >= half) continue;
      const uint32_t A = uint32_t((half - B - C) / gA * gA);   // all remaining budget to SRAM-A (Theorem 1)
      std::vector<double> per;
      const double J = objective(A, B, C, csv ? &per : nullptr);
      if (J < 0) continue;
      best.push_back(R{J, A, B, C});
      if (csv) { std::fprintf(csv, "%.0f,%u,%u,%u,%.6f", kb, A, B, C, J); for (double c : per) std::fprintf(csv, ",%.0f", c); std::fprintf(csv, "\n"); }
    }
    std::sort(best.begin(), best.end(), [](const R &x, const R &y) { return x.J < y.J || (x.J == y.J && x.C + x.B < y.C + y.B); });
    if (best.empty()) return -1;
    bA = best[0].A; bB = best[0].B; bC = best[0].C;
    if (print) {
      for (int k = 0; k < top && k < int(best.size()); ++k) { char t[32]; std::snprintf(t, sizeof t, "#%d", k + 1); report(t, best[k].A, best[k].B, best[k].C); }
      uint32_t aLo = ~0u, aHi = 0, bLo = ~0u, bHi = 0, cLo = ~0u, cHi = 0; size_t n = 0;
      for (const R &r : best) if (r.J <= best[0].J * (1 + eps)) { ++n;
        aLo = std::min(aLo, r.A); aHi = std::max(aHi, r.A); bLo = std::min(bLo, r.B); bHi = std::max(bHi, r.B); cLo = std::min(cLo, r.C); cHi = std::max(cHi, r.C); }
      std::printf("robust region (J <= best x (1 + %.4f)): %zu configurations, A %.1f..%.1f KB, B %.1f..%.1f KB, C %.1f..%.1f KB\n",
                  eps, n, aLo / 1024.0, aHi / 1024.0, bLo / 1024.0, bHi / 1024.0, cLo / 1024.0, cHi / 1024.0);
    }
    return best[0].J;
  };
  std::printf("\n== reference configurations\n");
  report("built instance 79/81/96", A0, B0, C0);
  std::printf("\n== best under %.0f KB (normalize %d)\n", budgetKB, int(normalize));
  uint32_t A = A0, B = B0, C = C0; const auto t2 = std::chrono::steady_clock::now();
  search(budgetKB, true, A, B, C);
  std::printf("phase 2: %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t2).count());
  if (!sweep.empty()) {
    std::printf("\n== budget sweep\n");
    std::istringstream s(sweep); std::string v;
    while (std::getline(s, v, ',')) { uint32_t a, b, c; if (search(std::atof(v.c_str()), false, a, b, c) >= 0) { char t[32]; std::snprintf(t, sizeof t, "best @ %s KB", v.c_str()); report(t, a, b, c); } }
  }
  if (!evalS.empty()) {
    std::istringstream s(evalS); std::string one;   // several A,B,C triples separated by ';'
    while (std::getline(s, one, ';')) { uint32_t a, b, c; if (std::sscanf(one.c_str(), "%u,%u,%u", &a, &b, &c) == 3) report("eval", a, b, c); }
  }
  if (matchRef) {
    const double Jref = objective(A0, B0, C0, nullptr);
    for (double kb = 128; kb <= 1024; kb += 8) {
      uint32_t a, b, c;
      const double J = search(kb, false, a, b, c);
      if (J >= 0 && J <= Jref) { char t[48]; std::snprintf(t, sizeof t, "smallest matching @ %.0f KB", kb); std::printf("\n== area mode\n"); report(t, a, b, c); break; }
    }
  }
  if (csv) std::fclose(csv);
  if (!dump.empty()) {
    uint32_t dA = A, dB = B, dC = C;   // best: the optimum of --budget-kb; current: the built instance; or A,B,C
    if (dump == "current") { dA = A0; dB = B0; dC = C0; }
    else if (dump != "best" && std::sscanf(dump.c_str(), "%u,%u,%u", &dA, &dB, &dC) != 3) {
      std::fprintf(stderr, "--dump-layers: best, current or A,B,C\n"); return 2; }
    std::printf("\n== per-layer plans at A %u B %u C %u\n", dA, dB, dC);
    for (const Net &n : nets) for (int i : n.layers) {
      const LayerIn &l = layers[i];
      const Eval e = layerEval(i, dA, dB, dC), e0 = layerEval(i, A0, B0, C0);
      const double rel = e0.cyc > 0 ? (e.cyc / e0.cyc - 1) * 100 : 0;
      if (l.kind == kConst || l.kind == kAttn) {
        std::printf("%s %3d %-5s x%-3g %9.0f (built %9.0f)\n", n.name.c_str(), l.frag, l.kind == kAttn ? "ATTN" : "CONST", l.mult, e.cyc, e0.cyc);
        continue;
      }
      const char *how = e.native ? "NATIVE" : e.pick && e.pick->rs ? "RS" : e.pick && e.pick->T.pad_tail ? "2D+PT" : "2D";
      std::printf("%s %3d %-4s x%-3g %4ux%4ux%5u->%4ux%4ux%5u k%u s%u | %-6s", n.name.c_str(), l.frag, l.kind == kFc ? "FC" : "CONV",
                  l.mult, l.L.cin, l.L.ih, l.L.iw, l.L.cout, l.L.oh, l.L.ow, l.L.kh, l.L.s, how);
      if (e.pick) std::printf(" cin_t %4u h %3u w %4u y %2u | a %6u b %6u c %6u", e.pick->T.cin_t, e.pick->T.h_t, e.pick->T.w_t,
                              e.pick->T.y_used, e.pick->a, e.pick->b, e.pick->c);
      std::printf(" | %9.0f (built %9.0f %+5.1f %%)\n", e.cyc, e0.cyc, rel);
    }
  }
  return 0;
}
