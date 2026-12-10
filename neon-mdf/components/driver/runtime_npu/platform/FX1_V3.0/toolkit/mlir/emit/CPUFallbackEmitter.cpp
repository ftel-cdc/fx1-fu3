#include "CPUFallbackEmitter.h"
#include "CpuDirectElemEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinTypes.h"
#include "core/NPU_ISA.h"
#include "core/NPUUnsupportedOpFallback.h"
#include "npu_mlir/Support/TfliteRounding.h"
#include <cmath>
#include <algorithm>
#include <vector>

namespace npu_mlir {

static uint64_t getMemRefSizeBytesLocal(mlir::MemRefType type) {
  if (!type || !type.hasStaticShape())
    return 0;
  uint64_t size = 1;
  for (int64_t dim : type.getShape()) {
    size *= (dim > 0) ? dim : 1;
  }
  uint64_t elem_bytes = (type.getElementTypeBitWidth() + 7) / 8;
  return size * elem_bytes;
}

void emitLogistic(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                  NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for LOGISTIC");
    ctx.lowering_failed_ = true;
    return;
  }

  uint32_t len = 0;
  if (auto lenAttr = paramDict.getAs<mlir::IntegerAttr>("len"))
    len = static_cast<uint32_t>(lenAttr.getInt());

  double scale_in = 1.0, scale_out = 1.0;
  int64_t zp_in = 0, zp_out = 0;

  if (auto sIn = paramDict.getAs<mlir::FloatAttr>("scale_in"))
    scale_in = sIn.getValueAsDouble();
  if (auto sOut = paramDict.getAs<mlir::FloatAttr>("scale_out"))
    scale_out = sOut.getValueAsDouble();
  if (auto zIn = paramDict.getAs<mlir::IntegerAttr>("zp_in"))
    zp_in = zIn.getInt();
  if (auto zOut = paramDict.getAs<mlir::IntegerAttr>("zp_out"))
    zp_out = zOut.getInt();

  // Build the 256-entry table:
  // lut[q] = clamp(round(sigmoid((q - zp_in)*scale_in)/scale_out) + zp_out) for q in [-128, 127]
  // stored at index (q + 128) & 0xFF
  std::vector<int8_t> lut(256);
  for (int i = 0; i < 256; ++i) {
    int8_t val_i8 = static_cast<int8_t>(i - 128);
    double val_real = (static_cast<double>(val_i8) - static_cast<double>(zp_in)) * scale_in;
    double sig_real = 1.0 / (1.0 + std::exp(-val_real));
    int64_t q_val = std::round(sig_real / scale_out + static_cast<double>(zp_out));
    q_val = std::max<int64_t>(-128, std::min<int64_t>(127, q_val));
    lut[i] = static_cast<int8_t>(q_val);
  }

  ctx.activeEmitter->alignWeights(16);
  uint64_t table_offset = ctx.activeEmitter->appendWeights(lut.data(), lut.size());

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 2) {
    auto inMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(0).getType());
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(1).getType());
    if (inMemRef) in_idx = ctx.getTensorIdx(op->getOperand(0), getMemRefSizeBytesLocal(inMemRef));
    if (outMemRef) out_idx = ctx.getTensorIdx(op->getOperand(1), getMemRefSizeBytesLocal(outMemRef));
  }

  NeonCPUFallbackLutInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_LUT;
  instr.src_offset = 0;
  instr.dst_offset = 0;
  instr.table_offset = table_offset;
  instr.len = len;

  ctx.activeEmitter->appendCPUFallbackLut(instr, in_idx, out_idx);
}

// [d0][d1][d2][d3] (memory order, the 4-D fields of the CPU instructions, right-padded with 1) seen as
// [prod(d < a)][d_a][prod(d > a)]: any single-axis slice / concat is a mode-6 / mode-7 move along the middle axis,
// and a contiguous one (left product 1) is a DMA_TENSOR COPY (PLAN_v47_gvu_ops_dma_encoder.md D4).
static void view3(const uint32_t d[4], int a, uint32_t &c, uint32_t &h, uint32_t &w) {
  c = 1; w = 1;
  for (int k = 0; k < a; ++k) c *= d[k];
  h = d[a];
  for (int k = a + 1; k < 4; ++k) w *= d[k];
}

