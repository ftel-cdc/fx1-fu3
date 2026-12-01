#pragma once

#include "mlir/IR/Operation.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitSoftmax(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);

} // namespace npu_mlir
