#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitConv2D(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx,
                uint64_t tile_bytes, uint32_t sa_tile, uint64_t out_channel_idx,
                uint32_t skipTensorIdx = UINT32_MAX);

} // namespace npu_mlir
