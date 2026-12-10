#include "RichGemmEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/OpParamSerializer.h"
#include "core/NPU_ISA.h"
#include <cmath>
#include <vector>
#include <array>
#include <algorithm>
#include <cassert>

namespace npu_mlir {

static constexpr uint64_t kWorkBufferBase = 0x88000000ULL;
static constexpr uint64_t kOutBufferBase  = 0x82000000ULL;
static constexpr uint64_t kWorkBufferOffsetFromOut = kWorkBufferBase - kOutBufferBase; // 0x06000000
static constexpr uint64_t kIm2colScratchOffsetFromOut = kWorkBufferOffsetFromOut + 32*1024*1024; // 0x08000000
static constexpr uint64_t kIm2colScratchBudget        = 32*1024*1024;

RichPlan planRichGemm(llvm::ArrayRef<double> w_scales, double s_in, double s_out,
                      int32_t z_in, int32_t z_out, int32_t z_cv,
                      int64_t act_mode,
                      int64_t kh, int64_t kw, int64_t M, int64_t K, int64_t OC,
                      llvm::ArrayRef<int32_t> bias_raw,
                      llvm::ArrayRef<int64_t> multiplier_data,
                      int64_t requant_shift,
                      llvm::ArrayRef<int8_t> kernel, bool kernel_is_oc_major,
                      uint32_t ih, uint32_t iw, uint32_t ic,
                      uint32_t stride_h, uint32_t stride_w,
                      uint32_t dilation_h, uint32_t dilation_w,
                      uint32_t pad_t, uint32_t pad_l,
                      uint32_t ho, uint32_t wo,
                      uint64_t a_buffer_size,
                      uint64_t c_buffer_size,
                      uint64_t b_bank_size,
                      bool nchw_io) {
  RichPlan plan;
  plan.nchw = nchw_io;

  // NCHW: the input is [C][H*W], never the [M][K] the GEMM reads, so im2col
  // (which also transposes) runs even for 1x1/stride-1 convs.
  bool needs_im2col = nchw_io ||
                      (kh > 1 || kw > 1 || stride_h != 1 || stride_w != 1 ||
                       dilation_h != 1 || dilation_w != 1 ||
                       pad_t != 0 || pad_l != 0 || ho * wo != ih * iw);

  if (needs_im2col) {
    plan.needs_im2col = true;
    plan.im2col_ih = ih;  plan.im2col_iw = iw;  plan.im2col_ic = ic;
    plan.im2col_kh = static_cast<uint32_t>(kh);
    plan.im2col_kw = static_cast<uint32_t>(kw);
    plan.im2col_stride_h = stride_h;  plan.im2col_stride_w = stride_w;
    plan.im2col_dilation_h = dilation_h;  plan.im2col_dilation_w = dilation_w;
    plan.im2col_pad_t = pad_t;  plan.im2col_pad_l = pad_l;
    plan.im2col_ho = ho;  plan.im2col_wo = wo;

    uint64_t im2col_bytes = static_cast<uint64_t>(M) * K;
    if (im2col_bytes > kIm2colScratchBudget) {
      plan.status = RichEligibility::Im2colTooLarge;
      plan.reason = "im2col matrix exceeds reserved scratch capacity (32 MB)";
      return plan;
    }
  }

  // RC-4: M-tiling bounded by the V4.5 per-bank DMA prefetch caps
  // (instruction_decoder.h: IFmap <= 79 KiB, weights <= 81 KiB per ping-pong bank).
  uint64_t m_tile_a = (K > 0) ? (a_buffer_size / K) : (uint64_t)M;
  uint64_t m_tile_c = (c_buffer_size > 0) ? c_buffer_size : (uint64_t)M;
  uint64_t m_tile = std::min(m_tile_a, m_tile_c);
  if (m_tile == 0) {
    plan.status = RichEligibility::SramOverflow;
    plan.reason = "K exceeds the 79 KiB SRAM A ping-pong bank (V4.5 32x32)";
    return plan;
  }
  // Weight prefetch bound: one slice is [K][1], but the decoder clamps k*n.
  if (static_cast<uint64_t>(K) * 1u > b_bank_size) {
    plan.status = RichEligibility::SramOverflow;
    plan.reason = "K exceeds the 81 KiB SRAM B ping-pong bank (V4.5 32x32)";
    return plan;
  }
  if (m_tile > static_cast<uint64_t>(M)) {
    m_tile = M;
  }
  plan.m_tile = static_cast<uint32_t>(m_tile);
  plan.num_m_tiles = static_cast<uint32_t>((M + m_tile - 1) / m_tile);

  // RC-1 & RC-2: Hardware activation via act_type (RCE handles SiLU/GELU LUTs)
  plan.act_mode = act_mode;
  plan.needs_deinterleave = (M > 1);
  plan.in_scale = 1.0f;
  plan.out_scale = 1.0f;

  // With hardware activation, the output zero point is always z_out
  int32_t zp_target = z_out;
  plan.needs_lut = false;  // No more CPU fallback LUT
  plan.fold_out_zp_into_bias = (zp_target != 0);

  for (int64_t c = 0; c < OC; ++c) {
    double eff_scale = 1.0;
    if (c < (int64_t)multiplier_data.size() && multiplier_data[c] != 0) {
      int64_t shift_val = (requant_shift < 0) ? -requant_shift : requant_shift;
      if (shift_val == 0) shift_val = 30;
      eff_scale = static_cast<double>(multiplier_data[c]) / static_cast<double>(1ULL << shift_val);
    } else {
      double sw = (c < (int64_t)w_scales.size()) ? w_scales[c] : 1.0;
      double sout_val = s_out;
      eff_scale = (sout_val != 0.0) ? ((s_in * sw) / sout_val) : 1.0;
    }

    int64_t b_folded = (c < (int64_t)bias_raw.size()) ? bias_raw[c] : 0;
    double b_adjusted = static_cast<double>(b_folded);
    if (plan.fold_out_zp_into_bias && eff_scale != 0.0) {
      b_adjusted += static_cast<double>(zp_target) / eff_scale;
    }
    int32_t b_int32 = static_cast<int32_t>(std::round(b_adjusted));
    plan.bias.push_back(b_int32);

    RichSlice slice;
    slice.n = 1;
    slice.first_channel = static_cast<uint32_t>(c);
    slice.w_scale = static_cast<float>(eff_scale);
    plan.slices.push_back(slice);
  }

  plan.status = RichEligibility::Ok;
  return plan;
}

void emitRichGemmSlices(mlir::accel::ComputeOp computeOp, NSMEmitContext &ctx,
                        const RichPlan &plan, int64_t M, int64_t K, int64_t OC,
                        bool is_conv2d, int32_t z_in,
                        uint32_t skipTensorIdx) {
  RichGemmParamSerializer serializer;
  serializer.K = K;
  serializer.OC = OC;
  serializer.kernelData = ctx.pending_obp_.kernel_data;
  serializer.int32BiasData = plan.bias;
  serializer.kernel_is_oc_major = is_conv2d;

  auto offsets = serializer.serialize(*ctx.activeEmitter);
  if (offsets.empty() || !offsets.count("kernel")) {
    computeOp.emitError("RichGemmParamSerializer failed to serialize weights/bias");
    ctx.lowering_failed_ = true;
    return;
  }
  ctx.pending_obp_.flushed = true;

  if (plan.needs_im2col) {
    NeonCPUFallbackIm2ColInstr im2c = {};
    im2c.opcode = NeonOpcode::CPU_FALLBACK;
    im2c.fallback_id = NEON_CPU_FALLBACK_IM2COL;
    im2c.src_offset = 0;  // Patched by main.cpp to act_dram_base
    im2c.dst_offset = kOutBufferBase + kIm2colScratchOffsetFromOut; // Absolute DRAM address
    im2c.ih = plan.im2col_ih;  im2c.iw = plan.im2col_iw;  im2c.ic = plan.im2col_ic;
    im2c.kh = plan.im2col_kh;  im2c.kw = plan.im2col_kw;
    im2c.stride_h = plan.im2col_stride_h;  im2c.stride_w = plan.im2col_stride_w;
    im2c.dilation_h = plan.im2col_dilation_h;  im2c.dilation_w = plan.im2col_dilation_w;
    im2c.pad_t = plan.im2col_pad_t;  im2c.pad_l = plan.im2col_pad_l;
    im2c.ho = plan.im2col_ho;  im2c.wo = plan.im2col_wo;
    im2c.input_zero_point = z_in;
    im2c.layout = plan.nchw ? NEON_LAYOUT_NCHW : NEON_LAYOUT_NHWC;
    ctx.activeEmitter->appendCPUFallbackIm2Col(im2c, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  }

  if (!ctx.emitLoops_) {
    for (uint32_t t = 0; t < plan.num_m_tiles; ++t) {
      uint32_t m0 = t * plan.m_tile;
      uint32_t cur_m = std::min(plan.m_tile, static_cast<uint32_t>(M) - m0);

      for (size_t c = 0; c < plan.slices.size(); ++c) {
        const auto &s = plan.slices[c];
        NeonRichInstr rich = {};
        rich.opcode = NeonOpcode::GEMM_FUSED;
        rich.act_type = static_cast<uint8_t>(plan.act_mode);
        rich.lane = 0;
        rich.m = cur_m;
        rich.k = static_cast<uint32_t>(K);
        rich.n = s.n;
        rich.kh = 1;
        rich.kw = 1;
        rich.stride = 1;
        rich.pad = 0;

        if (plan.needs_im2col) {
          rich.in_addr_space = 1; // absolute address
          rich.in_addr = kOutBufferBase + kIm2colScratchOffsetFromOut + static_cast<uint64_t>(m0) * K;
        } else {
          rich.in_addr_space = 0; // relative to dram_input
          rich.in_addr = static_cast<uint64_t>(m0) * K;
        }

        rich.w_addr = (c < serializer.slice_w_offsets.size()) ? serializer.slice_w_offsets[c] : 0;
        rich.bias_addr = serializer.bias_base_offset != 0 ? (serializer.bias_base_offset + c * sizeof(int32_t)) : 0;
        // NCHW: slice c of output channel c is exactly the NCHW plane -> write it in place.
        rich.out_addr = (is_conv2d && M > 1 && !plan.nchw)
                            ? (kWorkBufferOffsetFromOut + c * M + m0)
                            : (c * M + m0);

        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{s.w_scale};
        rich.in_scale = fin.u;
        rich.w_scale = fw.u;
        rich.out_scale = fout.u;

        if (skipTensorIdx != UINT32_MAX) {
          // Extract channel c's planar [M] slice out of the skip tensor's
          // interleaved NHWC layout — same degenerate-DW_IM2COL trick the
          // depthwise-conv2d rich plan uses for the same underlying problem
          // (gathering one channel out of a multi-channel tensor when the
          // consumer expects a contiguous planar buffer).
          uint64_t skip_planar_scratch = kOutBufferBase + kWorkBufferOffsetFromOut
                                        + 112ULL * 1024 * 1024 // distinct from other scratch regions this session's plans use (32MB/64MB/96MB marks)
                                        + static_cast<uint64_t>(c) * M;
          NeonCPUFallbackDWIm2ColInstr skip_extract = {};
          skip_extract.opcode = NeonOpcode::CPU_FALLBACK;
          skip_extract.fallback_id = NEON_CPU_FALLBACK_DW_IM2COL;
          if (plan.nchw) {
            skip_extract.src_offset = 0x81000000ULL + static_cast<uint64_t>(c) * M; // rebased onto the skip tensor by main.cpp
            skip_extract.channel_stride = 1;
          } else {
            skip_extract.src_offset = 0;
            skip_extract.channel_stride = static_cast<uint32_t>(OC);
          }
          skip_extract.dst_offset = skip_planar_scratch;
          skip_extract.kh = 1; skip_extract.kw = 1;
          skip_extract.stride_h = 1; skip_extract.stride_w = 1;
          skip_extract.dilation_h = 1; skip_extract.dilation_w = 1;
          skip_extract.pad_t = 0; skip_extract.pad_l = 0;
          skip_extract.ho = 1; skip_extract.wo = static_cast<uint32_t>(M);
          skip_extract.input_zero_point = 0;
          ctx.activeEmitter->appendCPUFallbackDWIm2Col(skip_extract, skipTensorIdx, ctx.modelOutputTensorIdx);

          rich.has_skip = 1;
          rich.skip_addr = skip_planar_scratch;
        }

        ctx.activeEmitter->appendRich(rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      }
    }
  } else {
    // FOLDED LOOP PATH (Runtime Loop Contract - Rev6)
    std::vector<float> out_scale_table;
    out_scale_table.reserve(plan.slices.size());
    for (const auto &s : plan.slices) {
      out_scale_table.push_back(s.w_scale);
    }
    uint64_t out_scale_table_offset = ctx.activeEmitter->appendWeights(
        out_scale_table.data(), out_scale_table.size() * sizeof(float));

    uint32_t num_full_tiles = plan.num_m_tiles;
    uint32_t full_tile_m = plan.m_tile;
    uint32_t tail_m = 0;

    if (num_full_tiles > 1 && (static_cast<uint32_t>(M) % plan.m_tile != 0)) {
      num_full_tiles -= 1;
      tail_m = static_cast<uint32_t>(M) - num_full_tiles * plan.m_tile;
    } else if (num_full_tiles == 1) {
      full_tile_m = static_cast<uint32_t>(M);
    }

    // Phase 2c Guard 2: verify uniform weight stride before encoding as affine step
    if (serializer.slice_w_offsets.size() >= 2) {
      int32_t expected_stride = static_cast<int32_t>((K + 15) / 16 * 16);
      for (size_t i = 1; i < serializer.slice_w_offsets.size(); ++i) {
        int32_t actual = static_cast<int32_t>(
            serializer.slice_w_offsets[i] - serializer.slice_w_offsets[i - 1]);
        assert(actual == expected_stride &&
               "Non-uniform weight stride detected — affine loop patch would produce wrong addresses");
      }
    }

    int32_t w_stride = static_cast<int32_t>((K + 15) / 16 * 16);
    int32_t bias_stride = serializer.bias_base_offset != 0 ? static_cast<int32_t>(sizeof(int32_t)) : 0;
    uint64_t base_in = plan.needs_im2col ? (kOutBufferBase + kIm2colScratchOffsetFromOut) : 0;
    uint64_t base_out = (is_conv2d && M > 1 && !plan.nchw) ? kWorkBufferOffsetFromOut : 0;

    // 1. Full tiles loop (2 levels: t over num_full_tiles, c over slices)
    if (num_full_tiles > 0) {
      if (num_full_tiles > 1 || plan.slices.size() > 1) {
        NeonRichInstr rich = {};
        rich.opcode = NeonOpcode::GEMM_FUSED;
        rich.act_type = static_cast<uint8_t>(plan.act_mode);
        rich.lane = 0;
        rich.m = full_tile_m;
        rich.k = static_cast<uint32_t>(K);
        rich.n = 1;
        rich.kh = 1; rich.kw = 1; rich.stride = 1; rich.pad = 0;
        rich.in_addr_space = plan.needs_im2col ? 1 : 0;
        rich.in_addr = base_in;
        rich.w_addr = serializer.slice_w_offsets.empty() ? 0 : serializer.slice_w_offsets[0];
        rich.bias_addr = serializer.bias_base_offset;
        rich.out_addr = base_out;

        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{plan.slices[0].w_scale};
        rich.in_scale = fin.u;
        rich.w_scale = fw.u;
        rich.out_scale = fout.u;

        NeonLoopPatch patches[5] = {};
        // Patch 0: in_addr
        patches[0].body_op = 0;
        patches[0].kind = NEON_LOOP_PATCH_AFFINE;
        patches[0].field_width = 8;
        patches[0].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, in_addr));
        patches[0].step[0] = static_cast<int32_t>(plan.m_tile * K);
        patches[0].step[1] = 0;

        // Patch 1: w_addr
        patches[1].body_op = 0;
        patches[1].kind = NEON_LOOP_PATCH_AFFINE;
        patches[1].field_width = 8;
        patches[1].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, w_addr));
        patches[1].step[0] = 0;
        patches[1].step[1] = w_stride;

        // Patch 2: bias_addr
        patches[2].body_op = 0;
        patches[2].kind = NEON_LOOP_PATCH_AFFINE;
        patches[2].field_width = 8;
        patches[2].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, bias_addr));
        patches[2].step[0] = 0;
        patches[2].step[1] = bias_stride;

