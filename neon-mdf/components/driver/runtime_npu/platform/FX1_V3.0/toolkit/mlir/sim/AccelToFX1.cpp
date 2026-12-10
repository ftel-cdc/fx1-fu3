//===- AccelToFX1.cpp - Convert Accel to FX1 calls --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements lowering of Accel to FX1 calls
//
//===----------------------------------------------------------------------===//

#include "npu_mlir/Support/TargetContract.h"
#include "mlir/Pass/Pass.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/AccelToFX1.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "mlir/Dialect/Affine/IR/AffineOps.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/IR/BuiltinDialect.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Transforms/DialectConversion.h"

namespace mlir {
#define GEN_PASS_DECL_CONVERTACCELTOFX1
#define GEN_PASS_DEF_CONVERTACCELTOFX1
#include "VPFX1V2Passes.h.inc"
} // namespace mlir

//===----------------------------------------------------------------------===//
// FX1 Runtime C API declaration.
//===----------------------------------------------------------------------===//
static constexpr const char *kDmaInit = "dma_init";
static constexpr const char *kDmaFree = "dma_free";
static constexpr const char *kCopyToInbufferF32 = "copy_to_inbuffer_f32";
static constexpr const char *kCopyFromOutbufferF32 = "copy_from_outbuffer_f32";
static constexpr const char *kCopyToInbufferI32 = "copy_to_inbuffer_i32";
static constexpr const char *kCopyFromOutbufferI32 = "copy_from_outbuffer_i32";
static constexpr const char *kDmaStartSend = "dma_start_send";
static constexpr const char *kDmaWaitSend = "dma_wait_send";
static constexpr const char *kDmaStartRecv = "dma_start_recv";
static constexpr const char *kDmaWaitRecv = "dma_wait_recv";

using namespace mlir;

class InitDMAToFX1Call : public OpRewritePattern<accel::InitDMAOp> {
public:
  using OpRewritePattern<accel::InitDMAOp>::OpRewritePattern;

  LogicalResult matchAndRewrite(accel::InitDMAOp op,
                                PatternRewriter &rewriter) const override {

    auto module = SymbolTable::getNearestSymbolTable(op);

    auto name = kDmaInit;
    auto opFunc = dyn_cast_or_null<SymbolOpInterface>(
        SymbolTable::lookupSymbolIn(module, name));
    // Forward declare function if it hasn't already been
    if (!opFunc) { // TODO: Check dma_free
      OpBuilder::InsertionGuard guard(rewriter);
      rewriter.setInsertionPointToStart(&module->getRegion(0).front());

      MLIRContext *ctx = rewriter.getContext();
      Location uLoc = rewriter.getUnknownLoc();
      Type intTy = rewriter.getI32Type();
      FunctionType fType;

      fType = FunctionType::get(ctx, {intTy, intTy, intTy, intTy, intTy}, {});
      rewriter.create<func::FuncOp>(uLoc, name, fType).setPrivate();

      fType = FunctionType::get(ctx, {}, {});
      rewriter.create<func::FuncOp>(uLoc, kDmaFree, fType).setPrivate();
    }
    assert(isa<FunctionOpInterface>(SymbolTable::lookupSymbolIn(module, name)));

    rewriter.replaceOpWithNewOp<func::CallOp>(op, name, /*TODO no type?*/ TypeRange(),
                                         op->getOperands());
    // TODO: this may create several DMA frees, but only one is needed
    rewriter.setInsertionPoint(op->getBlock()->getTerminator());
    rewriter.create<func::CallOp>(rewriter.getUnknownLoc(), kDmaFree,
                             /*TODO no type?*/ TypeRange(), ValueRange());

    return success();
  }
};

