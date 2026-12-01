// hal/StageRowStack.h -- shared ROWSTACK X' staging helper (used by both HAS_CONV2D and CpuDirect)
#pragma once
#include <cstdint>
#include <cstring>

static inline void fx1_stage_rowstack(int8_t *xs, const int8_t *in,
                                      uint32_t C, uint32_t H, uint32_t W,
                                      uint32_t pt, uint32_t pl, uint32_t s,
                                      uint32_t rp, uint32_t J, uint32_t Hq,
                                      uint32_t Wp, uint32_t len, int izp) {
  const uint32_t n = (pl >= Wp) ? 0u : (W < Wp - pl ? W : Wp - pl);
  for (uint32_t ch = 0; ch < C; ++ch) {
    const int8_t *src = in + static_cast<size_t>(ch) * H * W;
    for (uint32_t j = 0; j < J; ++j) {
      int8_t *d = xs + static_cast<size_t>(ch * J + j) * len;
      for (uint32_t Y = 0; Y < Hq; ++Y, d += Wp) {
        const int32_t r = static_cast<int32_t>(Y * rp * s + j) - static_cast<int32_t>(pt);
        if (r < 0 || r >= static_cast<int32_t>(H) || n == 0) {
          std::memset(d, izp, Wp);
          continue;
        }
        if (pl) std::memset(d, izp, pl);
        std::memcpy(d + pl, src + static_cast<size_t>(r) * W, n);
        if (pl + n < Wp) std::memset(d + pl + n, izp, Wp - pl - n);
      }
      if (len > Hq * Wp) std::memset(d, izp, len - Hq * Wp);
    }
  }
}
