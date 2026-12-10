#pragma once
#include <memory>
#include "mlir/Pass/Pass.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

namespace mlir {
struct FX1StaticPadGemmOpOptions {
    int accelSize = 4;
    int tileSize = 32;
};
std::unique_ptr<mlir::OperationPass<mlir::ModuleOp>> createStaticPadGemmOpPass();
std::unique_ptr<mlir::OperationPass<mlir::ModuleOp>> createStaticPadGemmOpPass(const FX1StaticPadGemmOpOptions &options);
}
