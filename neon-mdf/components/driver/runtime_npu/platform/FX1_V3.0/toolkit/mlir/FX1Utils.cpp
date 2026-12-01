//===- FX1Utils.cpp - Shared functions during conversions --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "device/VP_FX1_V2.0/toolkit/mlir/FX1Utils.h"
#include "mlir/Dialect/Linalg/Transforms/Transforms.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "llvm/Support/raw_ostream.h"
#include <optional>

using namespace mlir;
using namespace mlir::linalg;

const StringLiteral kLinalgTransformMarker = "__internal_linalg_transform__";

// Implement FX1LinalgTransformationFilter
mlir::linalg::FX1LinalgTransformationFilter::FX1LinalgTransformationFilter(
    ArrayRef<StringAttr> matchDisjunction, std::optional<StringAttr> replacement)
    : matchDisjunction(matchDisjunction.begin(), matchDisjunction.end()),
      replacement(replacement), matchByDefault(false) {}

mlir::linalg::FX1LinalgTransformationFilter::FX1LinalgTransformationFilter(
    const FilterFunction &f, ArrayRef<StringAttr> matchDisjunction,
    std::optional<StringAttr> replacement)
    : filters(1, f),
      matchDisjunction(matchDisjunction.begin(), matchDisjunction.end()),
      replacement(replacement), matchByDefault(false) {}

LogicalResult mlir::linalg::FX1LinalgTransformationFilter::checkAndNotify(
    PatternRewriter &rewriter, Operation *op) const {
  if (llvm::any_of(filters,
                   [&](const FilterFunction &f) { return failed(f(op)); }))
    return failure();

  auto attr = op->getAttrOfType<StringAttr>(kLinalgTransformMarker);

  if (!attr) {
    if (matchByDefault)
      return success();
    return rewriter.notifyMatchFailure(
        op, "does not have the Linalg transform marker");
  }

  if (matchDisjunction.empty())
    return success();

  for (auto filter : matchDisjunction)
    if (attr == filter)
      return success();

  return rewriter.notifyMatchFailure(
      op, "does not have any filter from disjunction");
}

void mlir::linalg::FX1LinalgTransformationFilter::
    replaceFX1LinalgTransformationFilter(PatternRewriter &rewriter,
                                      Operation *op) const {
  if (replacement)
    op->setAttr(kLinalgTransformMarker, replacement.value());
  else
    op->removeAttr(kLinalgTransformMarker);
}

bool mlir::linalg::FX1LinalgTransformationFilter::hasReplacementFilter(
    Operation *op) const {
  if (!replacement)
    return false;
  auto attr = op->getAttrOfType<StringAttr>(kLinalgTransformMarker);
  return attr && attr == replacement.value();
}

// Implement FX1FilteredLinalgGeneralizationPattern
LogicalResult mlir::linalg::FX1FilteredLinalgGeneralizationPattern::matchAndRewrite(
    LinalgOp op, PatternRewriter &rewriter) const {
  if (failed(filter.checkAndNotify(rewriter, op)))
    return failure();
  FailureOr<GenericOp> genericOp = generalizeNamedOp(rewriter, op);
  if (failed(genericOp))
    return failure();
  filter.replaceFX1LinalgTransformationFilter(rewriter, *genericOp);
  return success();
}

// Implement FX1LinalgTilingPattern
LogicalResult mlir::linalg::FX1LinalgTilingPattern::matchAndRewrite(
    LinalgOp op, PatternRewriter &rewriter) const {
  if (failed(filter.checkAndNotify(rewriter, op)))
    return failure();

  FailureOr<TiledLinalgOp> res = tileLinalgOp(rewriter, op, options);
  if (failed(res))
    return failure();

  // Clear filter to stop recursive pattern application.
  // This must be done here to properly propagate to peeling branches.
  filter.replaceFX1LinalgTransformationFilter(rewriter, res->op);

  if (res->tensorResults.empty())
    rewriter.eraseOp(op);
  else
    rewriter.replaceOp(op, res->tensorResults);

  return success();
}

// Implement FX1GenericOpInterchangePattern
LogicalResult mlir::linalg::FX1GenericOpInterchangePattern::matchAndRewrite(
    GenericOp genericOp, PatternRewriter &rewriter) const {
  if (failed(filter.checkAndNotify(rewriter, genericOp)))
    return failure();

  FailureOr<GenericOp> transformedOp =
      interchangeGenericOp(rewriter, genericOp, interchangeVector);
  if (failed(transformedOp))
    return failure();

  filter.replaceFX1LinalgTransformationFilter(rewriter, *transformedOp);
  return success();
}

