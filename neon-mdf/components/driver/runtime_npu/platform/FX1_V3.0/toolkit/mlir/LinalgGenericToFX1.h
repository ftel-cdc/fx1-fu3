#pragma once
#include <memory>
#include "mlir/Pass/Pass.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

namespace mlir {
std::unique_ptr<mlir::OperationPass<mlir::ModuleOp>> createConvertLinalgGenericToFX1Pass();
struct FX1AccelTransformationOptions;
std::unique_ptr<mlir::OperationPass<mlir::ModuleOp>> createConvertLinalgGenericToFX1Pass(const FX1AccelTransformationOptions &options);

class RewritePatternSet;
void populateLinalgGenericToFX1ConversionPatterns(RewritePatternSet &patterns);
void populateLinalgGenericToFX1ConversionPatternsWithOptions(RewritePatternSet &patterns, const FX1AccelTransformationOptions &options);

}
