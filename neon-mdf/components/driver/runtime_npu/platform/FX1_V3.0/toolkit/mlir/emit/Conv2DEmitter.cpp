#include "npu_mlir/Support/TargetContract.h"
#include "Conv2DEmitter.h"
#include "RichGemmEmitter.h"
#include "HasConvEmitter.h"
#include "CpuDirectConvEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/LegacyNativeConv.h"
#include <algorithm>
#include "mlir/IR/BuiltinAttributes.h"


namespace npu_mlir {

void emitConv2D(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx, uint64_t tile_bytes, uint32_t sa_tile, uint64_t out_channel_idx, uint32_t skipTensorIdx) {
  NeonConv2DInstr conv = {};
  conv.opcode = NeonOpcode::CONV2D;
  conv.dtype = ctx.modelDtype;

  if (auto dtypeAttr = dictAttr.getAs<mlir::StringAttr>("dtype")) {
    if (dtypeAttr.getValue() == "FP32" ||
        dtypeAttr.getValue() == "FLOAT32") {
      ctx.modelDtype = NeonDtype::FLOAT32;
      conv.dtype = NeonDtype::FLOAT32;
    } else if (dtypeAttr.getValue() == "INT8") {
      ctx.modelDtype = NeonDtype::INT8;
      conv.dtype = NeonDtype::INT8;
    }
  }

  conv.dilation_h = 1;
  conv.dilation_w = 1;

  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    computeOp.emitError("Missing 'param' dictionary in npu_mlir.nsm_config");
    ctx.lowering_failed_ = true;
    return;
  }

  // Geometry arrays stay logical NHWC; this says how memory is laid out (plan §2.4).
  const bool nchw = [&] {
    auto a = paramDict.getAs<mlir::StringAttr>("layout");
    return a && a.getValue() == "NCHW";
  }();

