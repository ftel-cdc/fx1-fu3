#include "SumEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"

namespace npu_mlir {

void emitSum(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.sum_instr_emitted_)
    return;

  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    computeOp.emitError("Missing 'param' dictionary in npu_mlir.nsm_config");
    ctx.lowering_failed_ = true;
    return;
  }

  const uint32_t sa_tile = ctx.sa_tile_ ? ctx.sa_tile_ : 32u;
  uint32_t K = 16, N = sa_tile;
  if (auto kAttr = paramDict.getAs<mlir::IntegerAttr>("k"))
    K = static_cast<uint32_t>(kAttr.getInt());
  if (auto nAttr = paramDict.getAs<mlir::IntegerAttr>("n"))
    N = static_cast<uint32_t>(nAttr.getInt());

  // npu_tlm.cpp validate_job(): kSoftwareMaxK = 1024 - kSoftwareCols = 992.
  if (K == 0 || K > 992) {
    computeOp.emitError("SUM K = 0 or K > 992 unsupported by the V4.5 32x32 GEMM bank");
    ctx.lowering_failed_ = true;
    return;
  }
  if (N == 0 || (N % sa_tile != 0)) {
    computeOp.emitError("SUM N must be a non-zero multiple of tile size (32)");
    ctx.lowering_failed_ = true;
    return;
  }
  if (K % 16 != 0) {
    computeOp.emitError("SUM K must be a multiple of 16 (NPUV4Runtime.cpp pads K "
                        "up to 16 and reads that many rows from the weights "
                        "buffer — a non-16-aligned K would over-read past the "
                        "real input tensor)");
    ctx.lowering_failed_ = true;
    return;
  }

  int32_t in_zp = 0, out_zp = 0;
  if (auto inZpAttr = paramDict.getAs<mlir::IntegerAttr>("input_zero_point")) {
    in_zp = static_cast<int32_t>(inZpAttr.getInt());
    ctx.modelInputZeroPoint = in_zp;
    ctx.hasQuantMetadata = true;
  }
  if (auto outZpAttr = paramDict.getAs<mlir::IntegerAttr>("output_zero_point")) {
    out_zp = static_cast<int32_t>(outZpAttr.getInt());
    ctx.modelOutputZeroPoint = out_zp;
    ctx.hasQuantMetadata = true;
  }

  int64_t m0 = 0;
  if (auto multAttr = paramDict.getAs<mlir::DenseI64ArrayAttr>("requant_multipliers")) {
    auto arr = multAttr.asArrayRef();
    if (!arr.empty()) m0 = arr[0];
  }
  int32_t shift = -30;
  if (auto shiftAttr = paramDict.getAs<mlir::IntegerAttr>("requant_shift")) {
    shift = static_cast<int32_t>(shiftAttr.getInt());
  }

  SumParamSerializer serializer;
  serializer.K = K;
  serializer.N = N;
  serializer.input_zero_point = in_zp;
  serializer.output_zero_point = out_zp;
  serializer.m0 = m0;
  serializer.shift = shift;

  auto offsets = serializer.serialize(*ctx.activeEmitter);
  if (offsets.empty() || !offsets.count("sum_params")) {
    computeOp.emitError("SumParamSerializer failed - refusing to emit NSM");
    ctx.lowering_failed_ = true;
    return;
  }
  ctx.activeEmitter->alignWeights(16);
  ctx.pending_obp_.flushed = true;

  NeonSumInstr sum = {};
  sum.opcode = NeonOpcode::SUM;
  sum.dtype = NeonDtype::INT8;
  sum.k = K;
  sum.n = N;
  sum.param_offset = offsets["sum_params"].first;
  sum.output_zero_point = out_zp;

  ctx.activeEmitter->appendSum(sum, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.sum_instr_emitted_ = true;
}

} // namespace npu_mlir
