//===- TilingAttrs.h - Per-op tiling attribute names -----------*- C++ -*-===//
//
// Discardable attributes attached by --compute-tile-sizes to each GEMM anchor
// (linalg.matmul tagged __internal_linalg_transform__ = "ACCELERATE") and
// consumed by --test-generic-to-fx1 to tile every op with its own sizes.
// Values are ArrayAttr of IntegerAttr, 3 entries [M, N, K] in the op's loop
// order (m, n, k).
//
//===----------------------------------------------------------------------===//
#pragma once

#include "llvm/ADT/StringRef.h"

namespace npu_mlir {

/// MEM -> SRAM (single on-chip tier) tile for this op: [Ms, Ns, 0].
inline constexpr llvm::StringLiteral kOpSramTileSizesAttr =
    "npu_mlir.sram_tile_sizes";

/// SRAM -> systolic array tile for this op: [tile, tile, K_op].
inline constexpr llvm::StringLiteral kOpAccelTileSizesAttr =
    "npu_mlir.accel_tile_sizes";

} // namespace npu_mlir
