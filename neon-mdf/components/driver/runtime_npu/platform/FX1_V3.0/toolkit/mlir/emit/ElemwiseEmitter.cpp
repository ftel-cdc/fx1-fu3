#include "ElemwiseEmitter.h"
#include "CpuDirectElemEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "core/NPU_ISA.h"
#include "core/NPUUnsupportedOpFallback.h"
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace npu_mlir {

// ADD / SUB on the HasNpuTop vector unit (HAS_ELEMWISE, ELEM_WISE mode 0) when TopToLinalg marked
// the op eligible (has_add_*: no broadcast, 22-bit multipliers; SUB carries SB < 0). B is fragment
// operand 1 (FragmentBinding::inputs[1], NPUV4Runtime::operand_b_base_), as for the CPU ADD.
static bool emitHasAdd(mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx, const char *what) {
  if (!hasElemwiseEnabled())
    return false;
  auto mA = dictAttr.getAs<mlir::IntegerAttr>("has_add_m_a");
  auto mB = dictAttr.getAs<mlir::IntegerAttr>("has_add_m_b");
  auto n = dictAttr.getAs<mlir::IntegerAttr>("has_add_rshift");
  auto zO = dictAttr.getAs<mlir::IntegerAttr>("has_add_zp_o");
  auto zA = dictAttr.getAs<mlir::IntegerAttr>("input1_zero_point");
  auto zB = dictAttr.getAs<mlir::IntegerAttr>("input2_zero_point");
  auto len = dictAttr.getAs<mlir::IntegerAttr>("num_elements");
  if (!mA || !mB || !n || !zO || !zA || !zB || !len)
    return false;
  auto i8 = [](int64_t v) { return v >= -128 && v <= 127; };
  if (!i8(zA.getInt()) || !i8(zB.getInt()) || !i8(zO.getInt()) || n.getInt() < 0 || n.getInt() > 63 ||
      len.getInt() <= 0 || len.getInt() > int64_t(UINT32_MAX))
    return false;

  NeonHasElemwiseInstr ins = {};
  ins.opcode = NeonOpcode::HAS_ELEMWISE;
  ins.mode = NEON_HAS_ELEM_ADD;
  ins.b_src = NEON_HAS_ELEM_B_OPERAND;
  ins.len = static_cast<uint32_t>(len.getInt());
  ins.zp_a = static_cast<int32_t>(zA.getInt());
  ins.zp_b = static_cast<int32_t>(zB.getInt());
  ins.zp_o = static_cast<int32_t>(zO.getInt());
  ins.sa = static_cast<int32_t>(mA.getInt());
  ins.sb = static_cast<int32_t>(mB.getInt());
  ins.so = 1;
  ins.sho = static_cast<uint8_t>(n.getInt());
  ctx.activeEmitter->appendHasElemwise(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  std::printf("[HasElem] %s len %u SA %d SB %d SHO %u zp %d/%d/%d\n", what, ins.len, ins.sa, ins.sb,
              unsigned(ins.sho), ins.zp_a, ins.zp_b, ins.zp_o);
  return true;
}

void emitElemwiseADD(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.add_instr_emitted_)
    return;
  if (ctx.cpuDirect && emitCdAddOrSub(dictAttr, ctx, /*isSub=*/false)) {
    ctx.add_instr_emitted_ = true;
    return;
  }
  if (emitHasAdd(dictAttr, ctx, "ADD")) {
    ctx.add_instr_emitted_ = true;
    return;
  }

  NeonElemwiseInstr elem = {};
  elem.opcode = NeonOpcode::ADD;
  elem.dtype = ctx.modelDtype;

  if (auto dtypeAttr = dictAttr.getAs<mlir::StringAttr>("dtype")) {
    if (dtypeAttr.getValue() == "FP32" ||
        dtypeAttr.getValue() == "FLOAT32") {
      ctx.modelDtype = NeonDtype::FLOAT32;
      elem.dtype = NeonDtype::FLOAT32;
    } else if (dtypeAttr.getValue() == "INT8") {
      ctx.modelDtype = NeonDtype::INT8;
      elem.dtype = NeonDtype::INT8;
    }
  }

  uint64_t b_off = 0;
  if (!ctx.pending_obp_.flushed) {
    auto mA = dictAttr.getAs<mlir::IntegerAttr>("add_m_a");
    auto mB = dictAttr.getAs<mlir::IntegerAttr>("add_m_b");
    auto bias = dictAttr.getAs<mlir::IntegerAttr>("add_bias");
    auto rshift = dictAttr.getAs<mlir::IntegerAttr>("add_rshift");
    auto zC = dictAttr.getAs<mlir::IntegerAttr>("output_zero_point");
    if (!mA || !mB || !bias || !rshift || !zC) {
      op->emitError("Missing fused requant params (add_m_a, add_m_b, add_bias, "
                    "add_rshift, output_zero_point) for ADD");
      ctx.lowering_failed_ = true;
      return;
    }

    AddFusedParamSerializer serializer;
    serializer.m_a = static_cast<int32_t>(mA.getInt());
    serializer.m_b = static_cast<int32_t>(mB.getInt());
    serializer.bias = bias.getInt();
    serializer.n = static_cast<int32_t>(rshift.getInt());
    serializer.z_c = static_cast<int32_t>(zC.getInt());

    auto offsets = serializer.serialize(*ctx.activeEmitter);
    b_off = offsets["add_params"].first;
    ctx.cached_bias_offset_ = b_off;
    ctx.pending_obp_.flushed = true;
  }

  auto numElemAttr = dictAttr.getAs<mlir::IntegerAttr>("num_elements");
  if (!numElemAttr) {
    op->emitError("Missing num_elements for ADD");
    ctx.lowering_failed_ = true;
    return;
  }
  auto bScalarAttr = dictAttr.getAs<mlir::BoolAttr>("b_is_scalar");
  if (!bScalarAttr) {
    op->emitError("Missing b_is_scalar for ADD");
    ctx.lowering_failed_ = true;
    return;
  }
  const uint64_t num_elements =
      static_cast<uint64_t>(numElemAttr.getInt());
  const bool b_is_scalar = bScalarAttr.getValue();

  elem.size = static_cast<uint32_t>(num_elements);
  elem.input_a_offset = 0;
  elem.input_b_offset = b_is_scalar ? 0 : num_elements;
  elem.output_offset = 0;
  elem.param_offset = b_off;
  elem.b_is_scalar = b_is_scalar ? 1u : 0u;

  ctx.activeEmitter->appendElemwise(elem, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.add_instr_emitted_ = true;
}

void emitElemwiseMUL(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.mul_instr_emitted_)
    return;

  auto fail = [&](const char *msg) {
    op->emitError(msg);
    ctx.lowering_failed_ = true;
  };

  auto numElemAttr = dictAttr.getAs<mlir::IntegerAttr>("num_elements");
  auto bScalarAttr = dictAttr.getAs<mlir::BoolAttr>("b_is_scalar");
  auto modeAttr = dictAttr.getAs<mlir::StringAttr>("mul_mode");
  if (!numElemAttr) return fail("Missing num_elements for MUL");
  if (!bScalarAttr) return fail("Missing b_is_scalar for MUL");
  if (!modeAttr) return fail("Missing mul_mode for MUL (lowered by a pre-fused Mul.cpp?)");
  const uint64_t num_elements = static_cast<uint64_t>(numElemAttr.getInt());
  const bool b_is_scalar = bScalarAttr.getValue();

  // Constant scalar B (Full-flow Mul §2.4): the op is a 256-entry LUT on q_a, run by the
  // same CPU fallback as CAST.
  if (modeAttr.getValue() == "LUT") {
    auto lutAttr = dictAttr.getAs<mlir::DenseI8ArrayAttr>("mul_lut");
    if (!lutAttr || lutAttr.size() != 256) return fail("Missing 256-entry mul_lut for MUL");

    ctx.activeEmitter->alignWeights(16);
    uint64_t table_offset = ctx.activeEmitter->appendWeights(lutAttr.asArrayRef().data(), 256);

    NeonCPUFallbackLutInstr instr = {};
    instr.opcode = NeonOpcode::CPU_FALLBACK;
    instr.fallback_id = NEON_CPU_FALLBACK_LUT;
    instr.src_offset = 0;
    instr.dst_offset = 0;
    instr.table_offset = table_offset;
    instr.len = static_cast<uint32_t>(num_elements);
    ctx.activeEmitter->appendCPUFallbackLut(instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    ctx.mul_instr_emitted_ = true;
    return;
  }
  if (modeAttr.getValue() != "FUSED") return fail("Unknown mul_mode for MUL");

  NeonElemwiseInstr elem = {};
  elem.opcode = NeonOpcode::MUL;
  elem.dtype = NeonDtype::INT8;
  ctx.modelDtype = NeonDtype::INT8;

  uint64_t b_off = 0;
  if (!ctx.pending_mul_obp_.flushed) {
    auto mAttr = dictAttr.getAs<mlir::IntegerAttr>("mul_m");
    auto nAttr = dictAttr.getAs<mlir::IntegerAttr>("mul_rshift");
    auto zAAttr = dictAttr.getAs<mlir::IntegerAttr>("input1_zero_point");
    auto zBAttr = dictAttr.getAs<mlir::IntegerAttr>("input2_zero_point");
    auto zCAttr = dictAttr.getAs<mlir::IntegerAttr>("output_zero_point");
    if (!mAttr || !nAttr || !zAAttr || !zBAttr || !zCAttr)
      return fail("Missing fused requant params (mul_m, mul_rshift, zero points) for MUL");

    // Copied verbatim from the lowering: the emitter never re-derives the multiplier.
    MulFusedParamSerializer serializer;
    serializer.m = static_cast<int32_t>(mAttr.getInt());
    serializer.n = static_cast<int32_t>(nAttr.getInt());
    serializer.z_a = static_cast<int32_t>(zAAttr.getInt());
    serializer.z_b = static_cast<int32_t>(zBAttr.getInt());
    serializer.z_c = static_cast<int32_t>(zCAttr.getInt());

    auto offsets = serializer.serialize(*ctx.activeEmitter);
    b_off = offsets["mul_params"].first;
    ctx.pending_mul_obp_.flushed = true;
  }

  elem.size = static_cast<uint32_t>(num_elements);
  elem.input_a_offset = 0;
  // B is staged right after A in both modes; a scalar B occupies one byte there.
  elem.input_b_offset = num_elements;
  elem.output_offset = 0;
  elem.param_offset = b_off;
  elem.b_is_scalar = b_is_scalar ? 1u : 0u;

  ctx.activeEmitter->appendElemwise(elem, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.mul_instr_emitted_ = true;
}

void emitElemwiseSUB(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.sub_instr_emitted_)
    return;
  if (ctx.cpuDirect && emitCdAddOrSub(dictAttr, ctx, /*isSub=*/true)) {
    ctx.sub_instr_emitted_ = true;
    return;
  }
  if (emitHasAdd(dictAttr, ctx, "SUB")) {
    ctx.sub_instr_emitted_ = true;
    return;
  }

  NeonElemwiseInstr elem = {};
  elem.opcode = NeonOpcode::SUB;
  elem.dtype = ctx.modelDtype;

  if (auto dtypeAttr = dictAttr.getAs<mlir::StringAttr>("dtype")) {
    if (dtypeAttr.getValue() == "FP32" ||
        dtypeAttr.getValue() == "FLOAT32") {
      ctx.modelDtype = NeonDtype::FLOAT32;
      elem.dtype = NeonDtype::FLOAT32;
    } else if (dtypeAttr.getValue() == "INT8") {
      ctx.modelDtype = NeonDtype::INT8;
      elem.dtype = NeonDtype::INT8;
    }
  }

  uint64_t b_off = 0;
  if (!ctx.pending_sub_obp_.flushed) {
    // SUB shares ADD's fused block; its m_b is negative.
    auto mA = dictAttr.getAs<mlir::IntegerAttr>("add_m_a");
    auto mB = dictAttr.getAs<mlir::IntegerAttr>("add_m_b");
    auto bias = dictAttr.getAs<mlir::IntegerAttr>("add_bias");
    auto rshift = dictAttr.getAs<mlir::IntegerAttr>("add_rshift");
    auto zC = dictAttr.getAs<mlir::IntegerAttr>("output_zero_point");
    if (!mA || !mB || !bias || !rshift || !zC) {
      op->emitError("Missing fused requant params (add_m_a, add_m_b, add_bias, "
                    "add_rshift, output_zero_point) for SUB");
      ctx.lowering_failed_ = true;
      return;
    }

    AddFusedParamSerializer serializer;
    serializer.m_a = static_cast<int32_t>(mA.getInt());
    serializer.m_b = static_cast<int32_t>(mB.getInt());
    serializer.bias = bias.getInt();
    serializer.n = static_cast<int32_t>(rshift.getInt());
    serializer.z_c = static_cast<int32_t>(zC.getInt());

    auto offsets = serializer.serialize(*ctx.activeEmitter);
    b_off = offsets["add_params"].first;
    ctx.cached_bias_offset_ = b_off;
    ctx.pending_sub_obp_.flushed = true;
  }

  auto numElemAttr = dictAttr.getAs<mlir::IntegerAttr>("num_elements");
  if (!numElemAttr) {
    op->emitError("Missing num_elements for SUB");
    ctx.lowering_failed_ = true;
    return;
  }
  auto bScalarAttr = dictAttr.getAs<mlir::BoolAttr>("b_is_scalar");
  if (!bScalarAttr) {
    op->emitError("Missing b_is_scalar for SUB");
    ctx.lowering_failed_ = true;
    return;
  }
  const uint64_t num_elements =
      static_cast<uint64_t>(numElemAttr.getInt());
  const bool b_is_scalar = bScalarAttr.getValue();

  elem.size = static_cast<uint32_t>(num_elements);
  elem.input_a_offset = 0;
  elem.input_b_offset = b_is_scalar ? 0 : num_elements;
  elem.output_offset = 0;
  elem.param_offset = b_off;
  elem.b_is_scalar = b_is_scalar ? 1u : 0u;

  ctx.activeEmitter->appendElemwise(elem, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.sub_instr_emitted_ = true;
}

} // namespace npu_mlir
