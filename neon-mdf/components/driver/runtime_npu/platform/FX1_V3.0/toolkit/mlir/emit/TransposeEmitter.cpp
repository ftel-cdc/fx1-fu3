#include "npu_mlir/Support/TargetContract.h"
#include "TransposeEmitter.h"

namespace npu_mlir {

void emitTranspose(mlir::linalg::TransposeOp transposeOp, NSMEmitContext &ctx) {
  if (transposeOp->hasAttr("npu_mlir.weight_layout_transpose") ||
      transposeOp->hasAttr("npu_mlir.layout_transpose_absorbed"))
    return;

  if (ctx.transpose_instr_emitted_)
    return;

  if (auto nsmConfig = transposeOp->getAttrOfType<mlir::DictionaryAttr>(npu_mlir::kLayerDescAttr)) {
    auto opcodeAttr = nsmConfig.getAs<mlir::StringAttr>("opcode");
    if (opcodeAttr && opcodeAttr.getValue() == "TRANSPOSE") {
      auto paramDict = nsmConfig.getAs<mlir::DictionaryAttr>("param");
      if (!paramDict) {
        transposeOp.emitError("Missing 'param' in npu_mlir.nsm_config for TRANSPOSE");
        ctx.lowering_failed_ = true;
        return;
      }
      auto rankAttr = paramDict.getAs<mlir::IntegerAttr>("rank");
      auto permAttr = paramDict.getAs<mlir::DenseI64ArrayAttr>("perm");
      auto elemSizeAttr = paramDict.getAs<mlir::IntegerAttr>("elem_size");
      if (!rankAttr || !permAttr || !elemSizeAttr) {
        transposeOp.emitError("Invalid param fields for TRANSPOSE");
        ctx.lowering_failed_ = true;
        return;
      }
      uint32_t rank = rankAttr.getInt();
      if (rank > 4 || rank == 0) {
        transposeOp.emitError("TRANSPOSE rank > 4 or rank == 0 is unsupported");
        ctx.lowering_failed_ = true;
        return;
      }
      NeonCPUFallbackTransposeInstr instr{};
      instr.opcode = NeonOpcode::CPU_FALLBACK;
      instr.fallback_id = NEON_CPU_FALLBACK_TRANSPOSE;
      instr.rank = rank;
      instr.elem_size = elemSizeAttr.getInt();
      auto geomDict = nsmConfig.getAs<mlir::DictionaryAttr>("geometry");
      if (geomDict) {
        if (auto inShape = geomDict.getAs<mlir::ArrayAttr>("input_shape")) {
          for (size_t i = 0; i < std::min((size_t)rank, inShape.size()); ++i) {
            instr.in_dims[i] = mlir::cast<mlir::IntegerAttr>(inShape[i]).getInt();
          }
        }
      }
      auto permVals = permAttr.asArrayRef();
      for (size_t i = 0; i < std::min((size_t)rank, (size_t)permVals.size()); ++i) {
        instr.perm[i] = static_cast<uint32_t>(permVals[i]);
      }
      ctx.activeEmitter->appendCPUFallbackTranspose(instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      ctx.transpose_instr_emitted_ = true;
      return;
    }
  } else {
    transposeOp.emitError("Found linalg.transpose without valid npu_mlir.nsm_config - refusing silent drop");
    ctx.lowering_failed_ = true;
    return;
  }
}

} // namespace npu_mlir
