// PostProcYolov8.cpp -- Integrated from Q1. Integer only (CVA6 rv32imc: no FPU); every table comes from the PPB.
#include "PostProcYolov8.h"

#include <cstring>

#ifdef NEON_NPU_MMIO_EXTERN
extern "C" uint8_t *cd_host_ptr(uint32_t addr);
#else
static inline uint8_t *cd_host_ptr(uint32_t addr) { return reinterpret_cast<uint8_t *>(uintptr_t(addr)); }
#endif

#if defined(__riscv)
extern "C" {
#include "uart.h"
}
static inline void pp_fence() { __asm__ volatile("fence iorw, iorw" ::: "memory"); }
static inline uint32_t pp_cycles() { return fx1_cycles(); }
#else
static inline void pp_fence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static inline uint32_t pp_cycles() { return 0u; }
#endif

namespace {

constexpr uint32_t kMagicPpb = 0x38595050u, kMagicOut = 0x31445050u, kVersion = 1u;
constexpr uint32_t kAnchors = 8400u, kViewW = 80u, kViewRows = 105u, kWinRows = 27u, kWinCols = 20u;
constexpr uint32_t kMaxDet = 300u, kOutHdr = 32u, kRec = 20u;
constexpr int32_t kQNone = 128;

struct Cand {
  uint16_t a;
  uint8_t k;
  int8_t q;
  int16_t x1, y1, x2, y2;
};

struct Params {
  int32_t q_min;
  uint32_t k_cap, max_det, nms_n, nms_d, stride_c, stride_a, vpr, lpt;
  int32_t m_x, m_y, p_x, p_y, w_lim, h_lim;
  uint16_t exp16[32];
};

Cand g_cand[PP_K_CAP_MAX];
uint16_t g_order[PP_K_CAP_MAX];
uint16_t g_cnt[2][256];
uint32_t g_alive[(PP_K_CAP_MAX + 31u) / 32u], g_keep[(PP_K_CAP_MAX + 31u) / 32u];

inline uint32_t rd32(const uint8_t *p, uint32_t off) { return *reinterpret_cast<const uint32_t *>(p + off); }
inline bool bit(const uint32_t *m, uint32_t i) { return (m[i >> 5] >> (i & 31u)) & 1u; }
inline void clr(uint32_t *m, uint32_t i) { m[i >> 5] &= ~(1u << (i & 31u)); }
inline void set(uint32_t *m, uint32_t i) { m[i >> 5] |= 1u << (i & 31u); }
inline int32_t mx(int32_t a, int32_t b) { return a > b ? a : b; }
inline int32_t mn(int32_t a, int32_t b) { return a < b ? a : b; }

int load_params(const uint8_t *ppb, Params &p) {
  const uint32_t w0 = rd32(ppb, 0), w1 = rd32(ppb, 4);
  if (w0 != kMagicPpb || (w1 & 0xFFFFu) != kVersion) return -101;
  const uint32_t w52 = rd32(ppb, 52), w56 = rd32(ppb, 56);
  p.vpr = w52 & 0xFFFFu;
  p.lpt = w52 >> 16;
  if ((w56 & 0xFFFFu) != kViewW || (w56 >> 16) != kViewRows || p.lpt == 0u || (p.lpt & 3u) || p.lpt > 32u ||
      (kWinCols - 1u) / p.lpt >= p.vpr || p.vpr > 3u)
    return -102;
  const uint32_t w12 = rd32(ppb, 12), w16 = rd32(ppb, 16);
  p.k_cap = w12 & 0xFFFFu;
  p.max_det = w12 >> 16;
  if (p.k_cap == 0u || p.k_cap > PP_K_CAP_MAX || p.max_det == 0u || p.max_det > kMaxDet) return -103;
  p.nms_n = w16 & 0xFFFFu;
  p.nms_d = w16 >> 16;
  p.q_min = int32_t(rd32(ppb, 8));
  if (p.nms_n == 0u || p.nms_d == 0u || p.q_min < -128 || p.q_min > kQNone) return -104;
  p.stride_c = rd32(ppb, 20);
  p.stride_a = rd32(ppb, 24);
  p.m_x = int32_t(rd32(ppb, 28));
  p.m_y = int32_t(rd32(ppb, 32));
  p.p_x = int32_t(rd32(ppb, 36));
  p.p_y = int32_t(rd32(ppb, 40));
  p.w_lim = int32_t(rd32(ppb, 44));
  p.h_lim = int32_t(rd32(ppb, 48));
  for (uint32_t i = 0; i < 16u; ++i) {
    const uint32_t w = rd32(ppb, 64u + 4u * i);
    p.exp16[2u * i] = uint16_t(w);
    p.exp16[2u * i + 1u] = uint16_t(w >> 16);
  }
  return 0;
}

uint32_t hit_mask(const uint8_t *sum, const Params &p, uint32_t R) {
  uint32_t m = 0u;
  for (uint32_t U = 0; U < kWinCols; U += 4u) {
    const uint32_t o0 = ((0u * kWinRows + R) * p.vpr + U / p.lpt) * 32u + U % p.lpt;
    const uint32_t o1 = ((1u * kWinRows + R) * p.vpr + U / p.lpt) * 32u + U % p.lpt;
    const uint32_t w0 = rd32(sum, o0), w1 = rd32(sum, o1);
    for (uint32_t l = 0; l < 4u; ++l) {
      const int32_t s0 = int8_t(w0 >> (8u * l)), s1 = int8_t(w1 >> (8u * l));
      if (mx(s0, s1) >= p.q_min) m |= 1u << (U + l);
    }
  }
  return m;
}

inline int16_t to_q4(int32_t g, uint32_t lam) { return int16_t((g * int32_t(1u << lam) + 8) >> 4); }

void box(const uint8_t *reg, const Params &p, Cand &c) {
  uint32_t E[4];
  const uint32_t a = c.a;
  for (uint32_t side = 0; side < 4u; ++side) {
    int32_t x[16], m = -128;
    for (uint32_t b = 0; b < 16u; ++b) {
      x[b] = int8_t(reg[(side * 16u + b) * p.stride_c + a * p.stride_a]);
      m = mx(m, x[b]);
    }
    uint32_t D = 0u, N = 0u;
    for (uint32_t b = 0; b < 16u; ++b) {
      const uint32_t d = uint32_t(m - x[b]);
      const uint32_t e = p.exp16[d < 31u ? d : 31u];
      D += e;
      N += b * e;
    }
    E[side] = (256u * N + D / 2u) / D;
  }
  const uint32_t r = a / kViewW, u = a % kViewW;
  uint32_t i, j, lam;
  if (r < 80u) { i = r; j = u; lam = 3u; }
  else if (r < 100u) { const uint32_t h = u >= 40u; i = 2u * (r - 80u) + h; j = u - 40u * h; lam = 4u; }
  else { i = 4u * (r - 100u) + u / 20u; j = u % 20u; lam = 5u; }
  const int32_t gx = int32_t(256u * j + 128u), gy = int32_t(256u * i + 128u);
  c.x1 = to_q4(gx - int32_t(E[0]), lam);
  c.y1 = to_q4(gy - int32_t(E[1]), lam);
  c.x2 = to_q4(gx + int32_t(E[2]), lam);
  c.y2 = to_q4(gy + int32_t(E[3]), lam);
}

inline uint32_t area(const Cand &c) {
  return uint32_t(mx(0, c.x2 - c.x1)) * uint32_t(mx(0, c.y2 - c.y1));
}

uint32_t nms(uint32_t lo, uint32_t hi, const Params &p, uint32_t *ev) {
  uint32_t kept = 0u;
  const uint64_t nd = uint64_t(p.nms_n) + p.nms_d;
  for (uint32_t t = lo; t < hi; ++t) {
    if (!bit(g_alive, t)) continue;
    set(g_keep, t);
    ++kept;
    const Cand &bt = g_cand[g_order[t]];
    const uint32_t at = area(bt);
    for (uint32_t u = t + 1u; u < hi; ++u) {
      if (!bit(g_alive, u)) continue;
      ++*ev;
      const Cand &bu = g_cand[g_order[u]];
      const int32_t w = mn(bt.x2, bu.x2) - mx(bt.x1, bu.x1);
      const int32_t h = mn(bt.y2, bu.y2) - mx(bt.y1, bu.y1);
      const uint32_t inter = uint32_t(mx(0, w)) * uint32_t(mx(0, h));
      if (nd * inter > uint64_t(p.nms_n) * (uint64_t(at) + area(bu))) clr(g_alive, u);
    }
  }
  return kept;
}

inline int32_t restore(int32_t v, int32_t off, int32_t m, int32_t lim) {
  const int32_t r = int32_t((int64_t(v - off) * m + 32768) >> 16);
  return r < 0 ? 0 : (r > lim ? lim : r);
}

inline void wr32(uint8_t *p, uint32_t off, uint32_t v) { *reinterpret_cast<uint32_t *>(p + off) = v; }

}  // namespace