// Forward declare functions for SendOp
static void fwdDeclareSendFuncs(PatternRewriter &rewriter, Operation *module,
                                Type intTy, Type mrTy) {

  // TODO: Name has to match memref type
  // TODO: This is giving the i32 name but memref may be f32
  auto name = kCopyToInbufferI32;
  auto opFunc = dyn_cast_or_null<SymbolOpInterface>(
      SymbolTable::lookupSymbolIn(module, name));
  if (!opFunc) { // TODO: check for the other function names
    OpBuilder::InsertionGuard guard(rewriter);
    rewriter.setInsertionPointToStart(&module->getRegion(0).front());

    MLIRContext *ctx = rewriter.getContext();
    Location uLoc = rewriter.getUnknownLoc();
    FunctionType fType;

    fType = FunctionType::get(ctx, {mrTy, intTy}, {intTy});
    rewriter.create<func::FuncOp>(uLoc, name, fType).setPrivate();

    fType = FunctionType::get(ctx, {intTy, intTy}, {intTy});
    rewriter.create<func::FuncOp>(uLoc, kDmaStartSend, fType).setPrivate();

    fType = FunctionType::get(ctx, {}, {});
    rewriter.create<func::FuncOp>(uLoc, kDmaWaitSend, fType).setPrivate();
  }
  assert(isa<FunctionOpInterface>(SymbolTable::lookupSymbolIn(module, name)));
}

// Forward declare functions for RecvOp
static void fwdDeclareRecvFuncs(PatternRewriter &rewriter, Operation *module,
                                Type intTy, Type mrTy) {
  auto name = kCopyFromOutbufferI32;
  auto opFunc = dyn_cast_or_null<SymbolOpInterface>(
      SymbolTable::lookupSymbolIn(module, name));
  if (!opFunc) { // TODO: check for the other function names
    OpBuilder::InsertionGuard guard(rewriter);
    rewriter.setInsertionPointToStart(&module->getRegion(0).front());

    MLIRContext *ctx = rewriter.getContext();
    Location uLoc = rewriter.getUnknownLoc();
    FunctionType fType;

    fType = FunctionType::get(ctx, {mrTy, intTy}, {intTy});
    rewriter.create<func::FuncOp>(uLoc, name, fType).setPrivate();

    fType = FunctionType::get(ctx, {intTy, intTy}, {intTy});
    rewriter.create<func::FuncOp>(uLoc, kDmaStartRecv, fType).setPrivate();

    fType = FunctionType::get(ctx, {}, {});
    rewriter.create<func::FuncOp>(uLoc, kDmaWaitRecv, fType).setPrivate();
  }
  assert(isa<FunctionOpInterface>(SymbolTable::lookupSymbolIn(module, name)));
}

// Create ops to get number of elements in dynamic sized SubViewOp
static Value getNumElements(PatternRewriter &rewriter, Location loc,
                            Value memrefVal, MemRefType inputType,
                            Type intTy) {
  Value nElements;

  SmallVector<Value, 4> sizes;
  for (unsigned idx = 0; idx < inputType.getRank(); ++idx) {
    if (inputType.isDynamicDim(idx)) {
      Value dimIdx = rewriter.create<arith::ConstantIndexOp>(loc, idx);
      Value dimSize = rewriter.create<memref::DimOp>(loc, memrefVal, dimIdx);
      Value dimSizeI32 = rewriter.create<arith::IndexCastOp>(loc, intTy, dimSize);
      sizes.push_back(dimSizeI32);
    } else {
      int64_t staticSize = inputType.getDimSize(idx);
      Value dimSizeI32 = rewriter.create<arith::ConstantOp>(
          loc, IntegerAttr::get(intTy, staticSize));
      sizes.push_back(dimSizeI32);
    }
  }

  // Create as many arith::MulIOps as needed to calculate # of elements
  nElements = sizes[0];
  for (unsigned i = 1; i < sizes.size(); ++i) {
    nElements = rewriter.create<arith::MulIOp>(loc, nElements, sizes[i]);
  }
  return nElements;
}

class SendToFX1Call : public OpRewritePattern<accel::SendOp> {
public:
  using OpRewritePattern<accel::SendOp>::OpRewritePattern;

