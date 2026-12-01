#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitDWConv(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx, uint64_t tile_bytes, uint32_t sa_tile);

} // namespace npu_mlir