        // Patch 3: out_addr
        patches[3].body_op = 0;
        patches[3].kind = NEON_LOOP_PATCH_AFFINE;
        patches[3].field_width = 8;
        patches[3].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_addr));
        patches[3].step[0] = static_cast<int32_t>(plan.m_tile);
        patches[3].step[1] = static_cast<int32_t>(M);

        // Patch 4: out_scale (TABLE)
        patches[4].body_op = 0;
        patches[4].kind = NEON_LOOP_PATCH_TABLE;
        patches[4].field_width = 4;
        patches[4].table_level = 1; // inner level c
        patches[4].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_scale));
        patches[4].table_offset = out_scale_table_offset;

        assert(num_full_tiles > 0 && "LOOP_BEGIN emitted with trip_count[0] == 0");
        assert(!plan.slices.empty() && "LOOP_BEGIN emitted with trip_count[1] == 0");

        NeonLoopBeginInstr begin_instr = {};
        begin_instr.opcode = NeonOpcode::LOOP_BEGIN;
        begin_instr.num_levels = 2;
        begin_instr.body_op_count = 1;
        begin_instr.num_patches = 5;
        begin_instr.trip_count[0] = num_full_tiles;
        begin_instr.trip_count[1] = static_cast<uint32_t>(plan.slices.size());

        ctx.activeEmitter->appendLoopBegin(begin_instr, patches, 5, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        ctx.activeEmitter->appendRich(rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        NeonLoopEndInstr end_instr = {};
        ctx.activeEmitter->appendLoopEnd(end_instr, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      } else {
        // Exactly 1 tile and 1 slice
        NeonRichInstr rich = {};
        rich.opcode = NeonOpcode::GEMM_FUSED;
        rich.act_type = static_cast<uint8_t>(plan.act_mode);
        rich.lane = 0;
        rich.m = full_tile_m;
        rich.k = static_cast<uint32_t>(K);
        rich.n = 1;
        rich.kh = 1; rich.kw = 1; rich.stride = 1; rich.pad = 0;
        rich.in_addr_space = plan.needs_im2col ? 1 : 0;
        rich.in_addr = base_in;
        rich.w_addr = serializer.slice_w_offsets.empty() ? 0 : serializer.slice_w_offsets[0];
        rich.bias_addr = serializer.bias_base_offset;
        rich.out_addr = base_out;
        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{plan.slices[0].w_scale};
        rich.in_scale = fin.u; rich.w_scale = fw.u; rich.out_scale = fout.u;
        ctx.activeEmitter->appendRich(rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      }
    }

    // 2. Tail tile loop (1 level: c over slices)
    if (tail_m > 0) {
      uint64_t tail_m0 = static_cast<uint64_t>(num_full_tiles) * plan.m_tile;
      if (plan.slices.size() > 1) {
        NeonRichInstr tail_rich = {};
        tail_rich.opcode = NeonOpcode::GEMM_FUSED;
        tail_rich.act_type = static_cast<uint8_t>(plan.act_mode);
        tail_rich.lane = 0;
        tail_rich.m = tail_m;
        tail_rich.k = static_cast<uint32_t>(K);
        tail_rich.n = 1;
        tail_rich.kh = 1; tail_rich.kw = 1; tail_rich.stride = 1; tail_rich.pad = 0;
        tail_rich.in_addr_space = plan.needs_im2col ? 1 : 0;
        tail_rich.in_addr = base_in + tail_m0 * K;
        tail_rich.w_addr = serializer.slice_w_offsets.empty() ? 0 : serializer.slice_w_offsets[0];
        tail_rich.bias_addr = serializer.bias_base_offset;
        tail_rich.out_addr = base_out + tail_m0;

        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{plan.slices[0].w_scale};
        tail_rich.in_scale = fin.u;
        tail_rich.w_scale = fw.u;
        tail_rich.out_scale = fout.u;

        NeonLoopPatch tail_patches[4] = {};
        // Patch 0: w_addr
        tail_patches[0].body_op = 0;
        tail_patches[0].kind = NEON_LOOP_PATCH_AFFINE;
        tail_patches[0].field_width = 8;
        tail_patches[0].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, w_addr));
        tail_patches[0].step[0] = w_stride;

        // Patch 1: bias_addr
        tail_patches[1].body_op = 0;
        tail_patches[1].kind = NEON_LOOP_PATCH_AFFINE;
        tail_patches[1].field_width = 8;
        tail_patches[1].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, bias_addr));
        tail_patches[1].step[0] = bias_stride;

        // Patch 2: out_addr
        tail_patches[2].body_op = 0;
        tail_patches[2].kind = NEON_LOOP_PATCH_AFFINE;
        tail_patches[2].field_width = 8;
        tail_patches[2].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_addr));
        tail_patches[2].step[0] = static_cast<int32_t>(M);

        // Patch 3: out_scale (TABLE)
        tail_patches[3].body_op = 0;
        tail_patches[3].kind = NEON_LOOP_PATCH_TABLE;
        tail_patches[3].field_width = 4;
        tail_patches[3].table_level = 0; // 1-level loop, index is level 0
        tail_patches[3].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_scale));
        tail_patches[3].table_offset = out_scale_table_offset;

        assert(!plan.slices.empty() && "LOOP_BEGIN emitted with trip_count[0] == 0");

        NeonLoopBeginInstr tail_begin = {};
        tail_begin.opcode = NeonOpcode::LOOP_BEGIN;
        tail_begin.num_levels = 1;
        tail_begin.body_op_count = 1;
        tail_begin.num_patches = 4;
        tail_begin.trip_count[0] = static_cast<uint32_t>(plan.slices.size());

        ctx.activeEmitter->appendLoopBegin(tail_begin, tail_patches, 4, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        ctx.activeEmitter->appendRich(tail_rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        NeonLoopEndInstr tail_end = {};
        ctx.activeEmitter->appendLoopEnd(tail_end, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      } else {
        NeonRichInstr tail_rich = {};
        tail_rich.opcode = NeonOpcode::GEMM_FUSED;
        tail_rich.act_type = static_cast<uint8_t>(plan.act_mode);
        tail_rich.lane = 0;
        tail_rich.m = tail_m;
        tail_rich.k = static_cast<uint32_t>(K);
        tail_rich.n = 1;
        tail_rich.kh = 1; tail_rich.kw = 1; tail_rich.stride = 1; tail_rich.pad = 0;
        tail_rich.in_addr_space = plan.needs_im2col ? 1 : 0;
        tail_rich.in_addr = base_in + tail_m0 * K;
        tail_rich.w_addr = serializer.slice_w_offsets.empty() ? 0 : serializer.slice_w_offsets[0];
        tail_rich.bias_addr = serializer.bias_base_offset;
        tail_rich.out_addr = base_out + tail_m0;
        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{plan.slices[0].w_scale};
        tail_rich.in_scale = fin.u; tail_rich.w_scale = fw.u; tail_rich.out_scale = fout.u;
        ctx.activeEmitter->appendRich(tail_rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      }
    }

    // Phase 2c Guard 1: verify total reconstructed ops == unrolled op count
    {
      uint32_t expected_ops = plan.num_m_tiles * static_cast<uint32_t>(plan.slices.size());
      uint32_t reconstructed = num_full_tiles * static_cast<uint32_t>(plan.slices.size())
                             + (tail_m > 0 ? static_cast<uint32_t>(plan.slices.size()) : 0);
      assert(reconstructed == expected_ops &&
             "Loop folding op-count mismatch: sum(trip_count * body) != unrolled count");
    }
  }

  if (plan.needs_deinterleave && is_conv2d && !plan.nchw) {
    NeonCPUFallbackTransposeInstr trans = {};
    trans.opcode = NeonOpcode::CPU_FALLBACK;
    trans.fallback_id = NEON_CPU_FALLBACK_TRANSPOSE;
    trans.rank = 2;
    trans.in_dims[0] = static_cast<uint32_t>(OC);
    trans.in_dims[1] = static_cast<uint32_t>(M);
    trans.in_dims[2] = 1;
    trans.in_dims[3] = 1;
    trans.perm[0] = 1;
    trans.perm[1] = 0;
    trans.perm[2] = 2;
    trans.perm[3] = 3;
    trans.elem_size = 1;
    trans.src_offset = kWorkBufferBase;
    trans.dst_offset = 0;
    ctx.activeEmitter->appendCPUFallbackTranspose(trans, ctx.modelOutputTensorIdx, ctx.modelOutputTensorIdx);
  }

  // Hardware activation: act_type field on the NeonRichInstr replaces the
  // CPU fallback LUT path. RCE LUTs are uploaded once at runtime init.
}

} // namespace npu_mlir
