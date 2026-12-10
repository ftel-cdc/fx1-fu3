#pragma once

#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitTranspose(mlir::linalg::TransposeOp transposeOp, NSMEmitContext &ctx);

} // namespace npu_mlir