struct LinalgOpChangeFilterPattern
    : public OpInterfaceRewritePattern<LinalgOp> {
  LinalgOpChangeFilterPattern(
      MLIRContext *context,
      FX1LinalgTransformationFilter f = FX1LinalgTransformationFilter(),
      PatternBenefit benefit = 1)
      : OpInterfaceRewritePattern<LinalgOp>(context, benefit),
        filter(std::move(f)) {}

  LinalgOpChangeFilterPattern(
      StringRef opName, MLIRContext *context,
      FX1LinalgTransformationFilter f = FX1LinalgTransformationFilter(),
      PatternBenefit benefit = 1)
      : OpInterfaceRewritePattern<LinalgOp>(context, benefit),
        filter(f.addOpNameFilter(opName)) {}

  LogicalResult matchAndRewrite(LinalgOp op,
                                PatternRewriter &rewriter) const override {
    if (failed(filter.checkAndNotify(rewriter, op)))
      return failure();
    rewriter.modifyOpInPlace(op, [&]() {
      filter.replaceFX1LinalgTransformationFilter(rewriter, op);
    });
    return success();
  }

private:
  /// LinalgTransformMarker handles special attribute manipulations.
  FX1LinalgTransformationFilter filter;
};

/// Tiles a LinalgOp with sizes read from an attribute on the op itself
/// (per-op tiling). Falls back to `defaultSizes` when the attribute is
/// missing or empty. All-zero / empty sizes only advance the marker.
struct FX1PerOpTilingPattern : public OpInterfaceRewritePattern<LinalgOp> {
  FX1PerOpTilingPattern(MLIRContext *context, StringRef sizesAttrName,
                        SmallVector<int64_t, 3> defaultSizes,
                        FX1LinalgTransformationFilter f,
                        PatternBenefit benefit = 1)
      : OpInterfaceRewritePattern<LinalgOp>(context, benefit),
        filter(std::move(f)), sizesAttrName(sizesAttrName.str()),
        defaultSizes(std::move(defaultSizes)) {}

  LogicalResult matchAndRewrite(LinalgOp op,
                                PatternRewriter &rewriter) const override {
    if (!isa<GenericOp>(op.getOperation()))
      return failure();
    if (failed(filter.checkAndNotify(rewriter, op)))
      return failure();

    SmallVector<int64_t, 3> sizes = defaultSizes;
    if (auto arr = op->getAttrOfType<ArrayAttr>(sizesAttrName)) {
      if (!arr.empty()) {
        sizes.clear();
        for (Attribute a : arr)
          sizes.push_back(cast<IntegerAttr>(a).getInt());
      }
    }

    if (llvm::all_of(sizes, [](int64_t s) { return s == 0; })) {
      rewriter.modifyOpInPlace(op, [&]() {
        filter.replaceFX1LinalgTransformationFilter(rewriter, op);
      });
      return success();
    }

    FailureOr<TiledLinalgOp> res = tileLinalgOp(
        rewriter, op, LinalgTilingOptions().setTileSizes(sizes));
    if (failed(res))
      return failure();

    // Clear filter to stop recursive pattern application.
    filter.replaceFX1LinalgTransformationFilter(rewriter, res->op);

    if (res->tensorResults.empty())
      rewriter.eraseOp(op);
    else
      rewriter.replaceOp(op, res->tensorResults);
    return success();
  }

private:
  FX1LinalgTransformationFilter filter;
  std::string sizesAttrName;
  SmallVector<int64_t, 3> defaultSizes;
};

static void addTilingPatternToSet(RewritePatternSet &patterns, MLIRContext *ctx,
                                  const StringRef &srcAttrName,
                                  const StringRef &dstAttrName,
                                  const SmallVector<unsigned> &tileSizes) {

  // create SmallVector of int64_t from tileSizes
  SmallVector<int64_t, 4> tileSizesInt64;
  for (auto ts : tileSizes) {
    tileSizesInt64.push_back(ts);
  }
  // create a ArrayRef<int64_t> from tileSizes
  ArrayRef<int64_t> tileSizesRef(tileSizesInt64);

  patterns.add<FX1LinalgTilingPattern>(
      GenericOp::getOperationName(), ctx,
      LinalgTilingOptions().setTileSizes(tileSizesRef),
      FX1LinalgTransformationFilter(StringAttr::get(ctx, srcAttrName),
                                 StringAttr::get(ctx, dstAttrName)));
}

static void addTilingPatternToSet(RewritePatternSet &patterns, MLIRContext *ctx,
                                  const StringRef &srcAttrName,
                                  const StringRef &dstAttrName,
                                  const unsigned &tsd0, const unsigned &tsd1,
                                  const unsigned &tsd2) {
  addTilingPatternToSet(patterns, ctx, srcAttrName, dstAttrName,
                        SmallVector<unsigned>{tsd0, tsd1, tsd2});
}

