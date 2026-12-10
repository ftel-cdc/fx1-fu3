#pragma once

#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "../NSMEmitContext.h"
#include "RichGemmEmitter.h"   // RichPlan, planRichGemm — reused unchanged

namespace npu_mlir {

// Emits a depthwise conv's per-channel M x K x 1 GEMM_FUSED slices, where each
// channel needs its OWN im2col'd input slice (unlike regular conv2d, which
// shares one im2col'd matrix across all output-channel slices). `plan` must
// come from planRichGemm() called with K=kh*kw (not kh*kw*ic) and OC=channels.
void emitDWRichGemmSlices(mlir::accel::ComputeOp computeOp, NSMEmitContext &ctx,
                          const RichPlan &plan, int64_t M, int64_t K, int64_t C,
                          uint32_t ih, uint32_t iw, uint32_t stride_h, uint32_t stride_w,
                          uint32_t dilation_h, uint32_t dilation_w,
                          uint32_t pad_t, uint32_t pad_l, uint32_t ho, uint32_t wo,
                          int32_t z_in, bool nchw);

} // namespace npu_mlir
