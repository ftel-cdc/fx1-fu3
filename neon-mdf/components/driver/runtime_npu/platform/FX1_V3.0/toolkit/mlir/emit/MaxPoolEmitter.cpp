#include "MaxPoolEmitter.h"
#include "CpuDirectElemEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "core/NPU_ISA.h"
#include <cstdio>

namespace npu_mlir {

// HasNpuTop ELEM_WISE MAX_POOL (SW_INTEGRATION_GUIDE.md §4.3) takes a [C][H][W] tensor, a square
// window, one stride and the same padding on all sides (value -128, as the CPU fallback). Accepted
// shapes are those GvuTop runs as the RTL port (v4.7_model has/gvu_top_stream.h pool_geom: k 2..5
// with the strides below, OH and W tiles <= 255, padded plane <= 800 rows and output <= 1024 rows of
// 32 lanes), and one padded channel must fit vbank#0 of the smallest Scratchpad preset (4096 B,
// HAS_SPEC=v47ref): has/gvu_elemwise.h maxpool throws otherwise. Anything else: CPU fallback.
static bool hasMaxPoolFits(uint32_t c, uint32_t h, uint32_t w, uint32_t k, uint32_t s, uint32_t p,
                           uint32_t oh, uint32_t ow) {
  const bool shape = (k == 2 && (s == 1 || s == 2)) || (k == 3 && s == 1) ||
                     (k == 4 && (s == 1 || s == 2 || s == 4)) || (k == 5 && s == 1);
  const uint32_t hp = h + 2 * p, wp = w + 2 * p, wt = (wp + 31) / 32;
  if (!shape || c == 0 || hp < k || wp < k)
    return false;
  if (oh != (hp - k) / s + 1 || ow != (wp - k) / s + 1)
    return false;
  const uint32_t ol = s == 1 ? 32 : (k == s ? (32 - k) / s + 1 : (32 - k) / s + 2);
  return oh <= 255 && wt <= 255 && ow <= wt * ol && hp * wt <= 800 && oh * wt <= 1024 && hp * wp <= 4096;
}

void emitMaxPool(mlir::Operation *op, mlir::DictionaryAttr dictAttr,
                 NSMEmitContext &ctx) {
  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    op->emitError("Missing 'param' dictionary in npu_mlir.nsm_config for MAXPOOL");
    ctx.lowering_failed_ = true;
    return;
  }
  auto geomDict = dictAttr.getAs<mlir::DictionaryAttr>("geometry");
  if (!geomDict) {
    op->emitError("Missing 'geometry' dictionary in npu_mlir.nsm_config for MAXPOOL");
    ctx.lowering_failed_ = true;
    return;
  }

  auto layoutAttr = paramDict.getAs<mlir::StringAttr>("layout");
  const bool nchw = layoutAttr && layoutAttr.getValue() == "NCHW";

  uint32_t ih = 0, iw = 0, ic = 0;
  if (auto inShape = geomDict.getAs<mlir::ArrayAttr>("input_shape")) {
    if (inShape.size() == 4) {
      ih = mlir::cast<mlir::IntegerAttr>(inShape[1]).getInt();
      iw = mlir::cast<mlir::IntegerAttr>(inShape[2]).getInt();
      ic = mlir::cast<mlir::IntegerAttr>(inShape[3]).getInt();
    }
  }

  uint32_t oh = 0, ow = 0;
  if (auto outShape = geomDict.getAs<mlir::ArrayAttr>("output_shape")) {
    if (outShape.size() == 4) {
      oh = mlir::cast<mlir::IntegerAttr>(outShape[1]).getInt();
      ow = mlir::cast<mlir::IntegerAttr>(outShape[2]).getInt();
    }
  }

  uint32_t kh = 1, kw = 1;
  if (auto kShape = paramDict.getAs<mlir::ArrayAttr>("kernel_shape")) {
    if (kShape.size() == 2) {
      kh = mlir::cast<mlir::IntegerAttr>(kShape[0]).getInt();
      kw = mlir::cast<mlir::IntegerAttr>(kShape[1]).getInt();
    }
  }

  uint16_t stride_h = 1, stride_w = 1;
  if (auto strides = paramDict.getAs<mlir::ArrayAttr>("strides")) {
    if (strides.size() == 2) {
      stride_h = mlir::cast<mlir::IntegerAttr>(strides[0]).getInt();
      stride_w = mlir::cast<mlir::IntegerAttr>(strides[1]).getInt();
    }
  }

  // Pool.cpp:72 writes pads as [top, left, bottom, right] (4 elements); bottom/right
  // are read for the HasNpuTop symmetry check.
  uint16_t pad_t = 0, pad_l = 0, pad_b = 0, pad_r = 0;
  if (auto pads = paramDict.getAs<mlir::ArrayAttr>("pads")) {
    if (pads.size() == 4) {
      pad_t = mlir::cast<mlir::IntegerAttr>(pads[0]).getInt();
      pad_l = mlir::cast<mlir::IntegerAttr>(pads[1]).getInt();
      pad_b = mlir::cast<mlir::IntegerAttr>(pads[2]).getInt();
      pad_r = mlir::cast<mlir::IntegerAttr>(pads[3]).getInt();
    }
  }

  if (nchw && ctx.cpuDirect && kh == kw && stride_h == stride_w && pad_t == pad_l &&
      pad_t == pad_b && pad_t == pad_r &&
      emitCdMaxPool(ic, ih, iw, kh, stride_h, pad_t, oh, ow, ctx)) {
    return;
  }
  if (nchw && hasElemwiseEnabled() && kh == kw && stride_h == stride_w && pad_t == pad_l &&
      pad_t == pad_b && pad_t == pad_r && hasMaxPoolFits(ic, ih, iw, kh, stride_h, pad_t, oh, ow)) {
    NeonHasElemwiseInstr ins = {};
    ins.opcode = NeonOpcode::HAS_ELEMWISE;
    ins.mode = NEON_HAS_ELEM_MAXPOOL;
    ins.in_c = ic;
    ins.in_h = ih;
    ins.in_w = iw;
    ins.out_h = oh;
    ins.out_w = ow;
    ins.pool_k = static_cast<uint16_t>(kh);
    ins.pool_s = stride_h;
    ins.pool_p = pad_t;
    ins.pool_mode = 0;
    ctx.activeEmitter->appendHasElemwise(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    std::printf("[HasElem] MAXPOOL %ux%ux%u k%u s%u p%u -> %ux%u\n", ic, ih, iw, kh,
                unsigned(stride_h), unsigned(pad_t), oh, ow);
    return;
  }

  NeonCPUFallbackMaxPoolInstr instr{};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_MAXPOOL;
  instr.stride_h = stride_h;
  instr.stride_w = stride_w;
  instr.pad_t = pad_t;
  instr.pad_l = pad_l;
  instr.input_h = ih;
  instr.input_w = iw;
  instr.channels = ic;
  instr.kernel_h = kh;
  instr.kernel_w = kw;
  instr.output_h = oh;
  instr.output_w = ow;
  instr.src_offset = 0;
  instr.dst_offset = 0;
  instr.layout = nchw ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;

  ctx.activeEmitter->appendCPUFallbackMaxPool(instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
}

} // namespace npu_mlir
