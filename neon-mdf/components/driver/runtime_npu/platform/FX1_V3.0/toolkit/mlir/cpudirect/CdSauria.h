// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdSauria.h
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>
#include "driver/libsauria_cfg.h"
#include "sauria_cfg_layout.h"

namespace npu_mlir::cpudirect {

using CoreWords = std::array<uint32_t, 29>;

inline constexpr unsigned kBitOutExtra   = 32 * (2 + 17 + 5) + 9 * 15 + 8 + 1;
inline constexpr unsigned kBitStreamEn   = kBitOutExtra + 1;
inline constexpr unsigned kBitCinLast    = kBitOutExtra + 2;
inline constexpr unsigned kBitOcTileLast = kBitOutExtra + 3;

inline sauria::CfgWidths rev2CfgWidths() {
  sauria::CfgWidths w;
  w.idx_a = 18;
  w.idx_w = 17;
  w.idx_o = 15;
  w.X     = 32;
  w.Y     = 32;
  return w;
}

inline CoreWords packCoreWords(int kh, int kw, int dil, int stride,
                               int cin_t, int xu, int ht, int wt, int yu,
                               bool cin_last, bool oc_tile_last) {
  const sauria::SauriaTarget &tgt = *sauria::sauria_find_target("int8_32x32");
  sauria::SauriaLayerDesc d{};
  d.B_w        = kw;
  d.B_h        = kh;
  d.d          = dil;
  d.s          = stride;
  d.c_til      = cin_t;
  d.k_til      = xu;
  d.h_til      = ht;
  d.w_til      = wt;
  d.X_used     = xu;
  d.Y_used     = yu;
  d.preload_en = 1;

  uint64_t f[sauria::F_CFG_COUNT];
  sauria::sauria_compute_core_fields(d, tgt, f);
  std::vector<uint64_t> perRow(32, 0);
  for (int y = 0; y < yu; ++y)
    perRow[y] = uint64_t(y) * uint64_t(stride);

  std::vector<uint32_t> words;
  sauria::cfg_encode(f, 0, rev2CfgWidths(), words, perRow.data());
  words.resize(29, 0u);
  auto setBit = [&words](unsigned b) { words[b / 32] |= 1u << (b % 32); };
  setBit(kBitStreamEn);
  if (cin_last)     setBit(kBitCinLast);
  if (oc_tile_last) setBit(kBitOcTileLast);

  CoreWords out{};
  std::copy(words.begin(), words.begin() + 29, out.begin());
  return out;
}

inline CoreWords closingCoreWords() {
  return packCoreWords(/*kh=*/1, /*kw=*/1, /*dil=*/1, /*stride=*/1,
                       /*cin_t=*/32, /*xu=*/1, /*ht=*/1, /*wt=*/32, /*yu=*/32,
                       /*cin_last=*/true, /*oc_tile_last=*/true);
}

} // namespace npu_mlir::cpudirect