void appendSliceOrHasDma(NSMEmitContext &ctx, const NeonCPUFallbackSliceInstr &s, uint32_t in_idx, uint32_t out_idx) {
  if (ctx.cpuDirect && emitCdSlice(ctx, s, in_idx, out_idx))
    return;
  const uint32_t in[4] = {s.in_n, s.in_h, s.in_w, s.in_c}, beg[4] = {s.begin_n, s.begin_h, s.begin_w, s.begin_c};
  const uint32_t sz[4] = {s.size_n, s.size_h, s.size_w, s.size_c};
  int cut = -1, ncut = 0;
  for (int k = 0; k < 4; ++k)
    if (sz[k] != in[k] || beg[k] != 0) { cut = k; ++ncut; }
  if (!hasDmaEnabled() || ncut > 1) { ctx.activeEmitter->appendCPUFallbackSlice(s, in_idx, out_idx); return; }
  NeonHasDmaInstr d = {};
  d.opcode = NeonOpcode::HAS_DMA;
  uint32_t c, h, w;
  if (ncut == 0) cut = 3;
  view3(in, cut, c, h, w);
  if (c == 1) {
    d.op = NEON_HAS_DMA_COPY;
    d.src_offset = uint64_t(beg[cut]) * w;
    d.bytes = sz[cut] * w;
  } else {
    d.op = NEON_HAS_DMA_SLICE; d.axis = 1; d.c = c; d.h = h; d.w = w;
    d.start = beg[cut]; d.length = sz[cut]; d.step = 1;
  }
  ctx.activeEmitter->appendHasDma(d, in_idx, out_idx);
}

void emitSlice(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
               NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for SLICE");
    ctx.lowering_failed_ = true;
    return;
  }

  NeonCPUFallbackSliceInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_SLICE;
  instr.src_offset = 0;
  instr.dst_offset = 0;

  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_n")) instr.in_n = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_h")) instr.in_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_w")) instr.in_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_c")) instr.in_c = a.getInt();

  if (auto a = paramDict.getAs<mlir::IntegerAttr>("begin_n")) instr.begin_n = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("begin_h")) instr.begin_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("begin_w")) instr.begin_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("begin_c")) instr.begin_c = a.getInt();

  if (auto a = paramDict.getAs<mlir::IntegerAttr>("size_n")) instr.size_n = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("size_h")) instr.size_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("size_w")) instr.size_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("size_c")) instr.size_c = a.getInt();

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 2) {
    auto inMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(0).getType());
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(1).getType());
    if (inMemRef) in_idx = ctx.getTensorIdx(op->getOperand(0), getMemRefSizeBytesLocal(inMemRef));
    if (outMemRef) out_idx = ctx.getTensorIdx(op->getOperand(1), getMemRefSizeBytesLocal(outMemRef));
  }

  appendSliceOrHasDma(ctx, instr, in_idx, out_idx);
}

void emitStridedSlice(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                      NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for STRIDED_SLICE");
    ctx.lowering_failed_ = true;
    return;
  }
  auto read4 = [&](llvm::StringRef key, int64_t (&dst)[4]) -> bool {
    auto arr = paramDict.getAs<mlir::ArrayAttr>(key);
    if (!arr || arr.size() != 4)
      return false;
    for (size_t i = 0; i < 4; ++i) {
      auto a = mlir::dyn_cast<mlir::IntegerAttr>(arr[i]);
      if (!a)
        return false;
      dst[i] = a.getInt();
    }
    return true;
  };
  int64_t inD[4], outD[4], beg[4], str[4];
  auto rankAttr = paramDict.getAs<mlir::IntegerAttr>("rank");
  auto esAttr = paramDict.getAs<mlir::IntegerAttr>("elem_size");
  if (!rankAttr || !esAttr || !read4("in_dims", inD) || !read4("out_dims", outD) ||
      !read4("begin", beg) || !read4("stride", str) ||
      rankAttr.getInt() < 1 || rankAttr.getInt() > 4 || esAttr.getInt() <= 0) {
    op->emitError("STRIDED_SLICE: malformed 'param' (need rank, elem_size, "
                  "in_dims/out_dims/begin/stride of length 4)");
    ctx.lowering_failed_ = true;
    return;
  }

  NeonCPUFallbackStridedSliceInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_STRIDED_SLICE;
  instr.src_offset = 0;   // bound to this op's tensors by OperandBinder
  instr.dst_offset = 0;
  instr.rank = static_cast<uint32_t>(rankAttr.getInt());
  instr.elem_size = static_cast<uint32_t>(esAttr.getInt());
  for (int i = 0; i < 4; ++i) {
    instr.in_dims[i] = static_cast<uint32_t>(inD[i]);
    instr.out_dims[i] = static_cast<uint32_t>(outD[i]);
    instr.begin[i] = static_cast<int32_t>(beg[i]);
    instr.stride[i] = static_cast<int32_t>(str[i]);
  }

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 2) {
    auto inMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(0).getType());
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(1).getType());
    if (inMemRef) in_idx = ctx.getTensorIdx(op->getOperand(0), getMemRefSizeBytesLocal(inMemRef));
    if (outMemRef) out_idx = ctx.getTensorIdx(op->getOperand(1), getMemRefSizeBytesLocal(outMemRef));
  }

  ctx.activeEmitter->appendCPUFallbackStridedSlice(instr, in_idx, out_idx);
}

