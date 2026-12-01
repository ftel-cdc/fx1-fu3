#include "FCEmitter.h"
#include "RichGemmEmitter.h"
#include "HasConvEmitter.h"
#include <algorithm>
#include "mlir/IR/BuiltinAttributes.h"


namespace npu_mlir {

void emitFC(mlir::accel::ComputeOp computeOp, mlir::DictionaryAttr dictAttr,
            NSMEmitContext &ctx) {
  if (ctx.fc_instr_emitted_)
    return;

  auto paramDict = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!paramDict) {
    computeOp.emitError("Missing 'param' dictionary in npu_mlir.nsm_config");
    ctx.lowering_failed_ = true;
    return;
  }

  uint32_t M = 1, K = 64, N = 2;
  if (auto mAttr = paramDict.getAs<mlir::IntegerAttr>("m"))
    M = static_cast<uint32_t>(mAttr.getInt());
  if (auto kAttr = paramDict.getAs<mlir::IntegerAttr>("k"))
    K = static_cast<uint32_t>(kAttr.getInt());
  if (auto nAttr = paramDict.getAs<mlir::IntegerAttr>("n"))
    N = static_cast<uint32_t>(nAttr.getInt());

  if (auto inZpAttr = paramDict.getAs<mlir::IntegerAttr>("input_zero_point")) {
    ctx.modelInputZeroPoint = static_cast<int32_t>(inZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }
  if (auto outZpAttr =
          paramDict.getAs<mlir::IntegerAttr>("output_zero_point")) {
    ctx.modelOutputZeroPoint = static_cast<int32_t>(outZpAttr.getInt());
    ctx.hasQuantMetadata = true;
  }

  // K x C_in split for FC: --compute-tile-sizes routed this layer to HasNpuTop as a 1x1 conv
  // over M positions (IN_C = K, IN_H = 1, IN_W = M, OUT_C = N, OUT_H = 1, OUT_W = M) and stored
  // the plan in nsm_config.has_tiling. The fragment tensors stay [M][K] / [M][N]; io_layout
  // ROWMAJOR makes the runtime transpose them to and from HasNpuTop's channel-major layout.
  if (HasTilePlan hasPlan; hasPlanFromConfig(dictAttr, hasPlan)) {
    ctx.fc_instr_emitted_ = true;
    if (ctx.pending_obp_.kernel_data.size() < static_cast<size_t>(K) * N) {
      computeOp.emitError("HAS_CONV2D (FC): missing [K][N] weights");
      ctx.lowering_failed_ = true;
      return;
    }
    HasConvLayer L;
    L.io_layout = NEON_HAS_IO_ROWMAJOR;
    L.in_c = K;  L.in_h = 1; L.in_w = M;
    L.out_c = N; L.out_h = 1; L.out_w = M;
    L.kh = L.kw = L.stride = 1;
    L.in_zp = 0;                                  // folded into the bias by pass 1; no padding
    L.out_zp = ctx.modelOutputZeroPoint;          // same output zero point as the native FC
    // W^T: dense [N][K][1][1] from the [K][N] row-major MatMul rhs.
    L.w_oihw.resize(static_cast<size_t>(N) * K);
    for (uint32_t n = 0; n < N; ++n)
      for (uint32_t k = 0; k < K; ++k)
        L.w_oihw[static_cast<size_t>(n) * K + k] =
            ctx.pending_obp_.kernel_data[static_cast<size_t>(k) * N + n];
    L.bias.assign(N, 0);
    for (uint32_t n = 0; n < N && n < ctx.pending_obp_.bias_data.size(); ++n)
      L.bias[n] = ctx.pending_obp_.bias_data[n];
    // Same multiplier source and default shift (-30, OpParamSerializer.h:60) as FCParamSerializer.
    llvm::ArrayRef<int64_t> mult = ctx.pending_obp_.multiplier_data;
    if (auto a = paramDict.getAs<mlir::DenseI64ArrayAttr>("requant_multipliers"))
      mult = a.asArrayRef();
    for (uint32_t n = 0; n < N; ++n) {
      const int64_t m = n < mult.size() ? mult[n] : 1;
      L.mult.push_back(static_cast<int32_t>(
          std::max<int64_t>(INT32_MIN, std::min<int64_t>(INT32_MAX, m))));
    }
    int64_t rs = -30;
    if (auto a = paramDict.getAs<mlir::IntegerAttr>("requant_shift"))
      rs = a.getInt();
    L.shift = static_cast<uint32_t>(rs < 0 ? -rs : rs);
    // No activation: the native FC never fuses one (act_mode 0); ZP_OUT replaces its zp LUT.
    std::string why;
    if (!emitHasConv(L, hasPlan, ctx, why)) {
      computeOp.emitError(llvm::Twine("HAS_CONV2D (FC): ") + why);
      ctx.lowering_failed_ = true;
    }
    return;
  }

  if (ctx.richMode) {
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

    RichPlan plan = planRichGemm(
        scales_w, scale_in, scale_out,
        ctx.modelInputZeroPoint, ctx.modelOutputZeroPoint, ctx.convOutputZeroPoint,
        /*act_mode=*/0, /*kh=*/1, /*kw=*/1,
        M, K, N, ctx.pending_obp_.bias_data,
        ctx.pending_obp_.multiplier_data, /*requant_shift=*/-30,
        ctx.pending_obp_.kernel_data, /*kernel_is_oc_major=*/false,
        /*ih=*/0, /*iw=*/0, /*ic=*/0,
        /*stride_h=*/1, /*stride_w=*/1,
        /*dilation_h=*/1, /*dilation_w=*/1,
        /*pad_t=*/0, /*pad_l=*/0,
        /*ho=*/0, /*wo=*/0,
        ctx.a_bank_size_, ctx.c_buffer_size_, ctx.b_bank_size_);

    if (plan.status != RichEligibility::Ok) {
      if (!ctx.lowering_failed_) {
        computeOp.emitError(llvm::Twine("--rich cannot lower FC: ") + plan.reason);
      }
      ctx.lowering_failed_ = true;
      return;
    }

    emitRichGemmSlices(computeOp, ctx, plan, M, K, N, /*is_conv2d=*/false);
    ctx.fc_instr_emitted_ = true;
    return;
  }


  // ---- Native (V1_SAURIA) path -------------------------------------------
  // Model the GEMM as a 1x1 convolution over a 1 x M x K NHWC image so the
  // whole Conv2D native machinery (implicit im2col feeder, OBP, SRAM C drain)
  // is reused unchanged:
  //     input_h = 1, input_w = M, channels_in = K
  //     kernel  = 1x1, stride 1, pad 0, dilation 1
  //     output_h = 1, output_w = M, channels_out = N
  const uint32_t sa_tile  = ctx.sa_tile_ ? ctx.sa_tile_ : 32u;
  const uint32_t oc_tiles = (N + sa_tile - 1u) / sa_tile;

  FCParamSerializer serializer;
  serializer.K = K;
  serializer.N = N;
  serializer.saTile = static_cast<int64_t>(sa_tile);
  serializer.kernelData = ctx.pending_obp_.kernel_data;
  serializer.biasData = ctx.pending_obp_.bias_data;
  if (auto multAttr =
          paramDict.getAs<mlir::DenseI64ArrayAttr>("requant_multipliers")) {
    serializer.multiplierData = multAttr.asArrayRef();
  } else {
    serializer.multiplierData = ctx.pending_obp_.multiplier_data;
  }
  if (auto shiftAttr = paramDict.getAs<mlir::IntegerAttr>("requant_shift"))
    serializer.shift = shiftAttr.getInt();

  auto offsets = serializer.serialize(*ctx.activeEmitter);
  if (offsets.empty() || !offsets.count("kernel")) {
    computeOp.emitError("FCParamSerializer failed (K_padded exceeds the 81 KiB "
                        "SRAM B bank, or invalid weight data) - refusing to emit NSM");
    ctx.lowering_failed_ = true;
    return;
  }
  ctx.activeEmitter->alignWeights(16);
  ctx.pending_obp_.flushed = true;

  const uint64_t kernel_base      = offsets["kernel"].first;
  const uint64_t kernel_tile_step = offsets["kernel_tile_stride"].first; // K_padded * sa_tile
  const uint64_t bias_base        = offsets["bias"].first;

  ctx.current_weight_offset  = kernel_base;
  ctx.cached_bias_offset_    = bias_base;
  ctx.cached_scale_offset_   = offsets["multiplier"].first;
  ctx.cached_shift_offset_   = offsets["shift"].first;
  ctx.cached_lut_offset_     = 0;

  // 1) NATIVE_CONFIG — carries M (as output_w) and the OBP section anchor.
  NeonNativeConfigInstr native_cfg = {};
  native_cfg.opcode       = NeonOpcode::NATIVE_CONFIG;
  native_cfg.profile      = 0;                     // PROFILE_V1_SAURIA
  native_cfg.stride_h     = 1;  native_cfg.stride_w   = 1;
  native_cfg.pad_h        = 0;  native_cfg.pad_w      = 0;
  native_cfg.dilation_h   = 1;  native_cfg.dilation_w = 1;
  native_cfg.kernel_h     = 1;  native_cfg.kernel_w   = 1;
  native_cfg.input_h      = 1;
  native_cfg.input_w      = M;
  native_cfg.channels_in  = K;
  native_cfg.output_h     = 1;
  native_cfg.output_w     = M;
  native_cfg.channels_out = N;
  native_cfg.input_offset  = 0;
  native_cfg.weight_offset = kernel_base;
  native_cfg.bias_offset   = bias_base;     // OBP section anchor (tile-0 base)
  native_cfg.output_offset = 0;             // FC writes straight to the output tensor
  native_cfg.act_mode      = 0;
  native_cfg.output_zero_point = ctx.modelOutputZeroPoint;
  ctx.activeEmitter->appendNativeConfig(native_cfg, ctx.modelInputTensorIdx,
                                        ctx.modelOutputTensorIdx);

  // 2) OBP_CONFIG — 32 lanes, bias + requant enabled; LUT only when out_zp != 0.
  uint8_t obp_cfg_mask = 0;
  if (ctx.cached_bias_offset_  != 0) obp_cfg_mask |= (1u << 0);  // BIAS_EN
  if (ctx.cached_scale_offset_ != 0) obp_cfg_mask |= (1u << 1);  // REQUANT_EN
  if (ctx.modelOutputZeroPoint != 0) obp_cfg_mask |= (1u << 2);  // LUT_EN (zp fold)

  NeonOBPConfigInstr obp_cfg = {};
  obp_cfg.opcode       = NeonOpcode::OBP_CONFIG;
  obp_cfg.lane_count   = sa_tile;                 // 32, not 64
  obp_cfg.cfg          = obp_cfg_mask;
  obp_cfg.bias_offset  = ctx.cached_bias_offset_;
  obp_cfg.scale_offset = ctx.cached_scale_offset_;
  obp_cfg.shift_offset = ctx.cached_shift_offset_;
  obp_cfg.lut_offset   = 0;                       // runtime bakes the zp LUT
  ctx.activeEmitter->appendOBPConfig(obp_cfg, ctx.modelInputTensorIdx,
                                     ctx.modelOutputTensorIdx);

  // 3) One FC instruction per (M-tile, OC-tile). A single native job covers at
  //    most sa_tile rows x sa_tile output channels, exactly like one Conv2D
  //    instruction, so both ops share triggerNative()'s per-job contract.
  //    The row tile travels in input_offset/output_offset — no ISA change needed.
  const uint32_t m_tiles = (M + sa_tile - 1u) / sa_tile;
  for (uint32_t mt = 0; mt < m_tiles; ++mt) {
    const uint32_t m_start = mt * sa_tile;
    for (uint32_t t = 0; t < oc_tiles; ++t) {
      const uint32_t oc_start = t * sa_tile;
      const uint32_t oc_count = (N - oc_start < sa_tile) ? (N - oc_start) : sa_tile;

      NeonFCInstr fc = {};
      fc.opcode        = NeonOpcode::FC;
      fc.dtype         = NeonDtype::INT8;
      fc.input_size    = K;
      fc.output_size   = oc_count;
      // Row tile: byte offset of row m_start inside the [M][K] input tensor.
      fc.input_offset  = static_cast<uint64_t>(m_start) * K;
      fc.weight_offset = kernel_base + static_cast<uint64_t>(t) * kernel_tile_step;
      fc.bias_offset   = bias_base   + static_cast<uint64_t>(oc_start) * sizeof(int32_t);
      // Element offset of (row m_start, channel oc_start) in the [M][N] output.
      fc.output_offset = static_cast<uint64_t>(m_start) * N + oc_start;
      fc.act_mode      = 0;
      fc.has_skip      = 0;
      fc.output_zero_point = ctx.modelOutputZeroPoint;
      ctx.activeEmitter->appendFC(fc, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    }
  }
  ctx.fc_instr_emitted_ = true;
}

} // namespace npu_mlir
