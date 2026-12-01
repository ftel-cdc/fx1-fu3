#pragma once

#include "mlir/IR/Operation.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitLogistic(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                  NSMEmitContext &ctx);

void emitSlice(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
               NSMEmitContext &ctx);

void emitStridedSlice(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                      NSMEmitContext &ctx);

void emitConcat(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx);

void emitResize(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx);

void emitCast(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
              NSMEmitContext &ctx);

// SLICE / reshape copy: HAS_DMA (COPY or mode-6 SLICE) when the slice cuts at most one axis, else CPU_FALLBACK:SLICE.
void appendSliceOrHasDma(NSMEmitContext &ctx, const NeonCPUFallbackSliceInstr &instr, uint32_t in_idx, uint32_t out_idx);

} // namespace npu_mlir
