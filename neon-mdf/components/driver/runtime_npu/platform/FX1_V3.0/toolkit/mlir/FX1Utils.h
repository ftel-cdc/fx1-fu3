#include "mlir/Dialect/Linalg/Transforms/Transforms.h"
#pragma once
#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include <vector>
#include <string>
#include <optional>
#include "llvm/ADT/StringRef.h"

namespace mlir {

struct FX1AccelTransformationOptions {
  int accelSize = 4;
  std::vector<unsigned> accelSizes;
  int dmaAddress = 0;
  int dmaInputAddress = 0;
  int dmaInputBufferSize = 0;
  int dmaOutputAddress = 0;
  int dmaOutputBufferSize = 0;
  bool flowCpuAcc = false;
  // Ignored by the FX1 tiling (single SRAM tier); values != 1 only warn.
  int numberOfCaches = 0;
  std::vector<unsigned> cacheSizes;
  // [M, N, K] tile for the MEM -> SRAM tier. Legacy 6/9-value lists are
  // reduced to their innermost triple.
  std::vector<unsigned> tileSizes;
  // True when tileSizes / accelSizes came from the command line (explicit
  // override for every op); false when filled from npu_mlir.hw_config.
  bool tileSizesFromCli = false;
  bool accelSizesFromCli = false;
  int elementSize = 0;
  std::vector<unsigned> loopPermutation;
  std::string anchorFuncName = "";
  std::string anchorOpName = "";
  std::string anchorFilterName = "";
  std::string opcodeMap = "";
  std::string initFlow = "";
  std::string opcodeFlow = "";
  int aBufferSize = 0;
  int bBufferSize = 0;
  std::vector<unsigned> accOnCpu;
  bool enableHoistRecv = false;
  bool enableFullInSRAM = false;
  bool enableDoubleBuffer = false;

  void dump() const;
};

/// Per-op resolved tile-size attributes written by the annotate step of
/// --test-generic-to-fx1 and read by the tiling patterns. [M, N, K].
inline constexpr llvm::StringLiteral kFX1OpTileSizesAttr = "accel_tile_sizes";
inline constexpr llvm::StringLiteral kFX1OpAccelTileSizesAttr =
    "accel_accel_tile_sizes";

namespace linalg {

class FX1LinalgTransformationFilter {
public:
  explicit FX1LinalgTransformationFilter(ArrayRef<StringAttr> matchDisjunction = {}, std::optional<StringAttr> replacement = std::nullopt);
  using FilterFunction = std::function<LogicalResult(Operation *)>;
  FX1LinalgTransformationFilter(const FilterFunction &f, ArrayRef<StringAttr> matchDisjunction = {}, std::optional<StringAttr> replacement = std::nullopt);
  LogicalResult checkAndNotify(PatternRewriter &rewriter, Operation *op) const;
  void replaceFX1LinalgTransformationFilter(PatternRewriter &rewriter, Operation *op) const;
  bool hasReplacementFilter(Operation *op) const;
  FX1LinalgTransformationFilter &addOpNameFilter(StringRef opName) { return *this; }
private:
  SmallVector<FilterFunction> filters;
  SmallVector<StringAttr> matchDisjunction;
  std::optional<StringAttr> replacement;
  bool matchByDefault;
};

struct FX1FilteredLinalgGeneralizationPattern : public OpInterfaceRewritePattern<LinalgOp> {
  FX1FilteredLinalgGeneralizationPattern(MLIRContext *context, FX1LinalgTransformationFilter f = FX1LinalgTransformationFilter(), PatternBenefit benefit = 1) : OpInterfaceRewritePattern<LinalgOp>(context, benefit), filter(std::move(f)) {}
  LogicalResult matchAndRewrite(LinalgOp op, PatternRewriter &rewriter) const override;
private:
  FX1LinalgTransformationFilter filter;
};

struct FX1LinalgTilingPattern : public OpInterfaceRewritePattern<LinalgOp> {
  FX1LinalgTilingPattern(StringRef opName, MLIRContext *context, LinalgTilingOptions options, FX1LinalgTransformationFilter f = FX1LinalgTransformationFilter(), PatternBenefit benefit = 1) : OpInterfaceRewritePattern<LinalgOp>(context, benefit), filter(std::move(f)), options(std::move(options)) {}
  LogicalResult matchAndRewrite(LinalgOp op, PatternRewriter &rewriter) const override;
private:
  FX1LinalgTransformationFilter filter;
  LinalgTilingOptions options;
};

struct FX1GenericOpInterchangePattern : public OpRewritePattern<GenericOp> {
  FX1GenericOpInterchangePattern(MLIRContext *context, ArrayRef<unsigned> interchangeVector, FX1LinalgTransformationFilter f = FX1LinalgTransformationFilter(), PatternBenefit benefit = 1) : OpRewritePattern<GenericOp>(context, benefit), filter(std::move(f)), interchangeVector(interchangeVector.begin(), interchangeVector.end()) {}
  LogicalResult matchAndRewrite(GenericOp genericOp, PatternRewriter &rewriter) const override;
private:
  FX1LinalgTransformationFilter filter;
  SmallVector<unsigned, 4> interchangeVector;
};

} // namespace linalg

void populateCommonLinalgTransformationPatterns(RewritePatternSet &patterns, const FX1AccelTransformationOptions &options);
void applyPatterns(func::FuncOp funcOp, const FX1AccelTransformationOptions &options);

/// SRAM-tier [M, N, K] tile from options.tileSizes (legacy 6/9-value lists
/// reduced to the innermost triple), or std::nullopt when not provided.
std::optional<SmallVector<unsigned, 3>>
getSramTierTileSizes(const FX1AccelTransformationOptions &options);

} // namespace mlir
