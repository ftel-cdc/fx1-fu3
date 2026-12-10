// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/emit/CpuDirectElemEmitter.h
#pragma once
#include <cstdint>
#include "mlir/IR/BuiltinAttributes.h"
#include "../NSMEmitContext.h"
#include "core/NPU_ISA.h"

namespace npu_mlir {

// Emits ADD or SUB on the GVU RESIDUAL unit (opcode 6, single rounding) as a CD_PROGRAM (kind=1).
// Returns false when the op cannot run on RESIDUAL (e.g. scalar B or missing params).
bool emitCdAddOrSub(mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx, bool isSub);

// Emits MAX_POOL_2D on the GVU POOLING unit (opcode 7) as a CD_PROGRAM (kind=2).
bool emitCdMaxPool(uint32_t c, uint32_t h, uint32_t w,
                   uint32_t k, uint32_t s, uint32_t p,
                   uint32_t oh, uint32_t ow,
                   NSMEmitContext &ctx);

// Emits SLICE / CONCAT / 1-D COPY as a CD_PROGRAM (kind=3) using CDP_COPY3 or CDP_DMA_1D.
bool emitCdSlice(NSMEmitContext &ctx, const NeonCPUFallbackSliceInstr &s,
                 uint32_t in_idx, uint32_t out_idx);
bool emitCdConcat(NSMEmitContext &ctx, const NeonCPUFallbackConcatInstr &c,
                  const NeonCPUFallbackConcatInput *inputs, size_t num_inputs,
                  uint32_t out_idx);

} // namespace npu_mlir
