#pragma once

// ============================================================
// VPFX1V2Config — the VP_FX1_V2.0 hardware description the compiler passes need,
// loaded from device/VP_FX1_V2.0/toolkit/hw_config/{FX1_acc,FX1_cpu,FX1_hw_map}.json.
//
// C++ twin of toolkit/python/fx1_tools/pipeline/lowering.py: HWConfig +
// PassOptionsBuilder. Both must produce the same pass options; the Phase 4
// parity gate (C++ neon-toolkit vs Python driver, byte-identical .nsm) checks it.
// ============================================================

#include <cstdint>
#include <string>

namespace vp_fx1_v2 {

struct HWConfig {
  // attach-hw-config / conv2d-to-gemm / test-generic-to-fx1 parameters
  int64_t tile_size = 32;
  int64_t a_buffer_size = 32768;
  int64_t b_buffer_size = 32768;
  int64_t c_buffer_size = 196608;
  int64_t a_bank_size = 0;
  int64_t b_bank_size = 0;
  int64_t number_of_caches = 1;
  int64_t element_size = 1;

  /// attach-hw-map map-params (";"-separated key=value).
  std::string hw_map_params;

  /// test-generic-to-fx1 pieces (PassOptionsBuilder.build()).
  std::string dma[5];            // dma-address, dma-input-address, dma-input-buffer-size,
                                 // dma-output-address, dma-output-buffer-size
  std::string loop_permutation;  // "0,1,2"
  std::string opcode_map;        // opcode_map<...>
  std::string opcode_flow;       // (s7 r8)

  /// Loads the three JSON files from `dir`. When `strict` (the built-in
  /// hw_config/), also checks tile/SRAM sizes against VPFX1V2NPUTarget.h.
  static bool load(const std::string &dir, bool strict, HWConfig &out, std::string &error);
};

} // namespace vp_fx1_v2
