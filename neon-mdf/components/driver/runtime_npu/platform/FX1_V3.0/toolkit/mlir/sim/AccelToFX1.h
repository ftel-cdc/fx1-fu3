#pragma once
#include <memory>
#include "mlir/Pass/Pass.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

namespace mlir {
std::unique_ptr<mlir::OperationPass<mlir::ModuleOp>> createConvertAccelToFX1Pass();

class RewritePatternSet;
void populateAccelToFX1ConversionPatterns(RewritePatternSet &patterns);

}