  LogicalResult matchAndRewrite(accel::SendOp op,
                                PatternRewriter &rewriter) const override {

    auto module = SymbolTable::getNearestSymbolTable(op);
    Location loc = op->getLoc();

    auto name = kCopyToInbufferI32;

    Type intTy = rewriter.getI32Type();
    Value input = op.getInput();
    auto inputType = mlir::dyn_cast_or_null<MemRefType>(input.getType());
    if (!inputType) {
      llvm::errs() << "SendToFX1Call failed: inputType is null\n";
      return failure();
    }
    
    if (inputType.getRank() != 2) {
      llvm::errs() << "SendToFX1Call failed: inputType rank is not 2\n";
      return failure();
    }

    auto myType = inputType.getElementType();
    Type mrTy = UnrankedMemRefType::get(myType, 0);

    fwdDeclareSendFuncs(rewriter, module, intTy, mrTy);

    Value initOffset = op.getOffsetValue();
    if (!initOffset) {
      initOffset =
          rewriter.create<arith::ConstantOp>(loc, IntegerAttr::get(intTy, 0)).getResult();
    }

    // Allocate contiguous tile buffer for hardware DMA
    int64_t tileSize = 64; // default
    if (auto hwAttr = module->getAttrOfType<DictionaryAttr>(npu_mlir::kHWConfigAttr)) {
      if (auto ts = hwAttr.getAs<IntegerAttr>("tile_size")) {
        tileSize = ts.getInt();
      }
    }
    MemRefType allocType = MemRefType::get({tileSize, tileSize}, myType);
    Value alloc = rewriter.create<memref::AllocOp>(loc, allocType);

    // Fill with zeros
    Value zero;
    if (mlir::isa<mlir::FloatType>(myType)) {
      zero = rewriter.create<arith::ConstantOp>(loc, rewriter.getFloatAttr(myType, 0.0));
    } else {
      zero = rewriter.create<arith::ConstantOp>(loc, rewriter.getIntegerAttr(myType, 0));
    }
    rewriter.create<linalg::FillOp>(loc, ValueRange{zero}, ValueRange{alloc});

    // Create subview of alloc to copy the input into
    SmallVector<Value> dynamicSizes;
    for (unsigned i = 0; i < inputType.getRank(); ++i) {
      if (inputType.isDynamicDim(i)) {
        dynamicSizes.push_back(rewriter.create<memref::DimOp>(loc, input, i));
      }
    }
    
    SmallVector<OpFoldResult> offsets(inputType.getRank(), rewriter.getIndexAttr(0));
    SmallVector<OpFoldResult> strides(inputType.getRank(), rewriter.getIndexAttr(1));
    SmallVector<OpFoldResult> sizes;
    int dynIdx = 0;
    for (unsigned i = 0; i < inputType.getRank(); ++i) {
      if (inputType.isDynamicDim(i)) sizes.push_back(dynamicSizes[dynIdx++]);
      else sizes.push_back(rewriter.getIndexAttr(inputType.getDimSize(i)));
    }
    
    Value allocSubview = rewriter.create<memref::SubViewOp>(loc, alloc, offsets, sizes, strides);
    rewriter.create<memref::CopyOp>(loc, input, allocSubview);

    // Send flow: copy, start, wait
    Value casted = rewriter.create<memref::CastOp>(loc, mrTy, alloc);
    rewriter.create<func::CallOp>(loc, name, intTy,
                            SmallVector<Value, 2>({casted, initOffset}));

    int bitWidth = inputType.getElementTypeBitWidth();

    // The DMA now always copies the full padded 64x64 tile (4096 elements).
    Value nElements = rewriter.create<arith::ConstantOp>(
        loc, IntegerAttr::get(intTy, tileSize * tileSize));

    rewriter.create<func::CallOp>(loc, kDmaStartSend, intTy,
                            SmallVector<Value, 2>({nElements, initOffset}));
    rewriter.create<func::CallOp>(loc, kDmaWaitSend, TypeRange());

    // If many actions are chained, they are placed in order in the DMA,
    // thus the offset is the size of the previous action.
    Value resultOffset = nElements;
    rewriter.replaceOp(op, {resultOffset});

    rewriter.create<memref::DeallocOp>(loc, alloc);

    return success();
  }
};

