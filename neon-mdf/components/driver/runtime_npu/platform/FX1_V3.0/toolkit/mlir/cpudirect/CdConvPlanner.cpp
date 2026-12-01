// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdConvPlanner.cpp
#include "CdConvPlanner.h"
#include "CdProgramWriter.h"
#include <algorithm>
#include <numeric>
#include <tuple>

namespace npu_mlir::cpudirect {

namespace {

inline uint32_t cdiv(uint32_t a, uint32_t b) { return (a + b - 1u) / b; }

uint64_t fnv1a64(const uint8_t *p, size_t n) {
  uint64_t h = 1469598103934665603ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h ? h : 1ull;
}

// Compute PSM packets for the last Cin pass of a tile (exact port of cd_plan.py::packets).
std::vector<CdPacket> computePackets(const CdCallPlan &c) {
  std::vector<CdPacket> out;
  if (!c.cin_last) return out;
  const uint32_t y = c.yu, w = c.wt, npos = c.npos;
  const uint32_t ncg = cdiv(w, y);
  for (uint32_t r = 0; r < c.ht; ++r) {
    for (uint32_t j = 0; j < ncg; ++j) {
      const uint32_t p0 = r * w + j * y;
      const uint32_t n  = std::min(y, w - j * y);
      for (uint32_t x = 0; x < c.xu; ++x) {
        uint32_t e = x * npos + p0;
        uint32_t left = n;
        while (left > 0) {
          const uint32_t l0 = e % 32u;
          const uint32_t k  = std::min(32u - l0, left);
          const uint32_t mask = (k == 32u) ? 0xFFFFFFFFu : (((1u << k) - 1u) << l0);
          out.push_back(CdPacket{uint16_t((e / 32u) % 1536u), mask, uint16_t(x)});
          e += k;
          left -= k;
        }
      }
    }
  }
  return out;
}

// Build SRAM-A in-bounds copy segments (src_off in IN0, dst_off in SRAM_A, len) + padded flag.
void buildASegments(const CdConvSpec &L, const CdCallPlan &c,
                    std::vector<CopyRun> &segs, bool &padded, uint32_t &total_bytes) {
  const int32_t H = int32_t(L.H), W = int32_t(L.W);
  const int32_t ah = c.iy1 - c.iy0, aw = c.ix1 - c.ix0;
  const int32_t y0 = std::max<int32_t>(0, c.iy0), y1 = std::min<int32_t>(H, c.iy1);
  const int32_t x0 = std::max<int32_t>(0, c.ix0), x1 = std::min<int32_t>(W, c.ix1);
  std::vector<CopyRun> raw;
  if (y1 > y0 && x1 > x0) {
    raw.reserve(size_t(c.cin_t) * size_t(y1 - y0));
    for (uint32_t ci = 0; ci < c.cin_t; ++ci) {
      const uint32_t ch = c.part * c.cin_t + ci;
      for (int32_t y = y0; y < y1; ++y) {
        const uint32_t s_off = (ch * uint32_t(H) + uint32_t(y)) * uint32_t(W) + uint32_t(x0);
        const uint32_t d_off = (ci * uint32_t(ah) + uint32_t(y - c.iy0)) * uint32_t(aw) + uint32_t(x0 - c.ix0);
        raw.push_back(CopyRun{s_off, d_off, uint32_t(x1 - x0)});
      }
    }
  }
  segs = mergeCopyRuns(raw);
  padded = !(c.iy0 >= 0 && c.ix0 >= 0 && c.iy1 <= H && c.ix1 <= W);
  total_bytes = c.cin_t * uint32_t(ah) * uint32_t(aw);
}

// Build SRAM-C partial-sum preload image: bias[c0 + x] broadcast over npos positions, rounded up to 128 B.
std::vector<uint8_t> buildCImage(const CdConvSpec &L, const CdCallPlan &c) {
  const uint32_t n = c.xu * c.npos;
  const uint32_t nbytes = ((4u * n + 127u) / 128u) * 128u;
  std::vector<uint8_t> out(nbytes, 0u);
  auto *p32 = reinterpret_cast<int32_t *>(out.data());
  for (uint32_t x = 0; x < c.xu; ++x) {
    const int32_t b = (c.c0 + x < L.cout && c.c0 + x < L.bias.size()) ? L.bias[c.c0 + x] : 0;
    for (uint32_t p = 0; p < c.npos; ++p) {
      p32[x * c.npos + p] = b;
    }
  }
  return out;
}

} // namespace

bool planCdConv(const CdConvSpec &L, bool use_opgen, bool prefetch,
                CdConvPlanResult &out, std::string &err) {
  out = CdConvPlanResult{};
  if (L.cin == 0 || L.cin_t == 0 || (L.cin % L.cin_t) != 0) {
    err = "cin must be divisible by cin_t";
    return false;
  }
  const uint32_t nsplit = L.cin / L.cin_t;
  const uint32_t nc = cdiv(L.cout, L.cout_t);
  const uint32_t ny = cdiv(L.oh, L.h_t);
  const uint32_t nx = cdiv(L.ow, L.w_t);
  const int32_t ekh = int32_t((L.kh - 1u) * L.dil + 1u);
  const int32_t ekw = int32_t((L.kw - 1u) * L.dil + 1u);

  // 1. Tile walk (channel-outermost order 0, matching HasNpuTop DFC and cd_plan.py)
  const uint32_t total_tiles = nc * ny * nx;
  uint32_t tile_idx = 0;
  for (uint32_t ci = 0; ci < nc; ++ci) {
    for (uint32_t yi = 0; yi < ny; ++yi) {
      for (uint32_t xi = 0; xi < nx; ++xi, ++tile_idx) {
        const uint32_t c0  = ci * L.cout_t;
        const uint32_t oy0 = yi * L.h_t;
        const uint32_t ox0 = xi * L.w_t;
        uint32_t c1  = std::min(c0 + L.cout_t, L.cout);
        const uint32_t oy1 = std::min(oy0 + L.h_t, L.oh);
        uint32_t ox1 = std::min(ox0 + L.w_t, L.ow);
        uint32_t xu  = c1 - c0;
        const uint32_t wt0 = ox1 - ox0;
        uint32_t yu = (L.y_used > 0 && L.y_used <= 32 && (wt0 % L.y_used) == 0)
                          ? L.y_used
                          : std::gcd(wt0, 32u);
        if (L.pad_tail) {
          c1 = c0 + L.cout_t;
          xu = L.cout_t;
          const uint32_t yy = (L.y_used > 0 && L.y_used <= 32) ? L.y_used : 32u;
          if (wt0 % yy) ox1 = ox0 + cdiv(wt0, yy) * yy;
          yu = yy;
        }
        const int32_t iy0 = int32_t(oy0 * L.s) - int32_t(L.pt);
        const int32_t iy1 = int32_t((oy1 - 1u) * L.s) - int32_t(L.pt) + ekh;
        const int32_t ix0 = int32_t(ox0 * L.s) - int32_t(L.pl);
        const int32_t ix1 = int32_t((ox1 - 1u) * L.s) - int32_t(L.pl) + ekw;

        for (uint32_t part = 0; part < nsplit; ++part) {
          CdCallPlan c{};
          c.c0 = c0; c.c1 = c1; c.xu = xu; c.yu = yu;
          c.oy0 = oy0; c.oy1 = oy1; c.ox0 = ox0; c.ox1 = ox1;
          c.ht = oy1 - oy0; c.wt = ox1 - ox0; c.npos = c.ht * c.wt;
          c.iy0 = iy0; c.iy1 = iy1; c.ix0 = ix0; c.ix1 = ix1;
          c.part = part; c.cin_t = L.cin_t;
          c.cin_last = (part + 1u == nsplit);
          c.layer_last = (tile_idx + 1u == total_tiles) && c.cin_last;
          c.words = packCoreWords(int(L.kh), int(L.kw), int(L.dil), int(L.s),
                                  int(c.cin_t), int(c.xu), int(c.ht), int(c.wt), int(c.yu),
                                  c.cin_last, /*oc_tile_last=*/false);
          c.packets = computePackets(c);
          if (c.packets.size() > kMaxRealPackets) {
            err = "tile produces " + std::to_string(c.packets.size()) +
                  " packets (> 613 max per enable)";
            return false;
          }
          out.calls.push_back(std::move(c));
        }
      }
    }
  }

  // 2. Compile-time 2-half ping-pong tracking for SRAM A, B, C
  using KeyA = std::tuple<uint32_t, int32_t, int32_t, int32_t, int32_t>;
  using KeyB = std::tuple<uint32_t, uint32_t>;
  using KeyC = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>;
  KeyA npuA{UINT32_MAX, 0, 0, 0, 0}, hostA{UINT32_MAX, 0, 0, 0, 0};
  KeyB npuB{UINT32_MAX, 0},          hostB{UINT32_MAX, 0};
  KeyC npuC{UINT32_MAX, 0, 0, 0, 0}, hostC{UINT32_MAX, 0, 0, 0, 0};

  for (auto &c : out.calls) {
    uint32_t keep = 0;
    const KeyA kA{c.part, c.iy0, c.iy1, c.ix0, c.ix1};
    const KeyB kB{c.c0, c.part};
    const KeyC kC{c.c0, c.oy0, c.oy1, c.ox0, c.ox1};

    // SRAM A
    if (npuA == kA) {
      keep |= kSauriaKeepA;
      c.load_A = false;
    } else {
      c.load_A = (hostA != kA);
      if (c.load_A) hostA = kA;
    }
    // SRAM B
    if (npuB == kB) {
      keep |= kSauriaKeepB;
      c.load_B = false;
    } else {
      c.load_B = (hostB != kB);
      if (c.load_B) hostB = kB;
    }
    // SRAM C: part > 0 always keeps NPU half (accumulates on previous Cin pass)
    if (c.part > 0) {
      keep |= kSauriaKeepC;
      c.load_C = false;
    } else if (npuC == kC) {
      keep |= kSauriaKeepC;
      c.load_C = false;
    } else {
      c.load_C = (hostC != kC);
      if (c.load_C) hostC = kC;
    }

    if (!(keep & kSauriaKeepA)) std::swap(npuA, hostA);
    if (!(keep & kSauriaKeepB)) std::swap(npuB, hostB);
    if (!(keep & kSauriaKeepC)) std::swap(npuC, hostC);
    c.keep_mask = uint8_t(keep >> 17); // bits 0,1,2 -> A,B,C (shifted by 17 in executor)
  }

  // 3. Group tiles into GVU GEMM_FUSED enables (<= 613 real packets + 1 closing packet)
  std::vector<std::vector<uint32_t>> tile_groups;
  std::vector<uint32_t> cur_tile;
  for (uint32_t i = 0; i < out.calls.size(); ++i) {
    cur_tile.push_back(i);
    if (out.calls[i].cin_last) {
      tile_groups.push_back(std::move(cur_tile));
      cur_tile.clear();
    }
  }
  CdEnablePlan cur_en;
  uint32_t cur_pk = 0;
  for (const auto &tg : tile_groups) {
    const uint32_t pk = uint32_t(out.calls[tg.back()].packets.size());
    if (!cur_en.call_indices.empty() && cur_pk + pk > kMaxRealPackets) {
      out.enables.push_back(std::move(cur_en));
      cur_en = CdEnablePlan{};
      cur_pk = 0;
    }
    cur_en.call_indices.insert(cur_en.call_indices.end(), tg.begin(), tg.end());
    cur_pk += pk;
  }
  if (!cur_en.call_indices.empty()) {
    out.enables.push_back(std::move(cur_en));
  }

  // 4. Emit CDP program stream and constant area
  CdProgramWriter W;
  // Place SAURIA-packed weights at offset 0 of const_area
  const uint32_t w_base = W.putConst(L.weights_sauria.data(), L.weights_sauria.size(), 64);
  const uint32_t lut_off = L.has_act_lut ? W.putConst(L.act_lut.data(), 256, 64) : 0u;
  if (L.rp > 0) {
    W.emitHostRowStack(L.orig_c, L.orig_h, L.orig_w, L.orig_pt, L.orig_pl, L.s,
                       L.rp, L.orig_J, L.orig_Hq, L.orig_Wp, L.W, L.orig_izp);
  }
  if (L.has_act_lut) {
    W.emitGvuLutReset(fnv1a64(L.act_lut.data(), 256));
  }

  const uint32_t K  = L.cin * L.kh * L.kw;
  const uint32_t Kt = L.cin_t * L.kh * L.kw;

  auto emitLoad = [&](char which, const CdCallPlan &c) {
    if (which == 'A') {
      std::vector<CopyRun> segs;
      bool padded = false;
      uint32_t nA = 0;
      buildASegments(L, c, segs, padded, nA);
      const int32_t H = int32_t(L.H), W_in = int32_t(L.W);
      const int32_t y0 = std::max<int32_t>(0, c.iy0), y1 = std::min<int32_t>(H, c.iy1);
      const int32_t x0 = std::max<int32_t>(0, c.ix0), x1 = std::min<int32_t>(W_in, c.ix1);
      const int32_t pt = y0 - c.iy0, pb = c.iy1 - y1, pl = x0 - c.ix0, pr = c.ix1 - x1;
      const int32_t ah = c.iy1 - c.iy0, aw = c.ix1 - c.ix0;
      const int32_t max_pad = std::max({pt, pb, pl, pr});
      const NeonCdpSpace in_sp = (L.rp > 0) ? CDP_SPACE_ROWSTK : CDP_SPACE_IN0;

      if (use_opgen && segs.size() > 1 && y1 > y0 && x1 > x0 && max_pad <= 255 && c.cin_t <= 65535) {
        const uint32_t src_off = (c.part * c.cin_t * uint32_t(H) + uint32_t(y0)) * uint32_t(W_in) + uint32_t(x0);
        W.emitPad2d(in_sp, src_off, CDP_SPACE_STAGE, 0,
                    /*n0=*/1, /*n1=*/uint16_t(y1 - y0), /*n2=*/uint16_t(c.cin_t),
                    /*row_bytes=*/uint16_t(x1 - x0),
                    /*rs1=*/W_in, /*ws1=*/aw, /*rs2=*/H * W_in, /*ws2=*/ah * aw,
                    uint8_t(pl), uint8_t(pr), uint8_t(pt), uint8_t(pb),
                    /*full_row=*/uint32_t(aw), uint8_t(L.zp_in));
        W.emitDma1d(CDP_SPACE_STAGE, 0, CDP_SPACE_LOCAL, kBusSramA, nA);
        out.uses_stage = true;
        out.uses_opgen = true;
        return;
      }
      if (padded) {
        if (L.zp_in == 0) {
          W.emitDma1d(CDP_SPACE_CONST, 0, CDP_SPACE_LOCAL, kBusSramA, nA, /*write_zero=*/true);
        } else {
          std::vector<uint8_t> fill(nA, uint8_t(L.zp_in));
          const uint32_t f_off = W.putConst(fill.data(), fill.size(), 64);
          W.emitDma1d(CDP_SPACE_CONST, f_off, CDP_SPACE_LOCAL, kBusSramA, nA);
        }
      }
      for (const auto &seg : segs) {
        W.emitDma1d(in_sp, seg.src_off, CDP_SPACE_LOCAL, kBusSramA + seg.dst_off, seg.len);
      }
    } else if (which == 'B') {
      const uint32_t b_off = w_base + c.c0 * K + c.part * c.xu * Kt;
      const uint32_t b_len = c.xu * Kt;
      W.emitDma1d(CDP_SPACE_CONST, b_off, CDP_SPACE_LOCAL, kBusSramB, b_len);
    } else if (which == 'C') {
      std::vector<uint8_t> cimg = buildCImage(L, c);
      const uint32_t c_off = W.putConst(cimg.data(), cimg.size(), 64);
      W.emitDma1d(CDP_SPACE_CONST, c_off, CDP_SPACE_LOCAL, kBusSramC, uint32_t(cimg.size()));
    }
  };

  auto emitCallLoads = [&](const CdCallPlan &c) {
    if (c.load_A) emitLoad('A', c);
    if (c.load_B) emitLoad('B', c);
    if (c.load_C) emitLoad('C', c);
  };

  for (auto &en : out.enables) {
    // Build sbank scales & shifts in packet order + 1 closing entry (0, 0)
    en.sbank_scales.clear();
    en.sbank_shifts.clear();
    for (uint32_t ci : en.call_indices) {
      const auto &c = out.calls[ci];
      for (const auto &pk : c.packets) {
        const uint32_t ch = c.c0 + pk.ch_in_tile;
        const bool real = ch < L.cout;
        en.sbank_scales.push_back((real && ch < L.scale.size()) ? L.scale[ch] : 0u);
        en.sbank_shifts.push_back(uint8_t((real && ch < L.shift.size()) ? (L.shift[ch] & 0xFFu) : 0u));
      }
    }
    en.sbank_scales.push_back(0u);
    en.sbank_shifts.push_back(0u);

    if (L.has_act_lut) {
      W.emitDma1d(CDP_SPACE_CONST, lut_off, CDP_SPACE_LOCAL, kBusVbank1, 256);
    }
    const uint32_t sc_off = W.putConst(en.sbank_scales.data(), en.sbank_scales.size() * 4u, 64);
    const uint32_t sh_off = W.putConst(en.sbank_shifts.data(), en.sbank_shifts.size(), 64);
    W.emitDma1d(CDP_SPACE_CONST, sc_off, CDP_SPACE_LOCAL, kBusSbank,
                uint32_t(en.sbank_scales.size() * 4u));
    W.emitDma1d(CDP_SPACE_CONST, sh_off, CDP_SPACE_LOCAL, kBusSbank + kSbankShiftOff,
                uint32_t(en.sbank_shifts.size()));
    W.emitGvuGemmGo(/*bypass_act=*/!L.has_act_lut, L.zp_out);

    for (uint32_t ci : en.call_indices) {
      const auto &c = out.calls[ci];
      if (!prefetch || ci == 0) {
        emitCallLoads(c);
      }
      W.emitSauriaCfg(c.keep_mask, c.words);
      if (prefetch && (ci + 1u) < out.calls.size()) {
        emitCallLoads(out.calls[ci + 1u]);
      }
      W.emitSauriaWait();
    }

    // Closing call: 1 context, oc_tile_last, keeps A/B/C
    W.emitSauriaClose();
    W.emitGvuWait();

    // Write-back vbank2 rows -> output tensor
    std::vector<CopyRun> wb_raw;
    uint32_t row_idx = 0;
    for (uint32_t ci : en.call_indices) {
      const auto &c = out.calls[ci];
      for (const auto &pk : c.packets) {
        const uint32_t e0 = uint32_t(pk.sramc_word) * 32u;
        for (uint32_t l = 0; l < 32u; ++l) {
          if (!((pk.lane_mask >> l) & 1u)) continue;
          const uint32_t p  = e0 + l - uint32_t(pk.ch_in_tile) * c.npos;
          const uint32_t oy = c.oy0 + p / c.wt;
          const uint32_t ox = c.ox0 + p % c.wt;
          const uint32_t cc = c.c0 + pk.ch_in_tile;
          if (cc >= L.cout || ox >= L.ow) continue; // PAD_TAIL discard
          uint32_t dst_off = 0;
          if (L.rp > 0) {
            const uint32_t pos = oy * L.ow + ox;
            const uint32_t Y = pos / L.Wq, x = pos % L.Wq;
            const uint32_t yy = Y * L.rp + (cc % L.rp);
            if (yy >= L.OH || x >= L.OW) continue;
            dst_off = ((cc / L.rp) * L.OH + yy) * L.OW + x;
          } else {
            dst_off = (cc * L.oh + oy) * L.ow + ox;
          }
          wb_raw.push_back(CopyRun{row_idx * 32u + l, dst_off, 1u});
        }
        ++row_idx;
      }
    }
    const std::vector<CopyRun> wb_runs = mergeCopyRuns(wb_raw);
    if (use_opgen && wb_runs.size() > 2) {
      W.emitDma1d(CDP_SPACE_LOCAL, kBusVbank2, CDP_SPACE_STAGE, 0, row_idx * 32u);
      for (const auto &d : compressCopyRuns(wb_runs)) {
        W.emitCopy3(CDP_SPACE_STAGE, CDP_SPACE_OUT, d);
      }
      out.uses_stage = true;
      out.uses_opgen = true;
    } else {
      for (const auto &r : wb_runs) {
        W.emitDma1d(CDP_SPACE_LOCAL, kBusVbank2 + r.src_off, CDP_SPACE_OUT, r.dst_off, r.len);
      }
    }
  }

  out.total_enables = uint32_t(out.enables.size());
  out.total_calls   = uint32_t(out.calls.size()) + out.total_enables;
  const uint8_t hdr_flags = (out.uses_stage ? 2u : 0u) |
                            (out.uses_opgen ? 4u : 0u) |
                            (L.has_act_lut  ? 8u : 0u);
  out.cdp_words  = W.finalize(hdr_flags);
  out.const_area = W.constArea();
  return true;
}

} // namespace npu_mlir::cpudirect