  if (auto inputZpAttr =
          paramDict.getAs<mlir::IntegerAttr>("input_zero_point")) {
    ctx.modelInputZeroPoint = static_cast<int32_t>(inputZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  if (auto convZpAttr =
          paramDict.getAs<mlir::IntegerAttr>("conv_output_zero_point")) {
    ctx.convOutputZeroPoint = static_cast<int32_t>(convZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  if (auto outputZpAttr =
          paramDict.getAs<mlir::IntegerAttr>("output_zero_point")) {
    ctx.modelOutputZeroPoint = static_cast<int32_t>(outputZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  if (auto sigZpAttr =
          paramDict.getAs<mlir::IntegerAttr>("silu_sigmoid_zp")) {
    ctx.siluSigmoidZeroPoint = static_cast<int32_t>(sigZpAttr.getInt());
  }
  if (auto sScaleAttr =
          paramDict.getAs<mlir::IntegerAttr>("silu_mul_scale")) {
    ctx.siluMulScale = sScaleAttr.getInt();
    ctx.hasSiluMulParams = true;
  }
  if (auto sShiftAttr =
          paramDict.getAs<mlir::IntegerAttr>("silu_mul_shift")) {
    ctx.siluMulShift = static_cast<int32_t>(sShiftAttr.getInt());
  }

  auto stridesAttr = paramDict.getAs<mlir::ArrayAttr>("strides");
  if (!stridesAttr || stridesAttr.size() < 2) {
    computeOp.emitError("Missing or invalid 'strides' in param");
    ctx.lowering_failed_ = true;
    return;
  }
  conv.stride_h = mlir::cast<mlir::IntegerAttr>(stridesAttr[0]).getInt();
  conv.stride_w = mlir::cast<mlir::IntegerAttr>(stridesAttr[1]).getInt();

  auto padsAttr = paramDict.getAs<mlir::ArrayAttr>("pads");
  if (!padsAttr || padsAttr.size() < 2) {
    computeOp.emitError("Missing or invalid 'pads' in param");
    ctx.lowering_failed_ = true;
    return;
  }
  conv.pad_h = mlir::cast<mlir::IntegerAttr>(padsAttr[0]).getInt();
  conv.pad_w = mlir::cast<mlir::IntegerAttr>(padsAttr[1]).getInt();

  auto kernelAttr = paramDict.getAs<mlir::ArrayAttr>("kernel_shape");
  if (!kernelAttr || kernelAttr.size() < 2) {
    computeOp.emitError("Missing or invalid 'kernel_shape' in param");
    ctx.lowering_failed_ = true;
    return;
  }
  conv.kernel_h = mlir::cast<mlir::IntegerAttr>(kernelAttr[0]).getInt();
  conv.kernel_w = mlir::cast<mlir::IntegerAttr>(kernelAttr[1]).getInt();

  auto geomDict = dictAttr.getAs<mlir::DictionaryAttr>("geometry");
  if (!geomDict) {
    computeOp.emitError("Missing 'geometry' dictionary in npu_mlir.nsm_config");
    ctx.lowering_failed_ = true;
    return;
  }

  auto inShapeAttr = geomDict.getAs<mlir::ArrayAttr>("input_shape");
  if (!inShapeAttr || inShapeAttr.size() != 4) {
    computeOp.emitError("Missing or invalid 'input_shape' in geometry");
    ctx.lowering_failed_ = true;
    return;
  }
  conv.input_h = mlir::cast<mlir::IntegerAttr>(inShapeAttr[1]).getInt();
  conv.input_w = mlir::cast<mlir::IntegerAttr>(inShapeAttr[2]).getInt();
  conv.channels_in = mlir::cast<mlir::IntegerAttr>(inShapeAttr[3]).getInt();

  auto outShapeAttr = geomDict.getAs<mlir::ArrayAttr>("output_shape");
  if (!outShapeAttr || outShapeAttr.size() != 4) {
    computeOp.emitError("Missing or invalid 'output_shape' in geometry");
    ctx.lowering_failed_ = true;
    return;
  }
  conv.channels_out = mlir::cast<mlir::IntegerAttr>(outShapeAttr[3]).getInt();

  // K x C_in split: --compute-tile-sizes routed this layer to the V4.7 HasNpuTop and stored
  // its tile plan in nsm_config.has_tiling. Serialize it as ONE whole-layer HAS_CONV2D
  // (weights in SAURIA order with Cin parts, per-channel tables, baked LUT). The routing
  // already checked NCHW, equal strides and dilation 1.
  if (HasTilePlan hasPlan; hasPlanFromConfig(dictAttr, hasPlan)) {
    if (ctx.has_conv_emitted_)
      return;
    ctx.has_conv_emitted_ = true;
    if (skipTensorIdx != UINT32_MAX || !nchw || ctx.pending_obp_.kernel_data.empty()) {
      computeOp.emitError("HAS_CONV2D needs an NCHW conv with weights and no fused residual");
      ctx.lowering_failed_ = true;
      return;
    }
    int64_t has_act = 0;
    if (auto a = paramDict.getAs<mlir::IntegerAttr>("act_mode"))
      has_act = a.getInt();
    if (has_act == 0 && computeOp->hasAttr("do_relu"))
      if (auto b = computeOp->getAttrOfType<mlir::BoolAttr>("do_relu"))
        has_act = b.getValue() ? 1 : 0;

    HasConvLayer L;
    L.in_c = conv.channels_in;  L.in_h = conv.input_h;  L.in_w = conv.input_w;
    L.out_c = conv.channels_out;
    L.out_h = mlir::cast<mlir::IntegerAttr>(outShapeAttr[1]).getInt();
    L.out_w = mlir::cast<mlir::IntegerAttr>(outShapeAttr[2]).getInt();
    L.kh = conv.kernel_h; L.kw = conv.kernel_w; L.stride = conv.stride_h;
    L.in_zp = ctx.modelInputZeroPoint;                     // folded into the bias by fold_input_zp
    L.out_zp = ctx.convOutputZeroPoint;                    // same q domain as the native OBP / LUT
    L.w_oihw = ctx.pending_obp_.kernel_data;               // OIHW in NCHW mode (Conv2DOBPSerializer)
    L.bias = ctx.pending_obp_.bias_data;
    for (int64_t m : ctx.pending_obp_.multiplier_data)
      L.mult.push_back(static_cast<int32_t>(
          std::max<int64_t>(INT32_MIN, std::min<int64_t>(INT32_MAX, m))));
    int64_t rs = -30;
    if (auto a = paramDict.getAs<mlir::IntegerAttr>("requant_shift"))
      rs = a.getInt();
    L.shift = static_cast<uint32_t>(rs < 0 ? -rs : rs);   // HasNpuTop shift = right-shift amount
    // Activation: the same compiler-baked table the native OBP uses (indexed by q + 128).
    // ACT_TYPE 1 (built-in max(q,0)) is never used: it is wrong for a non-zero ZP_OUT.
    if (has_act == 1) {
      L.use_lut = true;
      L.lut = buildBakedActivationLut(1, {}, ctx.convOutputZeroPoint, 0,
                                      ctx.modelOutputZeroPoint, 0, 0);
    } else if (has_act == 2) {
      if (ctx.pending_obp_.silu_lut_data.size() != 256 || !ctx.hasSiluMulParams) {
        computeOp.emitError("HAS_CONV2D: SiLU without its LUT or silu_mul_scale");
        ctx.lowering_failed_ = true;
        return;
      }
      L.use_lut = true;
      L.lut = buildBakedActivationLut(2, ctx.pending_obp_.silu_lut_data,
                                      ctx.convOutputZeroPoint, ctx.siluSigmoidZeroPoint,
                                      ctx.modelOutputZeroPoint, ctx.siluMulScale,
                                      ctx.siluMulShift);
    } else if (has_act != 0) {
      computeOp.emitError("HAS_CONV2D: unsupported act_mode");
      ctx.lowering_failed_ = true;
      return;
    }
    std::string why;
    const bool ok = hasPlan.cpu_direct ? emitCdConv(L, hasPlan, ctx, why)
                                       : emitHasConv(L, hasPlan, ctx, why);
    if (!ok) {
      computeOp.emitError(llvm::Twine(hasPlan.cpu_direct ? "CD_PROGRAM (CONV2D): " : "HAS_CONV2D: ") + why);
      ctx.lowering_failed_ = true;
    }
    return;
  }

  if (ctx.richMode) {
    if (ctx.conv_rich_instr_emitted_)
      return;
    ctx.conv_rich_instr_emitted_ = true;

    int64_t act_mode = 0;
    if (auto actModeAttr = paramDict.getAs<mlir::IntegerAttr>("act_mode")) {
      act_mode = actModeAttr.getInt();
    }
    if (act_mode == 0 && computeOp->hasAttr("do_relu")) {
      if (auto bAttr = computeOp->getAttrOfType<mlir::BoolAttr>("do_relu")) {
        if (bAttr.getValue()) act_mode = 1;
      }
    }

    llvm::SmallVector<double> scales_w;
    if (auto swAttr = paramDict.getAs<mlir::DenseF64ArrayAttr>("scales_w")) {
      for (double s : swAttr.asArrayRef())
        scales_w.push_back(s);
    } else if (auto swArrayAttr = paramDict.getAs<mlir::ArrayAttr>("scales_w")) {
      for (auto attr : swArrayAttr) {
        if (auto fAttr = mlir::dyn_cast_or_null<mlir::FloatAttr>(attr))
          scales_w.push_back(fAttr.getValueAsDouble());
      }
    }

    double scale_in = 1.0;
    if (auto sinAttr = paramDict.getAs<mlir::FloatAttr>("scale_in"))
      scale_in = sinAttr.getValueAsDouble();
    double scale_out = 1.0;
    if (auto soutAttr = paramDict.getAs<mlir::FloatAttr>("scale_out"))
      scale_out = soutAttr.getValueAsDouble();

    uint32_t h_out = mlir::cast<mlir::IntegerAttr>(outShapeAttr[1]).getInt();
    uint32_t w_out = mlir::cast<mlir::IntegerAttr>(outShapeAttr[2]).getInt();
    int64_t M = static_cast<int64_t>(h_out) * w_out;
    int64_t K = static_cast<int64_t>(conv.kernel_h) * conv.kernel_w * conv.channels_in;
    int64_t OC = conv.channels_out;

    uint32_t im2col_pad_t_val = 0, im2col_pad_l_val = 0;
    if (auto pt = paramDict.getAs<mlir::IntegerAttr>("im2col_pad_t"))
      im2col_pad_t_val = static_cast<uint32_t>(pt.getInt());
    if (auto pl = paramDict.getAs<mlir::IntegerAttr>("im2col_pad_l"))
      im2col_pad_l_val = static_cast<uint32_t>(pl.getInt());

    int64_t requant_shift = -30;
    if (auto rsAttr = paramDict.getAs<mlir::IntegerAttr>("requant_shift")) {
      requant_shift = rsAttr.getInt();
    }

    RichPlan plan = planRichGemm(
        scales_w, scale_in, scale_out,
        ctx.modelInputZeroPoint, ctx.modelOutputZeroPoint, ctx.convOutputZeroPoint,
        act_mode, conv.kernel_h, conv.kernel_w,
        M, K, OC, ctx.pending_obp_.bias_data,
        ctx.pending_obp_.multiplier_data, requant_shift,
        ctx.pending_obp_.kernel_data, /*kernel_is_oc_major=*/true,
        conv.input_h, conv.input_w, conv.channels_in,
        conv.stride_h, conv.stride_w,
        conv.dilation_h, conv.dilation_w,
        im2col_pad_t_val, im2col_pad_l_val,
        h_out, w_out,
        ctx.a_bank_size_, ctx.c_buffer_size_, ctx.b_bank_size_,
        /*nchw_io=*/nchw);

    if (plan.status != RichEligibility::Ok) {
      if (!ctx.lowering_failed_) {
        computeOp.emitError(llvm::Twine("--rich cannot lower Conv2D: ") + plan.reason);
      }
      ctx.lowering_failed_ = true;
      return;
    }

    if (skipTensorIdx != UINT32_MAX && plan.num_m_tiles != 1) {
      computeOp.emitError("Residual-fused Conv2D spans more than one M-tile; "
                          "not supported by this plan's scope — see Context 'Scope limit'");
      ctx.lowering_failed_ = true;
      return;
    }
    emitRichGemmSlices(computeOp, ctx, plan, M, K, OC, /*is_conv2d=*/true, ctx.modelInputZeroPoint,
                       skipTensorIdx);
    return;
  }


#if NEON_LEGACY_NATIVE_CONV2D
  if (!ctx.hasEmittedNativeConfig) {
    NeonNativeConfigInstr native_cfg = {};
    native_cfg.opcode = NeonOpcode::NATIVE_CONFIG;
    native_cfg.profile = 0;
    native_cfg.stride_h = conv.stride_h;
    native_cfg.stride_w = conv.stride_w;
    native_cfg.pad_h = conv.pad_h;
    native_cfg.pad_w = conv.pad_w;
    native_cfg.dilation_h = conv.dilation_h;
    native_cfg.dilation_w = conv.dilation_w;
    native_cfg.kernel_h = conv.kernel_h;
    native_cfg.kernel_w = conv.kernel_w;

    if (auto geomDict = dictAttr.getAs<mlir::DictionaryAttr>("geometry")) {
      if (auto inShapeAttr = geomDict.getAs<mlir::ArrayAttr>("input_shape")) {
        if (inShapeAttr.size() == 4) {
          native_cfg.input_h =
              mlir::cast<mlir::IntegerAttr>(inShapeAttr[1]).getInt();
          native_cfg.input_w =
              mlir::cast<mlir::IntegerAttr>(inShapeAttr[2]).getInt();
          native_cfg.channels_in =
              mlir::cast<mlir::IntegerAttr>(inShapeAttr[3]).getInt();
        }
      }
      if (auto outShapeAttr = geomDict.getAs<mlir::ArrayAttr>("output_shape")) {
        if (outShapeAttr.size() == 4) {
          native_cfg.output_h =
              mlir::cast<mlir::IntegerAttr>(outShapeAttr[1]).getInt();
          native_cfg.output_w =
              mlir::cast<mlir::IntegerAttr>(outShapeAttr[2]).getInt();
          native_cfg.channels_out =
              mlir::cast<mlir::IntegerAttr>(outShapeAttr[3]).getInt();
        }
      }
    }

    int64_t act_mode = 0;
    if (auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param")) {
      if (auto actModeAttr = paramDict.getAs<mlir::IntegerAttr>("act_mode")) {
        act_mode = actModeAttr.getInt();
      }
    }
    if (act_mode == 0 && computeOp->hasAttr("do_relu")) {
      if (auto bAttr = computeOp->getAttrOfType<mlir::BoolAttr>("do_relu")) {
        if (bAttr.getValue()) act_mode = 1;
      }
    }

    uint64_t w_off = 0, b_off = 0;
    if (!ctx.pending_obp_.flushed && !ctx.pending_obp_.kernel_data.empty()) {
      Conv2DOBPSerializer serializer;
      serializer.saTile = static_cast<int64_t>(sa_tile);
      serializer.kernelData = ctx.pending_obp_.kernel_data;
      serializer.OC = ctx.pending_obp_.oc;
      serializer.KH = conv.kernel_h;
      serializer.KW = conv.kernel_w;
      serializer.CI = conv.channels_in;
      serializer.kernelIsOIHW = nchw;

      if (!ctx.pending_obp_.bias_data.empty()) {
        serializer.biasData =
            llvm::ArrayRef<int32_t>(ctx.pending_obp_.bias_data.data(),
                                    ctx.pending_obp_.bias_data.size());
      }
      if (!ctx.pending_obp_.multiplier_data.empty()) {
        serializer.multiplierData = llvm::ArrayRef<int64_t>(
            ctx.pending_obp_.multiplier_data.data(),
            ctx.pending_obp_.multiplier_data.size());
      }
      serializer.shift = -30;
      serializer.roundTerm = 536870912;
      if (auto paramDict =
              computeOp
                  ->getAttrOfType<mlir::DictionaryAttr>(npu_mlir::kLayerDescAttr)
                  .getAs<mlir::DictionaryAttr>("param")) {
        if (auto shiftAttr =
                paramDict.getAs<mlir::IntegerAttr>("requant_shift"))
          serializer.shift = static_cast<int32_t>(shiftAttr.getInt());
        if (auto rtAttr =
                paramDict.getAs<mlir::IntegerAttr>("requant_round_term"))
          serializer.roundTerm = static_cast<int64_t>(rtAttr.getInt());
      }

      if (!ctx.pending_obp_.silu_lut_data.empty()) {
        serializer.siluLutRaw =
            llvm::ArrayRef<int8_t>(ctx.pending_obp_.silu_lut_data.data(),
                                   ctx.pending_obp_.silu_lut_data.size());
      }
      serializer.siluZpInput = ctx.convOutputZeroPoint;
      serializer.siluZpSigmoid = ctx.siluSigmoidZeroPoint;
      serializer.siluZpOutput = ctx.modelOutputZeroPoint;
      serializer.input_zero_point = ctx.modelInputZeroPoint;
      serializer.convOutputZeroPoint = ctx.convOutputZeroPoint;
      serializer.modelOutputZeroPoint = ctx.modelOutputZeroPoint;
      serializer.actMode = act_mode;

      if (!ctx.pending_obp_.silu_lut_data.empty()) {
        if (!ctx.hasSiluMulParams) {
          computeOp.emitError("SiLU LUT present but 'silu_mul_scale' is "
                              "missing from npu_mlir.nsm_config param");
          ctx.lowering_failed_ = true;
          return;
        }
        serializer.siluHwScale = ctx.siluMulScale;
        serializer.siluHwShift = ctx.siluMulShift;
      }

      auto offsets = serializer.serialize(*ctx.activeEmitter);
      if (offsets.empty() || !offsets.count("kernel")) {
        computeOp.emitError("Conv2DOBPSerializer failed (K_padded exceeds SRAM B bank capacity or invalid weight data) - refusing to emit NSM");
        ctx.lowering_failed_ = true;
        return;
      }
      w_off = offsets["kernel"].first;
      b_off = offsets["bias"].first;
      ctx.cached_bias_offset_ = b_off;
      ctx.cached_scale_offset_ = offsets["multiplier"].first;
      ctx.cached_shift_offset_ = offsets["shift"].first;
      ctx.cached_lut_offset_ = offsets.count("lut") ? offsets["lut"].first : 0;
      ctx.current_weight_offset = w_off;
      ctx.pending_obp_.flushed = true;
    } else {
      w_off = ctx.current_weight_offset;
      b_off = ctx.cached_bias_offset_;
    }

    // Border fill for fused PAD->Conv (pads > 0): out-of-bounds taps must read the input
    // zero point (TopFusePad only fuses when pad value == zp, and fold_input_zp already
    // folded -zp*sum(W) into the bias). The runtime takes this from NATIVE_CONFIG.input_offset
    // (im2col_izp_), the same convention emitDWConvCompat uses.
    native_cfg.input_offset = static_cast<uint64_t>(static_cast<int64_t>(ctx.modelInputZeroPoint));
    native_cfg.weight_offset = w_off;
    native_cfg.bias_offset = b_off;
    native_cfg.output_offset = tile_bytes * 2;

    native_cfg.act_mode = act_mode;
    native_cfg.output_zero_point = ctx.convOutputZeroPoint;
    native_cfg.act_layout = nchw ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;
    ctx.activeEmitter->appendNativeConfig(native_cfg, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    ctx.hasEmittedNativeConfig = true;

    uint8_t obp_cfg_mask = 0;
    if (ctx.cached_bias_offset_ != 0)
      obp_cfg_mask |= (1u << 0);
    if (ctx.cached_scale_offset_ != 0)
      obp_cfg_mask |= (1u << 1);
    if (act_mode == 2 && ctx.cached_lut_offset_ != 0) {
      obp_cfg_mask |= (1u << 2);
    }
    if (conv.has_skip)
      obp_cfg_mask |= (1u << 3);

    NeonOBPConfigInstr obp_cfg = {};
    obp_cfg.opcode = NeonOpcode::OBP_CONFIG;
    obp_cfg.lane_count = sa_tile;
    obp_cfg.cfg = obp_cfg_mask;
    obp_cfg.bias_offset = ctx.cached_bias_offset_;
    obp_cfg.scale_offset = ctx.cached_scale_offset_;
    obp_cfg.shift_offset = ctx.cached_shift_offset_;
    obp_cfg.lut_offset = (act_mode == 2) ? ctx.cached_lut_offset_ : 0;
    ctx.activeEmitter->appendOBPConfig(obp_cfg, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  }

  conv.input_h = sa_tile;
  conv.input_w = sa_tile;
  conv.input_offset = 0;

  {
    uint64_t k = static_cast<uint64_t>(conv.kernel_h) * conv.kernel_w *
                 conv.channels_in;
    uint64_t k_padded = (k + sa_tile - 1) / sa_tile * sa_tile;
    conv.weight_offset =
        ctx.current_weight_offset +
        (out_channel_idx / sa_tile) * k_padded * sa_tile;
  }
  conv.output_offset = tile_bytes * 2;
  conv.bias_offset =
      ctx.cached_bias_offset_ +
      (out_channel_idx * static_cast<uint32_t>(sizeof(int32_t)));

  int64_t act_mode = 0;
  if (auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param")) {
    if (auto actModeAttr = paramDict.getAs<mlir::IntegerAttr>("act_mode")) {
      act_mode = actModeAttr.getInt();
    }
  }
  if (act_mode == 0 && computeOp->hasAttr("do_relu")) {
    if (auto bAttr = computeOp->getAttrOfType<mlir::BoolAttr>("do_relu")) {
      if (bAttr.getValue()) act_mode = 1;
    }
  }
  conv.act_mode = act_mode;
  conv.output_zero_point = ctx.convOutputZeroPoint;
  if (skipTensorIdx != UINT32_MAX) {
    conv.has_skip = 1;
    // No native compat-HW skip capability exists (see Context, gap 4) — this
    // flag is consumed by TASK 5's CPU_FALLBACK epilogue, not by
    // npu_v4_gemm_fused() itself. skip_offset intentionally left 0; TASK 5
    // resolves the skip tensor's address via skipTensorIdx directly.
  }
  ctx.activeEmitter->appendConv2D(conv, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
#else
  (void)tile_bytes; (void)sa_tile; (void)out_channel_idx;
  computeOp.emitError("CONV2D reached the legacy V4.7 native emitter without a HasNpuTop plan "
                      "(nsm_config.has_tiling); that path is compiled out "
                      "(NEON_LEGACY_NATIVE_CONV2D=0)");
  ctx.lowering_failed_ = true;
#endif
}

} // namespace npu_mlir