// Rewrite SendLiteral to a call of kCopyToInbufferI32.
// This could be optimized to transfer the literal directly to the
// DMA buffer instead of going through a temporary memref.
class SendLiteralToFX1Call
    : public OpRewritePattern<accel::SendLiteralOp> {
public:
  using OpRewritePattern<accel::SendLiteralOp>::OpRewritePattern;

  LogicalResult matchAndRewrite(accel::SendLiteralOp op,
                                PatternRewriter &rewriter) const override {

    auto module = SymbolTable::getNearestSymbolTable(op);
    Location loc = op->getLoc();

    // TODO: Name has to match memref type
    auto name = kCopyToInbufferI32;
    Type intTy = rewriter.getI32Type();
    Value opcode = op.getOpcode();

    // Create a memref and store the opcode in it
    auto tmpMrTy = MemRefType::get(/*shape*/ {}, rewriter.getIntegerType(32));
    auto input = rewriter.create<memref::AllocOp>(loc, tmpMrTy);
    rewriter.create<memref::StoreOp>(loc, opcode, input, ValueRange());

    auto inputType = mlir::dyn_cast_or_null<MemRefType>(input.getType());
    if (!inputType)
      return failure();
    auto myType = inputType.getElementType();
    Type mrTy = UnrankedMemRefType::get(myType, 0);

    fwdDeclareSendFuncs(rewriter, module, intTy, mrTy);

    Value initOffset = op.getOffsetValue();
    if (!initOffset) {
      initOffset =
          rewriter.create<arith::ConstantOp>(loc, IntegerAttr::get(intTy, 0)).getResult();
    }

    // Send flow: copy, start, wait
    Value casted = rewriter.create<memref::CastOp>(loc, mrTy, input);
    rewriter.create<func::CallOp>(loc, name, intTy,
                            SmallVector<Value, 2>({casted, initOffset}));

    int numElements = inputType.getNumElements();
    int bitWidth = inputType.getElementTypeBitWidth();
    // int bytes = numElements * bitWidth / 8;

    Value nElements = rewriter.create<arith::ConstantOp>(
        loc, IntegerAttr::get(intTy, numElements));
    rewriter.create<func::CallOp>(loc, kDmaStartSend, intTy,
                            SmallVector<Value, 2>({nElements, initOffset}));
    rewriter.create<func::CallOp>(loc, kDmaWaitSend, TypeRange());

    // Free the temporary memref
    rewriter.create<memref::DeallocOp>(loc, input);

    Value resultOffset =
        rewriter.create<arith::ConstantOp>(loc, IntegerAttr::get(intTy, numElements));
    rewriter.replaceOp(op, {resultOffset});

    return success();
  }
};

class RecvToFX1Call : public OpRewritePattern<accel::RecvOp> {
public:
  using OpRewritePattern<accel::RecvOp>::OpRewritePattern;