int pp_yolov8_run(const PpYoloArgs &args) {
  pp_fence();
  const uint32_t t0 = pp_cycles();
  const uint8_t *ppb = cd_host_ptr(args.ppb), *sum = cd_host_ptr(args.sum);
  const uint8_t *cls = cd_host_ptr(args.cls), *reg = cd_host_ptr(args.reg);
  uint8_t *out = cd_host_ptr(args.out);
  Params p;
  const int rc = load_params(ppb, p);
  if (rc != 0) {
    for (uint32_t o = 0; o < kOutHdr; o += 4u) wr32(out, o, 0u);
    wr32(out, 0, kMagicOut);
    wr32(out, 28, uint32_t(rc));
    pp_fence();
    return rc;
  }

  std::memset(g_cnt, 0, sizeof g_cnt);
  uint32_t K = 0u, hits = 0u;
  bool over = false;
  for (uint32_t R = 0; R < kWinRows && p.q_min < kQNone && !over; ++R) {
    const uint32_t hm = hit_mask(sum, p, R);
    if (hm == 0u) continue;
    hits += uint32_t(__builtin_popcount(hm));
    const uint32_t r_end = 4u * R + 4u < kViewRows ? 4u * R + 4u : kViewRows;
    for (uint32_t r = 4u * R; r < r_end && !over; ++r) {
      for (uint32_t U = 0; U < kWinCols && !over; ++U) {
        if (!((hm >> U) & 1u)) continue;
        const uint32_t a0 = r * kViewW + 4u * U;
        const uint32_t w0 = rd32(cls, a0), w1 = rd32(cls, kAnchors + a0);
        for (uint32_t l = 0; l < 4u; ++l) {
          const int32_t c0 = int8_t(w0 >> (8u * l)), c1 = int8_t(w1 >> (8u * l));
          const uint8_t k = c1 > c0;
          const int32_t q = k ? c1 : c0;
          if (q < p.q_min) continue;
          if (K == p.k_cap) { over = true; break; }
          g_cand[K].a = uint16_t(a0 + l);
          g_cand[K].k = k;
          g_cand[K].q = int8_t(q);
          ++g_cnt[k][q + 128];
          ++K;
        }
      }
    }
  }

  for (uint32_t n = 0; n < K; ++n) box(reg, p, g_cand[n]);

  uint32_t pos = 0u;
  for (uint32_t k = 0; k < 2u; ++k)
    for (int32_t qi = 255; qi >= 0; --qi) {
      const uint32_t c = g_cnt[k][qi];
      g_cnt[k][qi] = uint16_t(pos);
      pos += c;
    }
  uint32_t n0 = 0u;
  for (uint32_t n = 0; n < K; ++n) {
    const Cand &c = g_cand[n];
    g_order[g_cnt[c.k][c.q + 128]++] = uint16_t(n);
    n0 += c.k == 0u;
  }
  const uint32_t words = (K + 31u) / 32u;
  for (uint32_t w = 0; w < words; ++w) { g_alive[w] = ~0u; g_keep[w] = 0u; }
  uint32_t evals = 0u;
  const uint32_t kept = nms(0u, n0, p, &evals) + nms(n0, K, p, &evals);

  uint32_t i0 = 0u, i1 = n0, taken = 0u, count = 0u;
  for (;;) {
    while (i0 < n0 && !bit(g_keep, i0)) ++i0;
    while (i1 < K && !bit(g_keep, i1)) ++i1;
    if (taken == p.max_det || (i0 >= n0 && i1 >= K)) break;
    uint32_t t;
    if (i1 >= K || (i0 < n0 && g_cand[g_order[i0]].q >= g_cand[g_order[i1]].q)) t = i0++;
    else t = i1++;
    ++taken;
    const Cand &c = g_cand[g_order[t]];
    const int32_t X1 = restore(c.x1, p.p_x, p.m_x, p.w_lim), X2 = restore(c.x2, p.p_x, p.m_x, p.w_lim);
    const int32_t Y1 = restore(c.y1, p.p_y, p.m_y, p.h_lim), Y2 = restore(c.y2, p.p_y, p.m_y, p.h_lim);
    if (X2 <= X1 || Y2 <= Y1) continue;
    const uint32_t sig = *reinterpret_cast<const uint16_t *>(ppb + 128u + 2u * uint32_t(c.q + 128));
    const uint32_t o = kOutHdr + kRec * count++;
    wr32(out, o, uint32_t(c.k) | (uint32_t(uint8_t(c.q)) << 8) | (sig << 16));
    wr32(out, o + 4u, uint32_t(X1));
    wr32(out, o + 8u, uint32_t(Y1));
    wr32(out, o + 12u, uint32_t(X2));
    wr32(out, o + 16u, uint32_t(Y2));
  }
  wr32(out, 0, kMagicOut);
  wr32(out, 4, count);
  wr32(out, 8, K | (over ? 0x80000000u : 0u));
  wr32(out, 12, kept);
  wr32(out, 16, hits);
  wr32(out, 20, evals);
  wr32(out, 24, pp_cycles() - t0);
  wr32(out, 28, 0u);
  pp_fence();
  return 0;
}
