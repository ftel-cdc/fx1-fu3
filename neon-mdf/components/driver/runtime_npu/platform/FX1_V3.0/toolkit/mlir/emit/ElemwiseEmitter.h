#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitElemwiseADD(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);
void emitElemwiseMUL(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);
void emitElemwiseSUB(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx);

} // namespace npu_mlir