  LogicalResult matchAndRewrite(accel::RecvOp op,
                                PatternRewriter &rewriter) const override {

    auto module = SymbolTable::getNearestSymbolTable(op);
    Location loc = op->getLoc();

    // TODO: Name has to match memref type
    auto name = kCopyFromOutbufferI32;
    auto opFunc = dyn_cast_or_null<SymbolOpInterface>(
        SymbolTable::lookupSymbolIn(module, name));

    Type intTy = rewriter.getI32Type();
    Value dst = op.getDst();
    auto inputType = mlir::dyn_cast_or_null<MemRefType>(dst.getType());
    if (!inputType) {
      llvm::errs() << "RecvToFX1Call failed: inputType is null\n";
      return failure();
    }
    
    if (inputType.getRank() != 2) {
      llvm::errs() << "RecvToFX1Call failed: inputType rank is not 2\n";
      return failure();
    }

    auto myType = inputType.getElementType();
    Type mrTy = UnrankedMemRefType::get(myType, 0);

    fwdDeclareRecvFuncs(rewriter, module, intTy, mrTy);

    Value initOffset = op.getOffsetValue();
    if (!initOffset) {
      initOffset =
          rewriter.create<arith::ConstantOp>(loc, IntegerAttr::get(intTy, 0)).getResult();
    }

    // Allocate contiguous tile buffer for hardware DMA to write into
    int64_t tileSize = 64; // default
    if (auto hwAttr = module->getAttrOfType<DictionaryAttr>(npu_mlir::kHWConfigAttr)) {
      if (auto ts = hwAttr.getAs<IntegerAttr>("tile_size")) {
        tileSize = ts.getInt();
      }
    }
    MemRefType allocType = MemRefType::get({tileSize, tileSize}, myType);
    Value alloc = rewriter.create<memref::AllocOp>(loc, allocType);

    // Initialize alloc with 0 to prevent garbage accumulation in padded regions
    Value zero;
    if (mlir::isa<mlir::FloatType>(myType)) {
      zero = rewriter.create<arith::ConstantOp>(loc, rewriter.getFloatAttr(myType, 0.0));
    } else {
      zero = rewriter.create<arith::ConstantOp>(loc, rewriter.getIntegerAttr(myType, 0));
    }
    rewriter.create<linalg::FillOp>(loc, ValueRange{zero}, ValueRange{alloc});

    // Create subview of alloc to extract the valid result and copy to dst
    SmallVector<Value> dynamicSizes;
    for (unsigned i = 0; i < inputType.getRank(); ++i) {
      if (inputType.isDynamicDim(i)) {
        dynamicSizes.push_back(rewriter.create<memref::DimOp>(loc, dst, i));
      }
    }
    
    SmallVector<OpFoldResult> offsets(inputType.getRank(), rewriter.getIndexAttr(0));
    SmallVector<OpFoldResult> strides(inputType.getRank(), rewriter.getIndexAttr(1));
    SmallVector<OpFoldResult> sizes;
    int dynIdx = 0;
    for (unsigned i = 0; i < inputType.getRank(); ++i) {
      if (inputType.isDynamicDim(i)) sizes.push_back(dynamicSizes[dynIdx++]);
      else sizes.push_back(rewriter.getIndexAttr(inputType.getDimSize(i)));
    }
    
    Value allocSubview = rewriter.create<memref::SubViewOp>(loc, alloc, offsets, sizes, strides);
    
    // Copy existing data (e.g. bias) from dst into the subview so it gets accumulated
    rewriter.create<memref::CopyOp>(loc, dst, allocSubview);

    Value casted = rewriter.create<memref::CastOp>(loc, mrTy, alloc);
    int bitWidth = inputType.getElementTypeBitWidth();
    
    // The DMA always writes the full padded 64x64 tile (4096 elements).
    Value nElements = rewriter.create<arith::ConstantOp>(
        loc, IntegerAttr::get(intTy, tileSize * tileSize));

    // Recv flow: start, wait, copy
    rewriter.create<func::CallOp>(loc, kDmaStartRecv, intTy,
                            SmallVector<Value, 2>({nElements, initOffset}));
    rewriter.create<func::CallOp>(loc, kDmaWaitRecv, TypeRange());
    rewriter.create<func::CallOp>(loc, name, intTy,
                            SmallVector<Value, 2>({casted, initOffset}));

    Value resultOffset = nElements;
    rewriter.replaceOp(op, {resultOffset});

    // Copy from the contiguous DMA buffer back to the strided destination and deallocate
    rewriter.create<memref::CopyOp>(loc, allocSubview, dst);
    rewriter.create<memref::DeallocOp>(loc, alloc);

    return success();
  }
};

class ComputeToFX1Call : public OpRewritePattern<accel::ComputeOp> {
public:
  using OpRewritePattern<accel::ComputeOp>::OpRewritePattern;

  LogicalResult matchAndRewrite(accel::ComputeOp op,
                                PatternRewriter &rewriter) const override {
    rewriter.eraseOp(op);
    return success();
  }
};

void mlir::populateAccelToFX1ConversionPatterns(
    RewritePatternSet &patterns) {
  patterns.add<InitDMAToFX1Call>(patterns.getContext());
  patterns.add<SendToFX1Call>(patterns.getContext());
  patterns.add<SendLiteralToFX1Call>(patterns.getContext());
  patterns.add<RecvToFX1Call>(patterns.getContext());
  patterns.add<ComputeToFX1Call>(patterns.getContext());
}

namespace {
struct ConvertAccelToFX1Pass
    : public impl::ConvertAccelToFX1Base<ConvertAccelToFX1Pass> {
  void runOnOperation() override;
};
} // namespace

void ConvertAccelToFX1Pass::runOnOperation() {
  auto module = getOperation();

  RewritePatternSet patterns(&getContext());
  populateAccelToFX1ConversionPatterns(patterns);

  ConversionTarget target(getContext());
  // clang-format off
  target.addLegalDialect<scf::SCFDialect,
                         memref::MemRefDialect, 
                         arith::ArithDialect, 
                         BuiltinDialect,
                         linalg::LinalgDialect,
                         func::FuncDialect>();
  // clang-format on
  target.addIllegalDialect<accel::AccelDialect>();
  if (failed(applyPartialConversion(module, target, std::move(patterns))))
    signalPassFailure();
}

std::unique_ptr<OperationPass<ModuleOp>>
mlir::createConvertAccelToFX1Pass() {
  return std::make_unique<ConvertAccelToFX1Pass>();
}