/// Linalg transform marker for the single on-chip memory tier of FX1.
/// SAURIA V4.6 has one SRAM tier (SRAM A/B/C, NPU_V4.6_INTEGRATION.md
/// "Built Instance") in front of the systolic array, so tiling is
/// MEM -> SRAM -> GENACCEL. There are no L2/L1 cache levels.
static constexpr StringLiteral kSramTierMarker = "SRAM";

/// Returns the [M, N, K] tile for the SRAM tier, or std::nullopt when no tile
/// sizes were provided. Legacy multi-level lists (6 or 9 values from
/// number-of-caches=2/3) are reduced to their innermost triple, i.e. the level
/// adjacent to the accelerator.
std::optional<SmallVector<unsigned, 3>>
mlir::getSramTierTileSizes(const FX1AccelTransformationOptions &options) {
  const std::vector<unsigned> &ts = options.tileSizes;
  if (ts.empty())
    return std::nullopt;
  if (ts.size() % 3 != 0) {
    llvm::errs() << "warning: tile-sizes must be [M,N,K] for the FX1 SRAM "
                    "tier; got " << ts.size() << " values, SRAM tiling skipped\n";
    return std::nullopt;
  }
  size_t base = ts.size() - 3;
  if (base > 0)
    llvm::errs() << "warning: " << ts.size() / 3
                 << "-level tile-sizes given; FX1 has a single SRAM tier, "
                    "using the innermost level ["
                 << ts[base] << "," << ts[base + 1] << "," << ts[base + 2]
                 << "]\n";
  return SmallVector<unsigned, 3>{ts[base], ts[base + 1], ts[base + 2]};
}

void mlir::populateCommonLinalgTransformationPatterns(
    RewritePatternSet &patterns, const FX1AccelTransformationOptions &options) {
  MLIRContext *ctx = patterns.getContext();
  if (options.numberOfCaches > 1)
    llvm::errs() << "warning: number-of-caches=" << options.numberOfCaches
                 << " ignored; FX1 has a single SRAM tier (A/B/C)\n";

  // Triggers on operations with kLinagTransformMarker set to "GENERALIZE"
  patterns.add<FX1FilteredLinalgGeneralizationPattern>(
      ctx, FX1LinalgTransformationFilter(StringAttr::get(ctx, "GENERALIZE"),
                                      StringAttr::get(ctx, "ANNOTATE")));

  // ANNOTATE to INTERCHANGE is performed by custom pattern

  // Perform loop interchange with FX1GenericOpInterchangePattern
  // This only correctly interchanges loops for GenericOps, thus
  // generalization must be done prior to this step.
  if (options.loopPermutation.size() > 0) {
    patterns.add<FX1GenericOpInterchangePattern>(
        ctx, options.loopPermutation,
        FX1LinalgTransformationFilter(StringAttr::get(ctx, "INTERCHANGE"),
                                   StringAttr::get(ctx, "MEM")));
  } else {
    // Simply add a pattern to change the attribute
    patterns.add<LinalgOpChangeFilterPattern>(
        GenericOp::getOperationName(), ctx,
        FX1LinalgTransformationFilter(StringAttr::get(ctx, "INTERCHANGE"),
                                   StringAttr::get(ctx, "MEM")));
  }

  // MEM -> SRAM: single on-chip tier (SRAM A/B/C). Per-op sizes come from
  // the op's kFX1OpTileSizesAttr (resolved in the annotate step); the
  // options-derived triple is only the default for ops without it.
  SmallVector<int64_t, 3> defaultSram;
  if (auto sramTile = getSramTierTileSizes(options))
    defaultSram = {(*sramTile)[0], (*sramTile)[1], (*sramTile)[2]};
  patterns.add<FX1PerOpTilingPattern>(
      ctx, kFX1OpTileSizesAttr, defaultSram,
      FX1LinalgTransformationFilter(StringAttr::get(ctx, "MEM"),
                                 StringAttr::get(ctx, kSramTierMarker)));

  // SRAM -> GENACCEL: accelerator tiling, per op from
  // kFX1OpAccelTileSizesAttr; default from accel-tile-sizes / accel-tile-size.
  SmallVector<int64_t, 3> defaultAccel;
  if (options.accelSizes.size() > 0) {
    assert(options.accelSizes.size() == 3 && "please provide 3 tile sizes");
    defaultAccel = {options.accelSizes[0], options.accelSizes[1],
                    options.accelSizes[2]};
  } else if (options.accelSize > 1) {
    defaultAccel = {options.accelSize, options.accelSize, options.accelSize};
  } else {
    defaultAccel = {4, 4, 4};
  }
  patterns.add<FX1PerOpTilingPattern>(
      ctx, kFX1OpAccelTileSizesAttr, defaultAccel,
      FX1LinalgTransformationFilter(StringAttr::get(ctx, kSramTierMarker),
                                 StringAttr::get(ctx, "GENACCEL")));
}

