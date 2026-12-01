#pragma once
#include "mlir/IR/Operation.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {
void emitAttention(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);
} // namespace npu_mlir