void emitConcat(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for CONCAT");
    ctx.lowering_failed_ = true;
    return;
  }

  NeonCPUFallbackConcatInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_CONCAT;
  instr.dst_offset = 0;

  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_n")) instr.out_n = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_h")) instr.out_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_w")) instr.out_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_c")) instr.out_c = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("axis")) instr.axis = a.getInt();

  uint32_t num_inputs = 0;
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("num_inputs")) num_inputs = a.getInt();
  instr.num_inputs = num_inputs;

  std::vector<NeonCPUFallbackConcatInput> inputs(num_inputs);
  if (auto chArray = paramDict.getAs<mlir::ArrayAttr>("input_channels")) {
    for (size_t k = 0; k < chArray.size() && k < num_inputs; ++k) {
      inputs[k].src_offset = 0;
      if (auto chAttr = mlir::dyn_cast<mlir::IntegerAttr>(chArray[k])) {
        inputs[k].channels = chAttr.getInt();
      }
    }
  }

  size_t total_size = sizeof(NeonCPUFallbackConcatInstr) + num_inputs * sizeof(NeonCPUFallbackConcatInput);
  if (total_size > 256) {
    op->emitError("CONCAT instruction size exceeds 256-byte limit");
    ctx.lowering_failed_ = true;
    return;
  }

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 1) {
    auto lastOperand = op->getOperand(op->getNumOperands() - 1);
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(lastOperand.getType());
    if (outMemRef) out_idx = ctx.getTensorIdx(lastOperand, getMemRefSizeBytesLocal(outMemRef));
  }

  if (ctx.cpuDirect && emitCdConcat(ctx, instr, inputs.data(), num_inputs, out_idx))
    return;
  // HAS_DMA: one move per input; input k is fragment argument k (graph container: operand k = tensor index k).
  if (hasDmaEnabled() && instr.axis <= 3 && num_inputs > 0) {
    const uint32_t od[4] = {instr.out_n, instr.out_h, instr.out_w, instr.out_c};
    uint32_t c, h, w, start = 0;
    view3(od, int(instr.axis), c, h, w);
    for (uint32_t k = 0; k < num_inputs; ++k) {
      NeonHasDmaInstr d = {};
      d.opcode = NeonOpcode::HAS_DMA;
      if (c == 1) {
        d.op = NEON_HAS_DMA_COPY; d.dst_offset = uint64_t(start) * w; d.bytes = inputs[k].channels * w;
      } else {
        d.op = NEON_HAS_DMA_CONCAT; d.axis = 1; d.c = c; d.h = h; d.w = w; d.start = start; d.length = inputs[k].channels;
      }
      ctx.activeEmitter->appendHasDma(d, k, out_idx);
      start += inputs[k].channels;
    }
    return;
  }
  ctx.activeEmitter->appendCPUFallbackConcat(instr, inputs.data(), inputs.size(), in_idx, out_idx);
}

void emitResize(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for RESIZE_NN");
    ctx.lowering_failed_ = true;
    return;
  }

  NeonCPUFallbackResizeInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_RESIZE_NN;
  instr.src_offset = 0;
  instr.dst_offset = 0;

  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_h")) instr.in_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_w")) instr.in_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("in_c")) instr.in_c = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_h")) instr.out_h = a.getInt();
  if (auto a = paramDict.getAs<mlir::IntegerAttr>("out_w")) instr.out_w = a.getInt();
  if (auto a = paramDict.getAs<mlir::BoolAttr>("align_corners")) instr.align_corners = a.getValue() ? 1 : 0;
  if (auto a = paramDict.getAs<mlir::BoolAttr>("half_pixel_centers")) instr.half_pixel_centers = a.getValue() ? 1 : 0;
  if (auto a = paramDict.getAs<mlir::StringAttr>("layout"))
    instr.layout = (a.getValue() == "NCHW") ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 2) {
    auto inMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(0).getType());
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(1).getType());
    if (inMemRef) in_idx = ctx.getTensorIdx(op->getOperand(0), getMemRefSizeBytesLocal(inMemRef));
    if (outMemRef) out_idx = ctx.getTensorIdx(op->getOperand(1), getMemRefSizeBytesLocal(outMemRef));
  }

  ctx.activeEmitter->appendCPUFallbackResize(instr, in_idx, out_idx);
}

