//===- StaticPadGemmOp.cpp - Pad GEMM to static multiples ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "npu_mlir/Support/TargetContract.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/StaticPadGemmOp.h"

#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"
#include "mlir/Pass/Pass.h"

using namespace mlir;

namespace {

struct PadGemmPattern : public OpRewritePattern<linalg::MatmulOp> {
  PadGemmPattern(MLIRContext *context, int tileSize)
      : OpRewritePattern<linalg::MatmulOp>(context), tileSize(tileSize) {}

  int tileSize;

  LogicalResult matchAndRewrite(linalg::MatmulOp op,
                                PatternRewriter &rewriter) const override {
    if (op->hasAttr("static_padded"))
      return failure();

    if (!op.hasPureBufferSemantics())
      return failure();

    auto aType = cast<MemRefType>(op.getDpsInputOperand(0)->get().getType());
    auto bType = cast<MemRefType>(op.getDpsInputOperand(1)->get().getType());
    auto cType = cast<MemRefType>(op.getDpsInitOperand(0)->get().getType());

    if (!aType.hasStaticShape() || !bType.hasStaticShape() || !cType.hasStaticShape())
      return failure();

    int64_t M = aType.getShape()[0];
    int64_t K = aType.getShape()[1];
    int64_t N = bType.getShape()[1];

    // Pad M, K, and N to multiples of tileSize (hardware tile granularity).
    int64_t mPad = llvm::alignTo(M, tileSize);
    int64_t kPad = llvm::alignTo(K, tileSize);
    int64_t nPad = llvm::alignTo(N, tileSize);

    if (M == mPad && K == kPad && N == nPad) {
      // Already statically padded
      op->setAttr("static_padded", rewriter.getUnitAttr());
      return failure();
    }

    Location loc = op.getLoc();

    auto createPaddedBuffer = [&](Value original, MemRefType origType, int64_t dim0, int64_t dim1) -> Value {
      auto padType = MemRefType::get({dim0, dim1}, origType.getElementType());
      Value alloc = rewriter.create<memref::AllocOp>(loc, padType);
      
      Value zero;
      if (isa<FloatType>(origType.getElementType())) {
        auto floatType = cast<FloatType>(origType.getElementType());
        zero = rewriter.create<arith::ConstantFloatOp>(loc, floatType, APFloat(0.0f));
      } else if (origType.getElementType().isInteger(8)) {
        zero = rewriter.create<arith::ConstantIntOp>(loc, 0, 8);
      } else {
        zero = rewriter.create<arith::ConstantIntOp>(loc, 0, origType.getElementType().getIntOrFloatBitWidth());
      }
      rewriter.create<linalg::FillOp>(loc, zero, alloc);

      SmallVector<OpFoldResult> offsets{rewriter.getIndexAttr(0), rewriter.getIndexAttr(0)};
      SmallVector<OpFoldResult> sizes{rewriter.getIndexAttr(origType.getShape()[0]), rewriter.getIndexAttr(origType.getShape()[1])};
      SmallVector<OpFoldResult> strides{rewriter.getIndexAttr(1), rewriter.getIndexAttr(1)};
      
      Value subview = rewriter.create<memref::SubViewOp>(loc, alloc, offsets, sizes, strides);
      rewriter.create<memref::CopyOp>(loc, original, subview);
      return alloc;
    };

    Value aPadded = createPaddedBuffer(op.getDpsInputOperand(0)->get(), aType, mPad, kPad);
    Value bPadded = createPaddedBuffer(op.getDpsInputOperand(1)->get(), bType, kPad, nPad);

    auto cPadType = MemRefType::get({mPad, nPad}, cType.getElementType());
    Value cAlloc = rewriter.create<memref::AllocOp>(loc, cPadType);
    
    Value zeroC;
    if (cType.getElementType().isF32()) {
      auto elementType = cast<FloatType>(cType.getElementType());
      zeroC = rewriter.create<arith::ConstantFloatOp>(loc, elementType, APFloat(0.0f));
    } else {
      zeroC = rewriter.create<arith::ConstantIntOp>(loc, 0, cType.getElementType().getIntOrFloatBitWidth());
    }
    rewriter.create<linalg::FillOp>(loc, zeroC, cAlloc);

    auto newMatmul = rewriter.create<linalg::MatmulOp>(loc, ValueRange{aPadded, bPadded}, ValueRange{cAlloc});
    if (op->hasAttr("__internal_linalg_transform__")) {
      newMatmul->setAttr("__internal_linalg_transform__", op->getAttr("__internal_linalg_transform__"));
    }
    newMatmul->setAttr("static_padded", rewriter.getUnitAttr());

    SmallVector<OpFoldResult> offsetsC{rewriter.getIndexAttr(0), rewriter.getIndexAttr(0)};
    SmallVector<OpFoldResult> sizesC{rewriter.getIndexAttr(M), rewriter.getIndexAttr(N)};
    SmallVector<OpFoldResult> stridesC{rewriter.getIndexAttr(1), rewriter.getIndexAttr(1)};
    Value cSubview = rewriter.create<memref::SubViewOp>(loc, cAlloc, offsetsC, sizesC, stridesC);
    
    rewriter.create<memref::CopyOp>(loc, cSubview, op.getDpsInitOperand(0)->get());

    rewriter.eraseOp(op);
    return success();
  }
};

struct StaticPadGemmOpPass : public PassWrapper<StaticPadGemmOpPass, OperationPass<ModuleOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(StaticPadGemmOpPass)

  StaticPadGemmOpPass() = default;
  StaticPadGemmOpPass(const FX1StaticPadGemmOpOptions &options) {
    tileSize = options.tileSize;
  }
  StaticPadGemmOpPass(const StaticPadGemmOpPass &pass) : PassWrapper(pass) {}

  void getDependentDialects(DialectRegistry &registry) const override {
    registry.insert<linalg::LinalgDialect, memref::MemRefDialect, arith::ArithDialect>();
  }

  StringRef getArgument() const final { return "static-pad-gemm-op"; }
  StringRef getDescription() const final { return "Pad GEMM operands to static multiples of tile size."; }

  Option<int> tileSize{*this, "tile-size", llvm::cl::desc("Tile size to pad to"), llvm::cl::init(32)};

  void runOnOperation() override {
    MLIRContext *context = &getContext();
    int effectiveTileSize = tileSize;
    if (auto hwAttr = getOperation()->getAttrOfType<DictionaryAttr>(npu_mlir::kHWConfigAttr)) {
      if (auto ts = hwAttr.getAs<IntegerAttr>("tile_size")) {
        effectiveTileSize = ts.getInt();
      }
    }
    RewritePatternSet patterns(context);
    patterns.add<PadGemmPattern>(context, effectiveTileSize);
    if (failed(applyPatternsGreedily(getOperation(), std::move(patterns))))
      signalPassFailure();
  }
};

} // namespace

namespace mlir {
std::unique_ptr<OperationPass<ModuleOp>> createStaticPadGemmOpPass() {
  return std::make_unique<StaticPadGemmOpPass>();
}
std::unique_ptr<OperationPass<ModuleOp>> createStaticPadGemmOpPass(const FX1StaticPadGemmOpOptions &options) {
  return std::make_unique<StaticPadGemmOpPass>(options);
}
} // namespace mlir
