#include "DWConvEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "core/NPU_ISA.h"
#include "DWRichGemmEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/OpParamSerializer.h"
#include "HasConvEmitter.h"
#include "CpuDirectConvEmitter.h"
#include "npu_mlir/Support/TfliteRounding.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace npu_mlir {

namespace {

// Compat-mode scratch: channel-extracted planar input buffers, one per
// channel, written by NEON_CPU_FALLBACK_DW_IM2COL before its DMA_READ+CONV2D
// pair runs. Separate region from the rich-mode DW scratch
// (DWRichGemmEmitter.cpp's kDWIm2colScratchOffsetFromOut) so a model that
// somehow mixes both paths can't collide; in practice a single fragment only
// ever takes one branch.
constexpr uint64_t kDWCompatOutBufferBase = 0x82000000ULL; // CDC_ISP_OUT0_BASE
constexpr uint64_t kDWCompatPlanarScratchOffsetFromOut = 96ULL * 1024 * 1024;
constexpr uint64_t kDWCompatInBufferBase = 0x81000000ULL;  // CDC_RAW_IN0_BASE

static constexpr int64_t kDWRequantShift = 30;

static inline void quantizeMultiplier(double double_multiplier, int32_t *quantized_multiplier, int32_t *shift) {
  if (double_multiplier <= 0.0) {
    *quantized_multiplier = 0;
    *shift = 0;
    return;
  }
  double m = double_multiplier * static_cast<double>(1ULL << kDWRequantShift);
  int64_t m_fixed = static_cast<int64_t>(std::round(m));
  if (m_fixed > 2147483647LL) m_fixed = 2147483647LL;
  if (m_fixed < -2147483648LL) m_fixed = -2147483648LL;
  *quantized_multiplier = static_cast<int32_t>(m_fixed);
  *shift = -static_cast<int32_t>(kDWRequantShift);
}

/// Per-channel requantisation of a depthwise layer exactly as HasNpuTop applies it
/// (gvu_quant.h::requant: clamp8(sat16(HALF_UP((acc*S) >> 30)) + zp)). Shared by the HasNpuTop
/// path and the CPU path so `dw-backend=cpu` and `=has` produce identical bytes.
struct DWRequantParams {
  std::vector<int32_t> bias_folded;   // bias[c] - zp_in * sum(w[c])   (padding value = zp_in)
  std::vector<int32_t> multiplier;    // S[c] = llround(s_in * s_w[c] / s_out * 2^30)
  std::vector<int32_t> shift_per_ch;
  int32_t shift = 30;
  int32_t rounding = 0;
  int32_t out_zp, act_min, act_max;   // act_min/max in int8: none = [-128,127], ReLU = [zp,127]
};

using PendingOBP = OBPEpilogueState;

bool computeDWRequantParams(const PendingOBP &obp, llvm::ArrayRef<float> wScales, float inScale,
                            float outScale, int32_t inZp, int32_t outZp, uint8_t actMode,
                            DWRequantParams &out, std::string &why) {
  if (actMode > 1) {
    why = "actMode other than none / ReLU";
    return false;
  }
  const size_t ic = wScales.size();
  if (ic == 0) {
    why = "channels count is 0";
    return false;
  }
  if (obp.kernel_data.size() % ic != 0) {
    why = "kernel_data size not multiple of channels";
    return false;
  }
  const size_t K = obp.kernel_data.size() / ic;
  const char *env_dwq = std::getenv("NEON_DWQ_ROUNDING");
  out.rounding = (env_dwq && std::strcmp(env_dwq, "1") == 0) ? 1 : 0;
  out.bias_folded.resize(ic);
  out.multiplier.resize(ic);
  if (out.rounding == 1) {
    out.shift_per_ch.resize(ic);
    out.shift = 0;
  } else {
    out.shift = 30;
  }
  out.out_zp = outZp;
  out.act_min = (actMode == 1) ? std::max<int32_t>(-128, outZp) : -128;
  out.act_max = 127;

  for (size_t c = 0; c < ic; ++c) {
    int32_t b = (c < obp.bias_data.size()) ? obp.bias_data[c] : 0;
    out.bias_folded[c] = b;

    const double s = static_cast<double>(inScale) *
                     static_cast<double>(c < wScales.size() ? wScales[c] : 1.0f) /
                     static_cast<double>(outScale != 0.0f ? outScale : 1.0f);
    int32_t m = 0, sh = 0;
    if (out.rounding == 1) {
      tfl::quantizeMultiplier(s, &m, &sh);
      out.multiplier[c] = m;
      out.shift_per_ch[c] = sh;
    } else {
      quantizeMultiplier(s, &m, &sh);
      out.multiplier[c] = m;
    }
  }
  return true;
}

bool emitDWConvCpuQ(NSMEmitContext &ctx, mlir::accel::ComputeOp computeOp,
                    uint32_t ih, uint32_t iw, uint32_t ic,
                    uint32_t kh, uint32_t kw,
                    uint16_t stride_h, uint16_t stride_w,
                    uint16_t pad_h, uint16_t pad_w,
                    uint16_t dilation_h, uint16_t dilation_w,
                    uint32_t ho, uint32_t wo,
                    float in_scale, float out_scale,
                    int32_t in_zp, int32_t out_zp,
                    int64_t act_mode,
                    llvm::ArrayRef<float> weight_scales,
                    bool nchw, bool toVCore) {
  const int64_t K = static_cast<int64_t>(kh) * kw;
  if (static_cast<int64_t>(ctx.pending_obp_.kernel_data.size()) < K * ic) {
    computeOp.emitError("DWConvCpuQ: missing kernel data");
    return false;
  }
  DWRequantParams p;
  std::string why;
  if (!computeDWRequantParams(ctx.pending_obp_, weight_scales, in_scale, out_scale,
                              in_zp, out_zp, static_cast<uint8_t>(act_mode), p, why)) {
    computeOp.emitError(llvm::Twine("DWConvCpuQ: ") + why);
    return false;
  }

  // Weight buffer layout:
  // 1. weights [C][KH][KW] int8 (transformed from raw_kernel[k * ic + c] to w[c][k])
  std::vector<int8_t> w_oihw(static_cast<size_t>(ic) * K);
  for (uint32_t c = 0; c < ic; ++c) {
    for (int64_t k = 0; k < K; ++k) {
      w_oihw[c * K + k] = ctx.pending_obp_.kernel_data[k * ic + c];
    }
  }

  ctx.activeEmitter->alignWeights(16);
  uint64_t w_off = ctx.activeEmitter->appendWeights(w_oihw.data(), w_oihw.size());
  ctx.activeEmitter->alignWeights(16);
  uint64_t b_off = ctx.activeEmitter->appendWeights(p.bias_folded.data(), p.bias_folded.size() * sizeof(int32_t));
  ctx.activeEmitter->alignWeights(16);
  uint64_t m_off = ctx.activeEmitter->appendWeights(p.multiplier.data(), p.multiplier.size() * sizeof(int32_t));
  uint64_t s_off = UINT64_MAX;
  if (p.rounding == 1) {
    s_off = ctx.activeEmitter->appendWeights(p.shift_per_ch.data(), p.shift_per_ch.size() * sizeof(int32_t));
  }

  NeonCPUFallbackDWConvQInstr instr = {};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_DWCONV_Q;
  instr.layout = nchw ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;
  instr.rounding = p.rounding; // 0 = HasNpuTop rounding, 1 = TFLite rounding
  instr.channels = ic;
  instr.input_h = ih;
  instr.input_w = iw;
  instr.output_h = ho;
  instr.output_w = wo;
  instr.kernel_h = kh;
  instr.kernel_w = kw;
  instr.stride_h = stride_h;
  instr.stride_w = stride_w;
  instr.dilation_h = dilation_h;
  instr.dilation_w = dilation_w;
  instr.pad_top = pad_h;
  instr.pad_left = pad_w;
  instr.input_zero_point = in_zp;
  instr.output_zero_point = out_zp;
  instr.act_min = p.act_min;
  instr.act_max = p.act_max;
  instr.shift = p.shift;
  instr.weight_offset = w_off;
  instr.bias_offset = b_off;
  instr.multiplier_offset = m_off;

  if (toVCore) {
    // has-dw-backend=vcore: same layer and weight blocks as DWCONV_Q, handed to the target's vector-core
    // code generator (CpuOpEmitHook.h) instead of one blocking CPU_FALLBACK record.
    if (!ctx.cpuOpHook) {
      computeOp.emitError(llvm::Twine("dw_backend=vcore: target '") + ctx.targetName +
                          "' has no vector-core code generator (VCORE_*); use has-dw-backend=has|native|cpu");
      return false;
    }
    DWConvQRequest req{instr, s_off, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx};
    return mlir::succeeded(ctx.cpuOpHook->emitDWConvQ(req, *ctx.activeEmitter, computeOp.getOperation()));
  }
  ctx.activeEmitter->appendCPUFallbackDWConvQ(instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  return true;
}


// Backend 2 (has-dw-backend=native, and every layer HasNpuTop cannot run; PLAN_has_tiling_search_v2.md
// §9.8): the native compat path.
// Emits: one NATIVE_CONFIG + one OBP_CONFIG (whole layer), then per channel:
// one NEON_CPU_FALLBACK_DW_IM2COL (planar extraction) + a minimal per-channel
// weight-only serialize() call + ceil(M/sa_tile) x [DMA_READ, CONV2D, DMA_WRITE] pairs.
// Returns false to let the caller fall back to CPU_FALLBACK DWCONV.
bool emitDWConvCompat(mlir::accel::ComputeOp computeOp, NSMEmitContext &ctx,
                      uint32_t ih, uint32_t iw, uint32_t ic,
                      uint32_t kh, uint32_t kw,
                      uint16_t stride_h, uint16_t stride_w,
                      uint16_t pad_h, uint16_t pad_w,
                      uint16_t dilation_h, uint16_t dilation_w,
                      uint32_t ho, uint32_t wo,
                      float in_scale, float out_scale, int32_t in_zp, int32_t out_zp,
                      int64_t act_mode,
                      const llvm::SmallVector<float> &weight_scales,
                      uint64_t tile_bytes, uint32_t sa_tile,
                      bool nchw) {
  const std::vector<int8_t> &raw_kernel = ctx.pending_obp_.kernel_data;
  const std::vector<int32_t> &bias_data = ctx.pending_obp_.bias_data;
  const int64_t K = static_cast<int64_t>(kh) * kw;
  if (static_cast<int64_t>(raw_kernel.size()) < K * ic)
    return false;

  // ---- (c) One combined oc_padded-wide bias / multiplier / shift array, back to
  // back, matching Conv2DOBPSerializer::serialize()'s own layout exactly
  // (OpParamSerializer.cpp:109-134) so NPUV4Runtime's derived
  // multiplier/shift pointers (obp_bias_base_ + oc_padded*4, .. + 2*oc_padded*4)
  // land on the right data. ----
  const uint32_t oc_padded = (ic + sa_tile - 1) / sa_tile * sa_tile;
  std::vector<int32_t> bias_combined(oc_padded, 0);
  std::vector<int32_t> mult_combined(oc_padded, 0);
  std::vector<int32_t> shift_combined(oc_padded, 0);
  for (uint32_t c = 0; c < ic; ++c) {
    bias_combined[c] = (c < bias_data.size()) ? bias_data[c] : 0;
    double eff_scale = (static_cast<double>(in_scale) *
                        static_cast<double>(c < weight_scales.size() ? weight_scales[c] : 1.0f)) /
                       static_cast<double>(out_scale != 0.0f ? out_scale : 1.0f);
    int32_t qmult = 0;
    int32_t qshift = 0;
    quantizeMultiplier(eff_scale, &qmult, &qshift);
    mult_combined[c] = qmult;
    shift_combined[c] = qshift;
  }

  // 2. Serialize weights for each channel first so bias_off is strictly > 0
  std::vector<uint64_t> weight_offset_c(ic, 0);
  for (uint32_t c = 0; c < ic; ++c) {
    std::vector<int8_t> kernel_c(K, 0);
    for (int64_t k = 0; k < K; ++k)
      kernel_c[k] = raw_kernel[k * ic + c];

    Conv2DOBPSerializer wserializer;
    wserializer.kernelData = kernel_c;
    wserializer.OC = 1;
    wserializer.KH = kh;
    wserializer.KW = kw;
    wserializer.CI = 1;
    wserializer.biasData = llvm::ArrayRef<int32_t>(&bias_combined[c], 1);
    int64_t mult64 = mult_combined[c];
    wserializer.multiplierData = llvm::ArrayRef<int64_t>(reinterpret_cast<int64_t *>(&mult64), 1);
    wserializer.shift = shift_combined[c];
    wserializer.roundTerm = 0;

    auto woff = wserializer.serialize(*ctx.activeEmitter);
    if (woff.empty() || !woff.count("kernel")) {
      if (c == 0) return false;
      computeOp.emitError("DW compat: per-channel weight serialize failed after channel 0 succeeded");
      ctx.lowering_failed_ = true;
      return true;
    }
    weight_offset_c[c] = woff["kernel"].first;
  }

  // 3. Append combined bias, multiplier, shift tables back-to-back
  ctx.activeEmitter->alignWeights(16);
  uint64_t bias_off = ctx.activeEmitter->appendWeights(bias_combined.data(), bias_combined.size() * sizeof(int32_t));
  uint64_t mult_off = ctx.activeEmitter->appendWeights(mult_combined.data(), mult_combined.size() * sizeof(int32_t));
  uint64_t shift_off = ctx.activeEmitter->appendWeights(shift_combined.data(), shift_combined.size() * sizeof(int32_t));

  if (!ctx.hasEmittedDWNativeConfig) {
    NeonNativeConfigInstr native_cfg = {};
    native_cfg.opcode = NeonOpcode::NATIVE_CONFIG;
    native_cfg.profile = 0;
    native_cfg.stride_h = stride_h;      native_cfg.stride_w = stride_w;
    native_cfg.pad_h = pad_h;            native_cfg.pad_w = pad_w;
    native_cfg.dilation_h = dilation_h;  native_cfg.dilation_w = dilation_w;
    native_cfg.kernel_h = kh;            native_cfg.kernel_w = kw;
    native_cfg.input_h = ih;             native_cfg.input_w = iw;
    native_cfg.channels_in = 1;          // (a) — every DMA_READ gathers one pre-extracted planar channel
    native_cfg.output_h = ho;            native_cfg.output_w = wo;
    native_cfg.channels_out = ic;        // (d) — DMA_WRITE needs the REAL total to interleave correctly
    native_cfg.input_offset = static_cast<uint64_t>(static_cast<int64_t>(in_zp));
    native_cfg.weight_offset = 0;
    native_cfg.bias_offset = bias_off;   // anchors obp_bias_base_ — see (c)
    native_cfg.output_offset = tile_bytes * 2;
    native_cfg.act_mode = static_cast<uint8_t>(act_mode);
    native_cfg.output_zero_point = out_zp;
    native_cfg.act_layout = nchw ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;
    ctx.activeEmitter->appendNativeConfig(native_cfg, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

    NeonOBPConfigInstr obp_cfg = {};
    obp_cfg.opcode = NeonOpcode::OBP_CONFIG;
    obp_cfg.lane_count = static_cast<uint8_t>(sa_tile);
    obp_cfg.cfg = (1u << 0) | (1u << 1);
    obp_cfg.bias_offset = bias_off;
    obp_cfg.scale_offset = mult_off;
    obp_cfg.shift_offset = shift_off;
    obp_cfg.lut_offset = 0;
    ctx.activeEmitter->appendOBPConfig(obp_cfg, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

    NeonDMAInstr dma_wgt = {};
    dma_wgt.opcode = NeonOpcode::DMA_READ;
    dma_wgt.channel = 1;
    dma_wgt.src_offset = 0;
    dma_wgt.dst_offset = 0;
    dma_wgt.size_bytes = 1;
    ctx.activeEmitter->appendDMA(dma_wgt, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

    ctx.hasEmittedDWNativeConfig = true;
  }

  const uint64_t planar_scratch_base = kDWCompatOutBufferBase + kDWCompatPlanarScratchOffsetFromOut;
  const uint64_t planar_bytes_per_channel = static_cast<uint64_t>(ih) * iw;
  const uint32_t M = ho * wo;
  const uint32_t num_m_tiles = (M + sa_tile - 1) / sa_tile;

  for (uint32_t c = 0; c < ic; ++c) {
    if (!nchw) {
      // ---- (a) Extract channel c into its own planar [IH][IW] scratch block. ----
      NeonCPUFallbackDWIm2ColInstr extract = {};
      extract.opcode = NeonOpcode::CPU_FALLBACK;
      extract.fallback_id = NEON_CPU_FALLBACK_DW_IM2COL;
      extract.src_offset = kDWCompatInBufferBase + c;
      extract.dst_offset = planar_scratch_base + static_cast<uint64_t>(c) * planar_bytes_per_channel;
      extract.ih = ih; extract.iw = iw;
      extract.channel_stride = ic;
      extract.kh = 1; extract.kw = 1;
      extract.stride_h = 1; extract.stride_w = 1;
      extract.dilation_h = 1; extract.dilation_w = 1;
      extract.pad_t = 0; extract.pad_l = 0;
      extract.ho = ih; extract.wo = iw;
      extract.input_zero_point = in_zp;
      ctx.activeEmitter->appendCPUFallbackDWIm2Col(extract, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    }

    for (uint32_t t = 0; t < num_m_tiles; ++t) {
      const uint32_t tile_row = t * sa_tile;

      NeonDMAInstr dma_read = {};
      dma_read.opcode = NeonOpcode::DMA_READ;
      dma_read.channel = 0;
      // NCHW: channel c is already the contiguous plane at fragment_input + c*H*W; a relative
      // src_offset (< 0x80000000) is rebased onto the fragment input by main.cpp (F6).
      dma_read.src_offset = nchw
          ? static_cast<uint64_t>(c) * planar_bytes_per_channel
          : planar_scratch_base + static_cast<uint64_t>(c) * planar_bytes_per_channel;
      dma_read.dst_offset = 0;
      dma_read.tile_row = tile_row;
      dma_read.size_bytes = static_cast<uint32_t>(planar_bytes_per_channel);
      ctx.activeEmitter->appendDMA(dma_read, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

      NeonConv2DInstr conv = {};
      conv.opcode = NeonOpcode::CONV2D;
      conv.dtype = ctx.modelDtype;
      conv.stride_h = stride_h;       conv.stride_w = stride_w;
      conv.pad_h = pad_h;             conv.pad_w = pad_w;
      conv.dilation_h = dilation_h;   conv.dilation_w = dilation_w;
      conv.kernel_h = kh;             conv.kernel_w = kw;
      conv.input_h = static_cast<uint16_t>(sa_tile);
      conv.input_w = static_cast<uint16_t>(sa_tile);
      conv.channels_in = 1;
      conv.channels_out = 1;
      conv.input_offset = 0;
      conv.weight_offset = weight_offset_c[c];
      conv.bias_offset = bias_off + static_cast<uint64_t>(c) * sizeof(int32_t);
      conv.output_offset = tile_bytes * 2;
      conv.act_mode = static_cast<uint8_t>(act_mode);
      conv.has_skip = 0;
      conv.skip_offset = 0;
      conv.requant_offset = 0;
      conv.output_zero_point = out_zp;
      ctx.activeEmitter->appendConv2D(conv, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

      NeonDMAInstr dma_write = {};
      dma_write.opcode = NeonOpcode::DMA_WRITE;
      dma_write.channel = 2;
      dma_write.size_bytes = 1;
      dma_write.src_offset = tile_bytes * 2;
      dma_write.dst_offset = (static_cast<uint64_t>(tile_row) * ic + c) * sizeof(int32_t);
      ctx.activeEmitter->appendDMA(dma_write, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    }
  }

  return true;
}

// Backend 1 (has-dw-backend=has, PLAN_has_tiling_search_v2.md §9.8): --compute-tile-sizes routed
// the layer to HasNpuTop and stored its plan in nsm_config.has_tiling. The layer is written in
// its dense block-diagonal form (W[c][c'] = 0 for c != c' -- the same math); emitHasConv emits it
// whole or as channel groups (plan.dw_group), taking only the diagonal blocks. Same per-channel
// bias and multiplier as emitDWConvCompat (shift 30). Returns false with `why` set, before
// anything is emitted, when the layer cannot be written.
bool emitDWConvHas(NSMEmitContext &ctx, const HasTilePlan &plan, uint32_t ih, uint32_t iw,
                   uint32_t ic, uint32_t kh, uint32_t kw, uint16_t stride, uint32_t ho, uint32_t wo,
                   float in_scale, float out_scale, int32_t in_zp, int32_t out_zp, int64_t act_mode,
                   const llvm::SmallVector<float> &weight_scales, bool nchw, std::string &why) {
  const int64_t K = static_cast<int64_t>(kh) * kw;
  if (!nchw || static_cast<int64_t>(ctx.pending_obp_.kernel_data.size()) < K * ic ||
      (act_mode != 0 && act_mode != 1)) {
    why = "needs NCHW, weights, act none/ReLU";
    return false;
  }
  HasConvLayer L;
  L.in_c = L.out_c = ic; L.in_h = ih; L.in_w = iw; L.out_h = ho; L.out_w = wo;
  L.kh = kh; L.kw = kw; L.stride = stride;
  L.in_zp = in_zp; L.out_zp = out_zp;
  // Raw DW kernel is [kh*kw][C] (emitDWConvCompat reads raw_kernel[k * ic + c]).
  L.w_oihw.assign(static_cast<size_t>(ic) * ic * K, 0);
  for (uint32_t c = 0; c < ic; ++c)
    for (int64_t k = 0; k < K; ++k)
      L.w_oihw[(static_cast<size_t>(c) * ic + c) * K + k] = ctx.pending_obp_.kernel_data[k * ic + c];
  for (uint32_t c = 0; c < ic; ++c) {
    L.bias.push_back(c < ctx.pending_obp_.bias_data.size() ? ctx.pending_obp_.bias_data[c] : 0);
    const double s = static_cast<double>(in_scale) *
                     static_cast<double>(c < weight_scales.size() ? weight_scales[c] : 1.0f) /
                     static_cast<double>(out_scale != 0.0f ? out_scale : 1.0f);
    int32_t m = 0, sh = 0;
    quantizeMultiplier(s, &m, &sh);
    L.mult.push_back(m);
  }
  L.shift = static_cast<uint32_t>(kDWRequantShift);
  if (act_mode == 1) {       // ReLU: clamp at the output zero point (TFLite activation range)
    L.use_lut = true;
    L.lut = buildBakedActivationLut(1, {}, out_zp, 0, out_zp, 0, 0);
  }
  return plan.cpu_direct ? emitCdConv(L, plan, ctx, why) : emitHasConv(L, plan, ctx, why);
}

} // namespace

void emitDWConv(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr,
                NSMEmitContext &ctx, uint64_t tile_bytes, uint32_t sa_tile) {
  if (ctx.dw_instr_emitted_)
    return;

  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    computeOp.emitError("Missing 'param' dictionary in npu_mlir.nsm_config for DWCONV");
    ctx.lowering_failed_ = true;
    return;
  }

  const bool nchw = [&] {
    auto a = paramDict.getAs<mlir::StringAttr>("layout");
    return a && a.getValue() == "NCHW";
  }();

  auto geomDict = dictAttr.getAs<mlir::DictionaryAttr>("geometry");
  if (!geomDict) {
    computeOp.emitError("Missing 'geometry' dictionary in npu_mlir.nsm_config for DWCONV");
    ctx.lowering_failed_ = true;
    return;
  }

  uint32_t ih = 16, iw = 16, ic = 16;
  if (auto inShape = geomDict.getAs<mlir::ArrayAttr>("input_shape")) {
    if (inShape.size() == 4) {
      ih = mlir::cast<mlir::IntegerAttr>(inShape[1]).getInt();
      iw = mlir::cast<mlir::IntegerAttr>(inShape[2]).getInt();
      ic = mlir::cast<mlir::IntegerAttr>(inShape[3]).getInt();
    }
  }

  uint32_t kh = 3, kw = 3;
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

  uint16_t pad_h = 1, pad_w = 1;
  if (auto pads = paramDict.getAs<mlir::ArrayAttr>("pads")) {
    if (pads.size() == 4) {
      pad_h = mlir::cast<mlir::IntegerAttr>(pads[0]).getInt();
      pad_w = mlir::cast<mlir::IntegerAttr>(pads[1]).getInt();
    }
  }

  uint16_t dilation_h = 1, dilation_w = 1;
  if (auto dilations = paramDict.getAs<mlir::ArrayAttr>("dilations")) {
    if (dilations.size() == 2) {
      dilation_h = mlir::cast<mlir::IntegerAttr>(dilations[0]).getInt();
      dilation_w = mlir::cast<mlir::IntegerAttr>(dilations[1]).getInt();
    }
  }

  uint32_t ho = (ih + 2 * pad_h - (kh - 1) * dilation_h - 1) / stride_h + 1;
  uint32_t wo = (iw + 2 * pad_w - (kw - 1) * dilation_w - 1) / stride_w + 1;
  if (auto outShape = geomDict.getAs<mlir::ArrayAttr>("output_shape")) {
    if (outShape.size() == 4) {
      ho = mlir::cast<mlir::IntegerAttr>(outShape[1]).getInt();
      wo = mlir::cast<mlir::IntegerAttr>(outShape[2]).getInt();
    }
  }

  float in_scale = 1.0f;
  if (auto sInAttr = paramDict.getAs<mlir::FloatAttr>("scale_in"))
    in_scale = static_cast<float>(sInAttr.getValueAsDouble());

  float out_scale = 1.0f;
  if (auto sOutAttr = paramDict.getAs<mlir::FloatAttr>("scale_out"))
    out_scale = static_cast<float>(sOutAttr.getValueAsDouble());

  int32_t in_zp = 0;
  if (auto inZpAttr = paramDict.getAs<mlir::IntegerAttr>("input_zero_point")) {
    in_zp = static_cast<int32_t>(inZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  ctx.modelInputZeroPoint = in_zp;

  int32_t out_zp = -128;
  if (auto outZpAttr = paramDict.getAs<mlir::IntegerAttr>("output_zero_point")) {
    out_zp = static_cast<int32_t>(outZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  ctx.modelOutputZeroPoint = out_zp;

  int64_t act_mode = 0;
  if (auto actModeAttr = paramDict.getAs<mlir::IntegerAttr>("act_mode"))
    act_mode = actModeAttr.getInt();
  if (act_mode == 0 && computeOp->hasAttr("do_relu")) {
    if (auto bAttr = computeOp->getAttrOfType<mlir::BoolAttr>("do_relu")) {
      if (bAttr.getValue()) act_mode = 1;
    }
  }

  llvm::SmallVector<float> weight_scales;
  if (auto swAttr = paramDict.getAs<mlir::DenseF64ArrayAttr>("scales_w")) {
    for (double s : swAttr.asArrayRef())
      weight_scales.push_back(static_cast<float>(s));
  }
  if (weight_scales.empty())
    weight_scales.resize(ic, 1.0f);

  // Backend 3 (has-dw-backend=cpu, PLAN_VP_FX1_C906_DEVICE.md D4): the whole layer as one
  // CPU_FALLBACK DWCONV_Q (NCHW or NHWC), hardware rounding: bytes identical to backend 1.
  // Backend 4 (has-dw-backend=vcore): the same layer as vector-core tiles through ctx.cpuOpHook.
  if (auto b = dictAttr.getAs<mlir::StringAttr>("dw_backend");
      b && (b.getValue() == "cpu" || b.getValue() == "vcore")) {
    ctx.dw_instr_emitted_ = true;
    if (!emitDWConvCpuQ(ctx, computeOp, ih, iw, ic, kh, kw, stride_h, stride_w, pad_h, pad_w,
                        dilation_h, dilation_w, ho, wo, in_scale, out_scale, in_zp, out_zp,
                        act_mode, weight_scales, nchw, /*toVCore=*/b.getValue() == "vcore"))
      ctx.lowering_failed_ = true;
    return;
  }

  // Two backends (has-dw-backend, PLAN_has_tiling_search_v2.md §9.8). --compute-tile-sizes made
  // the choice: a plan in nsm_config.has_tiling selects HasNpuTop (backend 1); without one, native
  // dispatch takes the compat path (backend 2) and rich dispatch the rich GEMM path.
  if (HasTilePlan hasPlan; hasPlanFromConfig(dictAttr, hasPlan)) {
    ctx.dw_instr_emitted_ = true;
    std::string why;
    if (!emitDWConvHas(ctx, hasPlan, ih, iw, ic, kh, kw, stride_h, ho, wo, in_scale, out_scale,
                       in_zp, out_zp, act_mode, weight_scales, nchw, why)) {
      computeOp.emitError(llvm::Twine("HAS_CONV2D (depthwise): ") + why);
      ctx.lowering_failed_ = true;
    }
    return;
  }

  if (ctx.richMode) {
    // ---- Rich path: NPU GEMM_FUSED via the native rich MMIO interface ----
    int64_t M = static_cast<int64_t>(ho) * static_cast<int64_t>(wo);
    int64_t K = static_cast<int64_t>(kh) * static_cast<int64_t>(kw);
    llvm::SmallVector<double> w_scales_d;
    for (float s : weight_scales) w_scales_d.push_back(static_cast<double>(s));
    RichPlan plan = planRichGemm(
        w_scales_d, static_cast<double>(in_scale), static_cast<double>(out_scale),
        in_zp, out_zp, /*z_cv=*/0, act_mode,
        kh, kw, M, K, /*OC=*/ic,
        ctx.pending_obp_.bias_data, /*multiplier_data=*/{}, /*requant_shift=*/0,
        ctx.pending_obp_.kernel_data, /*kernel_is_oc_major=*/false,
        ih, iw, ic, stride_h, stride_w, dilation_h, dilation_w, pad_h, pad_w, ho, wo,
        ctx.a_bank_size_, ctx.c_buffer_size_, ctx.b_bank_size_);
    if (plan.status == RichEligibility::Ok) {
      emitDWRichGemmSlices(computeOp, ctx, plan, M, K, ic,
                           ih, iw, stride_h, stride_w, dilation_h, dilation_w,
                           pad_h, pad_w, ho, wo, in_zp, nchw);
      ctx.dw_instr_emitted_ = true;
      return;
    }
    // fall through to CPU_FALLBACK below on SramOverflow/Im2colTooLarge
  } else {
    // ---- Backend 2, compat path: CDC Compat GEMM Bank, one channel per dispatch ----
    if (emitDWConvCompat(computeOp, ctx, ih, iw, ic, kh, kw,
                         stride_h, stride_w, pad_h, pad_w, dilation_h, dilation_w,
                         ho, wo, in_scale, out_scale, in_zp, out_zp, act_mode, weight_scales,
                         tile_bytes, sa_tile, nchw)) {
      ctx.dw_instr_emitted_ = true;
      return;
    }
    if (ctx.lowering_failed_) return;
    // fall through to CPU_FALLBACK below (channel-0 weight serialize failure only)
  }

  // ---- Defensive fallback: CPU_FALLBACK DWCONV (unchanged from prior plan) ----
  if (nchw) {
    computeOp.emitError("DWCONV CPU fallback is NHWC-only; NCHW depthwise must lower natively or rich");
    ctx.lowering_failed_ = true;
    return;
  }
  uint64_t w_off = 0;
  if (!ctx.pending_obp_.kernel_data.empty()) {
    ctx.activeEmitter->alignWeights(16);
    w_off = ctx.activeEmitter->appendWeights(
        ctx.pending_obp_.kernel_data.data(),
        ctx.pending_obp_.kernel_data.size());
  }

  uint64_t b_off = 0;
  if (!ctx.pending_obp_.bias_data.empty()) {
    ctx.activeEmitter->alignWeights(16);
    b_off = ctx.activeEmitter->appendWeights(
        ctx.pending_obp_.bias_data.data(),
        ctx.pending_obp_.bias_data.size() * sizeof(int32_t));
  }

  NeonCPUFallbackDWConvInstr instr{};
  instr.opcode = NeonOpcode::CPU_FALLBACK;
  instr.fallback_id = NEON_CPU_FALLBACK_DWCONV;
  instr.stride_h = stride_h;
  instr.stride_w = stride_w;
  instr.pad_h = pad_h;
  instr.pad_w = pad_w;
  instr.dilation_h = dilation_h;
  instr.dilation_w = dilation_w;
  instr.input_h = ih;
  instr.input_w = iw;
  instr.channels = ic;
  instr.kernel_h = kh;
  instr.kernel_w = kw;
  instr.src_offset = 0;
  instr.dst_offset = 0;
  instr.weight_offset = w_off;
  instr.bias_offset = b_off;
  instr.input_scale = in_scale;
  instr.input_zero_point = in_zp;
  instr.output_scale = out_scale;
  instr.output_zero_point = out_zp;

  ctx.activeEmitter->appendCPUFallbackDWConv(instr, weight_scales.data(), weight_scales.size(), ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.dw_instr_emitted_ = true;
}

} // namespace npu_mlir
