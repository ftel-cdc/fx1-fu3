#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include "device/VP_FX1_V2.0/toolkit/mlir/tiling/HasTiling.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

// Data of one layer for the V4.7 HasNpuTop extended GEMM_FUSED (SW_INTEGRATION_GUIDE.md
// §3.3, §4.1). The tile plan and the padding come from --compute-tile-sizes
// (nsm_config.has_tiling); this struct carries only what the emitters own.
struct HasConvLayer {
  uint32_t in_c = 0, in_h = 0, in_w = 0;      // unpadded input ([C][H][W]; FC: K x 1 x M)
  uint32_t out_c = 0, out_h = 0, out_w = 0;
  uint32_t kh = 1, kw = 1, stride = 1;
  int32_t in_zp = 0;                           // border value the runtime pads the input with
  int32_t out_zp = 0;                          // ZP_OUT: zero point of q, the LUT index
  std::vector<int8_t> w_oihw;                  // dense weights [out_c][in_c][kh][kw]
  std::vector<int32_t> bias;                   // [out_c], input zero point already folded
  std::vector<int32_t> mult;                   // [out_c] signed requant multipliers
  uint32_t shift = 30;                         // requant right shift
  bool use_lut = false;                        // ACT_TYPE 2 + LUT_ADDR
  std::array<uint8_t, 256> lut{};              // indexed by q + 128
  uint8_t io_layout = NEON_HAS_IO_CHW;         // NEON_HAS_IO_ROWMAJOR for FC ([M][K] in, [M][N] out)
};

// Checks the plan against the layer, appends the SAURIA-order weights and the per-channel
// tables to the weight section and emits one HAS_CONV2D. No tiling decision is made here.
// On failure returns false with `why` set, before anything is emitted.
bool emitHasConv(const HasConvLayer &L, const HasTilePlan &p, NSMEmitContext &ctx,
                 std::string &why);

} // namespace npu_mlir