/// Apply tiling patterns to GenericOps with the correct attribute
void mlir::applyPatterns(func::FuncOp funcOp,
                         const FX1AccelTransformationOptions &options) {
  MLIRContext *ctx = funcOp.getContext();
  if (options.numberOfCaches > 1)
    llvm::errs() << "warning: number-of-caches=" << options.numberOfCaches
                 << " ignored; FX1 has a single SRAM tier (A/B/C)\n";
  RewritePatternSet patterns(ctx);

  // Triggers on operations with kLinagTransformMarker set to "GENERALIZE"
  patterns.add<FX1FilteredLinalgGeneralizationPattern>(
      ctx, FX1LinalgTransformationFilter(StringAttr::get(ctx, "GENERALIZE"),
                                      StringAttr::get(ctx, "INTERCHANGE")));

  // Perform loop interchange with FX1GenericOpInterchangePattern
  // This only correctly interchanges loops for GenericOps, thus
  // generalization must be done prior to this step.
  if (options.loopPermutation.size() > 0) {
    patterns.add<FX1GenericOpInterchangePattern>(
        ctx, options.loopPermutation,
        FX1LinalgTransformationFilter(StringAttr::get(ctx, "INTERCHANGE"),
                                   StringAttr::get(ctx, "MEM")));
  } else {
    // add pattern to change attribute
    patterns.add<LinalgOpChangeFilterPattern>(
        GenericOp::getOperationName(), ctx,
        FX1LinalgTransformationFilter(StringAttr::get(ctx, "INTERCHANGE"),
                                   StringAttr::get(ctx, "MEM")));
  }

  // MEM -> SRAM: single on-chip tier (SRAM A/B/C).
  if (auto sramTile = getSramTierTileSizes(options)) {
    addTilingPatternToSet(patterns, ctx, "MEM", kSramTierMarker,
                          (*sramTile)[0], (*sramTile)[1], (*sramTile)[2]);
  } else {
    // If no tile sizes were selected, fallback to square of accelSize
    int fallbackTileSize = options.accelSize > 0 ? options.accelSize * options.accelSize : 4096;
    addTilingPatternToSet(patterns, ctx, "MEM", kSramTierMarker,
                          fallbackTileSize, fallbackTileSize, fallbackTileSize);
  }

  // SRAM -> GENACCEL: accelerator tiling
  if (options.accelSize > 1) {
    patterns.add<FX1LinalgTilingPattern>(
        GenericOp::getOperationName(), ctx,
        LinalgTilingOptions().setTileSizes(
            {options.accelSize, options.accelSize, options.accelSize}),
        FX1LinalgTransformationFilter(StringAttr::get(ctx, kSramTierMarker),
                                   StringAttr::get(ctx, "GENACCEL")));

  } else {
    patterns.add<FX1LinalgTilingPattern>(
        GenericOp::getOperationName(), ctx,
        LinalgTilingOptions().setTileSizes({4, 4, 4}),
        FX1LinalgTransformationFilter(StringAttr::get(ctx, kSramTierMarker),
                                   StringAttr::get(ctx, "GENACCEL")));
  }

  (void)applyPatternsGreedily(funcOp, std::move(patterns));
}

void FX1AccelTransformationOptions::dump() const {
  llvm::errs() << "accelSize: " << accelSize << "\n"
               << "dmaAddress\t\t " << dmaAddress << "\n"
               << "dmaInputAddress\t\t " << dmaInputAddress << "\n"
               << "dmaInputBufferSize\t " << dmaInputBufferSize << "\n"
               << "dmaOutputAddress\t " << dmaOutputAddress << "\n"
               << "dmaOutputBufferSize\t " << dmaOutputBufferSize << "\n"
               << "flowCpuAcc\t\t " << flowCpuAcc << "\n"
               << "numberOfCaches\t\t " << numberOfCaches
               << "\n"
               // << "cacheSizes\t\t " << cacheSizes << "\n"
               // << "tileSizes\t\t " << tileSizes << "\n"
               << "elementSize\t\t " << elementSize
               << "\n"
               // << "loopPermutation\t\t " << loopPermutation << "\n"
               << "anchorFuncName\t\t " << anchorFuncName << "\n"
               << "anchorOpName\t\t " << anchorOpName << "\n"
               << "opcodeMap\t\t " << opcodeMap << "\n"
               << "initFlow\t\t " << initFlow << "\n"
               << "opcodeFlow\t\t " << opcodeFlow << "\n";
}