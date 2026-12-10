#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "../NSMEmitContext.h"

namespace npu_mlir {

void emitRichGemmSlices(mlir::accel::ComputeOp computeOp, NSMEmitContext &ctx,
                        const RichPlan &plan, int64_t M, int64_t K, int64_t OC,
                        bool is_conv2d = false, int32_t z_in = 0,
                        uint32_t skipTensorIdx = UINT32_MAX);

} // namespace npu_mlir
