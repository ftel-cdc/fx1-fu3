// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/emit/SauriaWeights.h
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace npu_mlir {

// Appends the weights of one dense hardware layer [outC][eC][eKh][eKw] -- at(o, c, y, x) -- in
// SAURIA order with an input-channel split (SW_INTEGRATION_GUIDE.md §6.1): band c0 (nch
// channels) at c0*K; its Cin part j at c0*K + j*nch*Kt, each part laid out [ci][kh][kw][oc] --
// the order has_npu_top.h::prefetch_ab loads. With PAD_TAIL the last band is computed at
// tileCout channels: its missing channels get zero weights (TILING_GUIDE.md §7).
template <class At>
inline void appendSauriaWeights(std::vector<int8_t> &w, uint32_t outC, uint32_t eC, uint32_t eKh,
                                uint32_t eKw, uint32_t tileCout, uint32_t tileCin, bool padTail, At at) {
  const uint64_t K = uint64_t(eC) * eKh * eKw, Kt = uint64_t(tileCin) * eKh * eKw;
  const uint32_t parts = eC / tileCin, nBands = (outC + tileCout - 1) / tileCout;
  const uint64_t wChannels = padTail ? uint64_t(nBands) * tileCout : outC;
  const size_t base = w.size();
  w.resize(base + wChannels * K, 0);
  for (uint32_t c0 = 0; c0 < outC; c0 += tileCout) {
    const uint32_t nch = padTail ? tileCout : std::min(tileCout, outC - c0);
    for (uint32_t j = 0; j < parts; ++j) {
      int8_t *dst = w.data() + base + c0 * K + j * nch * Kt;
      for (uint32_t ci = 0; ci < tileCin; ++ci)
        for (uint32_t y = 0; y < eKh; ++y)
          for (uint32_t x = 0; x < eKw; ++x)
            for (uint32_t k = 0; k < nch; ++k, ++dst)
              if (c0 + k < outC)
                *dst = at(c0 + k, j * tileCin + ci, y, x);
    }
  }
}

} // namespace npu_mlir
