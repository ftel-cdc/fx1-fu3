#include "SoftmaxEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "npu_mlir/Conversion/TopToLinalg/OpLowering/HelperUtils.h"
#include "core/NPU_ISA.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>

namespace npu_mlir {

void emitSoftmax(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for SOFTMAX");
    ctx.lowering_failed_ = true;
    return;
  }
  auto geomDict = dictAttr.getAs<mlir::DictionaryAttr>("geometry");
  if (!geomDict) {
    op->emitError("Missing 'geometry' dictionary in npu_mlir.nsm_config for SOFTMAX");
    ctx.lowering_failed_ = true;
    return;
  }

  int64_t axis = 0;
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("axis")) axis = a.getInt();
  double scaleIn = 1.0, scaleOut = 1.0;
  if (auto s = paramDict.getAs<mlir::FloatAttr>("scale_in")) scaleIn = s.getValueAsDouble();
  if (auto s = paramDict.getAs<mlir::FloatAttr>("scale_out")) scaleOut = s.getValueAsDouble();
  int32_t outZp = 0;
  if (auto z = paramDict.getAs<mlir::IntegerAttr>("output_zero_point")) outZp = static_cast<int32_t>(z.getInt());
  // input_zero_point is intentionally not read: the kernel works on the code
  // difference k = m - x, in which Z_in cancels identically.

  auto inShapeAttr = geomDict.getAs<mlir::ArrayAttr>("input_shape");
  if (!inShapeAttr) {
    op->emitError("Missing 'input_shape' in geometry for SOFTMAX");
    ctx.lowering_failed_ = true;
    return;
  }
  int64_t rank = static_cast<int64_t>(inShapeAttr.size());
  if (axis < 0) axis += rank;

  uint64_t outer_size = 1, axis_size = 1, inner_size = 1;
  for (int64_t i = 0; i < rank; ++i) {
    int64_t dim = mlir::cast<mlir::IntegerAttr>(inShapeAttr[i]).getInt();
    if (i < axis) outer_size *= static_cast<uint64_t>(dim);
    else if (i == axis) axis_size = static_cast<uint64_t>(dim);
    else inner_size *= static_cast<uint64_t>(dim);
  }

  if (axis_size == 0 || axis_size > 1024) {
    op->emitError("SOFTMAX axis_size must be in [1,1024] for the CPU_FALLBACK scratch bound");
    ctx.lowering_failed_ = true;
    return;
  }

  // --- Bake the two 256-entry LUTs and the final rescale multiplier at
  // compile time — exact port of Conversion/TopToLinalg/OpLowering/
  // Softmax.cpp's former lines 46-75 (see this plan's Context for the
  // derivation), just writing raw bytes instead of MLIR arith.constant
  // tensors. ---
  constexpr int R = 15;
  std::array<uint8_t, 256> expLut{};
  for (int k = 0; k < 256; ++k) {
    double real_diff = -scaleIn * static_cast<double>(k);
    expLut[k] = static_cast<uint8_t>(std::llround(std::exp(real_diff) * 255.0));
  }

  // recip_lut[idx] = min(round(2^15 / (1 + idx/256)), 32767)
  //
  // pwl_lut_mapping_en.md §3.4. The anchor sits at the LEFT edge of its
  // segment, not its midpoint: the runtime interpolates toward idx+1, so
  // `frac` must measure the distance from this anchor to the next one. A
  // midpoint table would be correct only for a flat (non-interpolated)
  // nearest-anchor read.
  //
  // The clamp binds at exactly one point: idx = 0 gives D = 1.0 and
  // 2^15/1 = 32768, which overflows the int16 the VLU's DIRECT bank holds
  // (hwsim/fx1_vlu.c stores `int32_t direct[...]` fed from int16 writes).
  // Must match hwsim/fx1_softmax_coeffs.h:fx1_sm_recip_lut byte for byte.
  std::array<uint16_t, 256> recipLut{};
  for (int j = 0; j < 256; ++j) {
    double D_norm = 1.0 + static_cast<double>(j) / 256.0;
    int64_t v = std::llround((1.0 / D_norm) * static_cast<double>(1LL << R));
    recipLut[j] = static_cast<uint16_t>(std::min<int64_t>(v, 32767));
  }

#ifndef NDEBUG
  // Spot-check against pwl_lut_mapping_en.md §3.4's worked example and the
  // hwsim resident table. If these drift, bitwise verification is dead and
  // it is far cheaper to find out here than in the VP.
  assert(recipLut[0]   == 32767 && "recip_lut[0] must clamp to int16 max");
  assert(recipLut[56]  == 26887 && "recip_lut[56] mismatch vs spec §3.4");
  assert(recipLut[57]  == 26801 && "recip_lut[57] mismatch vs spec §3.4");
  assert(recipLut[255] == 16416 && "recip_lut[255] mismatch vs fx1_sm_recip_lut");
#endif

  double real_mult_final = 1.0 / (static_cast<double>(1LL << R) * scaleOut);
  int32_t m0_out = 0;
  int shift_out = 0;
  quantize_multiplier(real_mult_final, &m0_out, &shift_out);
  int32_t total_shift_out = 31 - shift_out;

  ctx.activeEmitter->alignWeights(16);
  uint64_t exp_off = ctx.activeEmitter->appendWeights(expLut.data(), expLut.size() * sizeof(uint8_t));
  ctx.activeEmitter->alignWeights(16);
  uint64_t recip_off = ctx.activeEmitter->appendWeights(recipLut.data(), recipLut.size() * sizeof(uint16_t));

  NeonCPUFallbackSoftmaxInstr instr{};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_SOFTMAX;
  instr.outer_size = static_cast<uint32_t>(outer_size);
  instr.axis_size = static_cast<uint32_t>(axis_size);
  instr.inner_size = static_cast<uint32_t>(inner_size);
  instr.output_zero_point = outZp;
  instr.m0_out = m0_out;
  instr.total_shift_out = total_shift_out;
  instr.exp_lut_offset = exp_off;
  instr.recip_lut_offset = recip_off;
  instr.src_offset = 0;
  instr.dst_offset = 0;

  ctx.activeEmitter->appendCPUFallbackSoftmax(instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
}

} // namespace npu_mlir
