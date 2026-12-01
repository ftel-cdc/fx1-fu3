#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitSum(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);

} // namespace npu_mlir