void emitCast(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
              NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for CAST");
    ctx.lowering_failed_ = true;
    return;
  }

  uint32_t len = 0;
  if (auto lenAttr = paramDict.getAs<mlir::IntegerAttr>("len"))
    len = static_cast<uint32_t>(lenAttr.getInt());

  double scale_in = 1.0, scale_out = 1.0;
  int64_t zp_in = 0, zp_out = 0;

  if (auto sIn = paramDict.getAs<mlir::FloatAttr>("scale_in"))
    scale_in = sIn.getValueAsDouble();
  if (auto sOut = paramDict.getAs<mlir::FloatAttr>("scale_out"))
    scale_out = sOut.getValueAsDouble();
  if (auto zIn = paramDict.getAs<mlir::IntegerAttr>("zp_in"))
    zp_in = zIn.getInt();
  if (auto zOut = paramDict.getAs<mlir::IntegerAttr>("zp_out"))
    zp_out = zOut.getInt();

  uint32_t in_idx = ctx.modelInputTensorIdx;
  uint32_t out_idx = ctx.modelOutputTensorIdx;
  if (op->getNumOperands() >= 2) {
    auto inMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(0).getType());
    auto outMemRef = mlir::dyn_cast<mlir::MemRefType>(op->getOperand(1).getType());
    if (inMemRef) in_idx = ctx.getTensorIdx(op->getOperand(0), getMemRefSizeBytesLocal(inMemRef));
    if (outMemRef) out_idx = ctx.getTensorIdx(op->getOperand(1), getMemRefSizeBytesLocal(outMemRef));
  }

  // NEON_HAS_CAST=1: a requant-only cast runs as a HasNpuTop ELEM_WISE ADD with B = A and SB = 0:
  // out = clamp(((a - zp_in) * m + 2^(n-1)) >> n) + zp_out, m / 2^n = scale_in / scale_out, m < 2^22
  // (= kHasAddMantissaBits, TopToLinalg HelperUtils.h). Half-up where the LUT rounds half away from
  // zero: +-1 on exact ties only. For scale_in / scale_out < 0.5, keep the LUT path (TFLite double rounding).
  if (hasCastOnElemEnabled() && (scale_in / scale_out >= 0.5) && len > 0 && zp_in >= -128 && zp_in <= 127 && zp_out >= -128 &&
      zp_out <= 127 && scale_in > 0.0 && scale_out > 0.0) {
    const double R = scale_in / scale_out;
    int e = 0;
    (void)std::frexp(R, &e);
    int n = 22 - e;
    int64_t m = 0;
    for (; n >= 1; --n) {
      m = std::llround(std::ldexp(R, n));
      if (m < (int64_t{1} << 22)) break;
    }
    if (n >= 1 && n <= 63 && m > 0) {
      NeonHasElemwiseInstr ins = {};
      ins.opcode = NeonOpcode::HAS_ELEMWISE;
      ins.mode = NEON_HAS_ELEM_ADD;
      ins.b_src = NEON_HAS_ELEM_B_IS_A;
      ins.len = len;
      ins.zp_a = static_cast<int32_t>(zp_in);
      ins.zp_o = static_cast<int32_t>(zp_out);
      ins.sa = static_cast<int32_t>(m);
      ins.so = 1;
      ins.sho = static_cast<uint8_t>(n);
      ctx.activeEmitter->appendHasElemwise(ins, in_idx, out_idx);
      return;
    }
  }

  std::vector<int8_t> lut(256);
  int32_t m = 0;
  int sh = 0;
  tfl::quantizeMultiplier(scale_in / scale_out, &m, &sh);
  for (int i = 0; i < 256; ++i) {
    const int32_t v = static_cast<int32_t>(i - 128) - static_cast<int32_t>(zp_in);
    int64_t q_val = tfl::multiplyByQuantizedMultiplier(v, m, sh) + zp_out;
    q_val = std::max<int64_t>(-128, std::min<int64_t>(127, q_val));
    lut[i] = static_cast<int8_t>(q_val);
  }

  ctx.activeEmitter->alignWeights(16);
  uint64_t table_offset = ctx.activeEmitter->appendWeights(lut.data(), lut.size());

  NeonCPUFallbackLutInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_LUT;
  instr.src_offset = 0;
  instr.dst_offset = 0;
  instr.table_offset = table_offset;
  instr.len = len;

  ctx.activeEmitter->appendCPUFallbackLut(instr, in_idx, out_idx);
}

} // namespace npu_mlir
