#include "DWRichGemmEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/OpParamSerializer.h"
#include <algorithm>
#include <cassert>
#include <cstddef>

namespace npu_mlir {

// Separate scratch region from regular conv2d's im2col scratch
// (kIm2colScratchOffsetFromOut..+32MB, RichGemmEmitter.cpp:14-15) so a model that
// mixes conv2d and depthwise conv2d fragments can never collide.
static constexpr uint64_t kDWOutBufferBase       = 0x82000000ULL;              // CDC_ISP_OUT0_BASE
static constexpr uint64_t kDWWorkBufferBase      = 0x88000000ULL;
static constexpr uint64_t kDWWorkBufferOffsetFromOut = kDWWorkBufferBase - kDWOutBufferBase;
static constexpr uint64_t kDWIm2colScratchOffsetFromOut =
    kDWWorkBufferOffsetFromOut + 64ULL * 1024 * 1024; // starts after conv2d's 32MB scratch region
static constexpr uint64_t kDWIm2colScratchBudget = 8ULL * 1024 * 1024;
static constexpr uint64_t kDWInBufferBase        = 0x81000000ULL; // CDC_RAW_IN0_BASE

void emitDWRichGemmSlices(mlir::accel::ComputeOp computeOp, NSMEmitContext &ctx,
                          const RichPlan &plan, int64_t M, int64_t K, int64_t C,
                          uint32_t ih, uint32_t iw, uint32_t stride_h, uint32_t stride_w,
                          uint32_t dilation_h, uint32_t dilation_w,
                          uint32_t pad_t, uint32_t pad_l, uint32_t ho, uint32_t wo,
                          int32_t z_in, bool nchw) {
  uint64_t im2col_bytes_per_channel = static_cast<uint64_t>(M) * K;
  uint64_t im2col_bytes_total = im2col_bytes_per_channel * static_cast<uint64_t>(C);
  if (im2col_bytes_total > kDWIm2colScratchBudget) {
    computeOp.emitError("DW im2col matrix exceeds reserved scratch capacity (8 MB)");
    ctx.lowering_failed_ = true;
    return;
  }

  RichGemmParamSerializer serializer;
  serializer.K = K;
  serializer.OC = C;
  serializer.kernelData = ctx.pending_obp_.kernel_data;
  serializer.int32BiasData = plan.bias;
  serializer.kernel_is_oc_major = false; // [KH][KW][C] raw layout — see Context §5

  auto offsets = serializer.serialize(*ctx.activeEmitter);
  if (offsets.empty() || !offsets.count("kernel")) {
    computeOp.emitError("RichGemmParamSerializer failed to serialize DW weights/bias");
    ctx.lowering_failed_ = true;
    return;
  }
  ctx.pending_obp_.flushed = true;

  uint64_t dw_scratch_base = kDWOutBufferBase + kDWIm2colScratchOffsetFromOut;

  if (!ctx.emitLoops_) {
    // ---- Unrolled: C separate DW-im2col fallbacks, then C separate GEMM_FUSED ----
    for (int64_t c = 0; c < C; ++c) {
      NeonCPUFallbackDWIm2ColInstr im2c = {};
      im2c.opcode = NeonOpcode::CPU_FALLBACK;
      im2c.fallback_id = NEON_CPU_FALLBACK_DW_IM2COL;
      im2c.src_offset = kDWInBufferBase + (nchw ? static_cast<uint64_t>(c) * ih * iw : static_cast<uint64_t>(c));
      im2c.dst_offset = dw_scratch_base + static_cast<uint64_t>(c) * im2col_bytes_per_channel;
      im2c.ih = ih; im2c.iw = iw;
      im2c.channel_stride = nchw ? 1u : static_cast<uint32_t>(C);
      im2c.kh = plan.im2col_kh; im2c.kw = plan.im2col_kw;
      im2c.stride_h = stride_h; im2c.stride_w = stride_w;
      im2c.dilation_h = dilation_h; im2c.dilation_w = dilation_w;
      im2c.pad_t = pad_t; im2c.pad_l = pad_l;
      im2c.ho = ho; im2c.wo = wo;
      im2c.input_zero_point = z_in;
      ctx.activeEmitter->appendCPUFallbackDWIm2Col(im2c, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
    }

    for (uint32_t t = 0; t < plan.num_m_tiles; ++t) {
      uint32_t m0 = t * plan.m_tile;
      uint32_t cur_m = std::min(plan.m_tile, static_cast<uint32_t>(M) - m0);

      for (int64_t c = 0; c < C; ++c) {
        const auto &s = plan.slices[c];
        NeonRichInstr rich = {};
        rich.opcode = NeonOpcode::GEMM_FUSED;
        rich.act_type = 0;
        rich.lane = 0;
        rich.m = cur_m;
        rich.k = static_cast<uint32_t>(K);
        rich.n = s.n;
        rich.kh = 1; rich.kw = 1; rich.stride = 1; rich.pad = 0;
        rich.in_addr_space = 1; // absolute — points into the DW im2col scratch
        rich.in_addr = dw_scratch_base + static_cast<uint64_t>(c) * im2col_bytes_per_channel
                        + static_cast<uint64_t>(m0) * K;
        rich.w_addr = (static_cast<size_t>(c) < serializer.slice_w_offsets.size()) ? serializer.slice_w_offsets[c] : 0;
        rich.bias_addr = serializer.bias_base_offset != 0 ? (serializer.bias_base_offset + c * sizeof(int32_t)) : 0;
        rich.out_addr = (nchw ? 0 : kDWWorkBufferOffsetFromOut) + static_cast<uint64_t>(c) * M + m0;

        union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{s.w_scale};
        rich.in_scale = fin.u; rich.w_scale = fw.u; rich.out_scale = fout.u;

        ctx.activeEmitter->appendRich(rich, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
      }
    }
  } else {
    // ---- Loop-folded path (Runtime Loop Contract) ----
    // Loop 1: DW im2col, trip_count = C, 1 level, 2 patches (src_offset, dst_offset).
    {
      NeonCPUFallbackDWIm2ColInstr im2c = {};
      im2c.opcode = NeonOpcode::CPU_FALLBACK;
      im2c.fallback_id = NEON_CPU_FALLBACK_DW_IM2COL;
      im2c.src_offset = kDWInBufferBase;
      im2c.dst_offset = dw_scratch_base;
      im2c.ih = ih; im2c.iw = iw;
      im2c.channel_stride = nchw ? 1u : static_cast<uint32_t>(C);
      im2c.kh = plan.im2col_kh; im2c.kw = plan.im2col_kw;
      im2c.stride_h = stride_h; im2c.stride_w = stride_w;
      im2c.dilation_h = dilation_h; im2c.dilation_w = dilation_w;
      im2c.pad_t = pad_t; im2c.pad_l = pad_l;
      im2c.ho = ho; im2c.wo = wo;
      im2c.input_zero_point = z_in;

      NeonLoopPatch im2col_patches[2] = {};
      im2col_patches[0].body_op = 0;
      im2col_patches[0].kind = NEON_LOOP_PATCH_AFFINE;
      im2col_patches[0].field_width = 8;
      im2col_patches[0].field_offset = static_cast<uint16_t>(offsetof(NeonCPUFallbackDWIm2ColInstr, src_offset));
      im2col_patches[0].step[0] = nchw ? static_cast<int32_t>(ih * iw) : 1;

      im2col_patches[1].body_op = 0;
      im2col_patches[1].kind = NEON_LOOP_PATCH_AFFINE;
      im2col_patches[1].field_width = 8;
      im2col_patches[1].field_offset = static_cast<uint16_t>(offsetof(NeonCPUFallbackDWIm2ColInstr, dst_offset));
      im2col_patches[1].step[0] = static_cast<int32_t>(im2col_bytes_per_channel);

      assert(C > 0 && "LOOP_BEGIN emitted with trip_count[0] == 0");
      NeonLoopBeginInstr begin_instr = {};
      begin_instr.opcode = NeonOpcode::LOOP_BEGIN;
      begin_instr.num_levels = 1;
      begin_instr.body_op_count = 1;
      begin_instr.num_patches = 2;
      begin_instr.trip_count[0] = static_cast<uint32_t>(C);

      ctx.activeEmitter->appendLoopBegin(begin_instr, im2col_patches, 2, 1000, 1002);
      ctx.activeEmitter->appendCPUFallbackDWIm2Col(im2c, 1000, 1002);
      NeonLoopEndInstr end_instr = {};
      ctx.activeEmitter->appendLoopEnd(end_instr, 1000, 1002);
    }

    // Loop 2: GEMM_FUSED, 2 levels (t over m-tiles, c over channels) if >1 tile,
    // else 1 level (c only) — mirrors RichGemmEmitter.cpp:227-324's structure,
    // with in_addr now ALSO stepping at the channel level (RichGemmEmitter.cpp's
    // conv2d version hardcodes that step to 0 at line 256).
    std::vector<float> out_scale_table;
    out_scale_table.reserve(plan.slices.size());
    for (const auto &s : plan.slices) out_scale_table.push_back(s.w_scale);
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

    if (serializer.slice_w_offsets.size() >= 2) {
      int32_t expected_stride = static_cast<int32_t>((K + 15) / 16 * 16);
      for (size_t i = 1; i < serializer.slice_w_offsets.size(); ++i) {
        int32_t actual = static_cast<int32_t>(serializer.slice_w_offsets[i] - serializer.slice_w_offsets[i - 1]);
        assert(actual == expected_stride && "Non-uniform DW weight stride");
      }
    }

    int32_t w_stride = static_cast<int32_t>((K + 15) / 16 * 16);
    int32_t bias_stride = serializer.bias_base_offset != 0 ? static_cast<int32_t>(sizeof(int32_t)) : 0;

    auto build_gemm_body = [&](uint32_t m_val) {
      NeonRichInstr rich = {};
      rich.opcode = NeonOpcode::GEMM_FUSED;
      rich.act_type = 0; rich.lane = 0;
      rich.m = m_val; rich.k = static_cast<uint32_t>(K); rich.n = 1;
      rich.kh = 1; rich.kw = 1; rich.stride = 1; rich.pad = 0;
      rich.in_addr_space = 1;
      rich.in_addr = dw_scratch_base;
      rich.w_addr = serializer.slice_w_offsets.empty() ? 0 : serializer.slice_w_offsets[0];
      rich.bias_addr = serializer.bias_base_offset;
      rich.out_addr = nchw ? 0 : kDWWorkBufferOffsetFromOut;
      union { float f; uint32_t u; } fin{1.0f}, fw{1.0f}, fout{plan.slices[0].w_scale};
      rich.in_scale = fin.u; rich.w_scale = fw.u; rich.out_scale = fout.u;
      return rich;
    };

    if (num_full_tiles > 0) {
      if (num_full_tiles > 1 || plan.slices.size() > 1) {
        NeonRichInstr rich = build_gemm_body(full_tile_m);

        NeonLoopPatch patches[5] = {};
        patches[0].body_op = 0; patches[0].kind = NEON_LOOP_PATCH_AFFINE; patches[0].field_width = 8;
        patches[0].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, in_addr));
        patches[0].step[0] = static_cast<int32_t>(plan.m_tile * K);   // level 0: m-tile
        patches[0].step[1] = static_cast<int32_t>(im2col_bytes_per_channel); // level 1: channel — NEW vs conv2d

        patches[1].body_op = 0; patches[1].kind = NEON_LOOP_PATCH_AFFINE; patches[1].field_width = 8;
        patches[1].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, w_addr));
        patches[1].step[0] = 0; patches[1].step[1] = w_stride;

        patches[2].body_op = 0; patches[2].kind = NEON_LOOP_PATCH_AFFINE; patches[2].field_width = 8;
        patches[2].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, bias_addr));
        patches[2].step[0] = 0; patches[2].step[1] = bias_stride;

        patches[3].body_op = 0; patches[3].kind = NEON_LOOP_PATCH_AFFINE; patches[3].field_width = 8;
        patches[3].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_addr));
        patches[3].step[0] = static_cast<int32_t>(plan.m_tile); patches[3].step[1] = static_cast<int32_t>(M);

        patches[4].body_op = 0; patches[4].kind = NEON_LOOP_PATCH_TABLE; patches[4].field_width = 4;
        patches[4].table_level = 1;
        patches[4].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_scale));
        patches[4].table_offset = out_scale_table_offset;

        NeonLoopBeginInstr begin_instr = {};
        begin_instr.opcode = NeonOpcode::LOOP_BEGIN;
        begin_instr.num_levels = 2; begin_instr.body_op_count = 1; begin_instr.num_patches = 5;
        begin_instr.trip_count[0] = num_full_tiles;
        begin_instr.trip_count[1] = static_cast<uint32_t>(plan.slices.size());

        ctx.activeEmitter->appendLoopBegin(begin_instr, patches, 5, 1000, 1002);
        ctx.activeEmitter->appendRich(rich, 1000, 1002);
        NeonLoopEndInstr end_instr = {};
        ctx.activeEmitter->appendLoopEnd(end_instr, 1000, 1002);
      } else {
        ctx.activeEmitter->appendRich(build_gemm_body(full_tile_m), 1000, 1002);
      }
    }

    if (tail_m > 0) {
      uint64_t tail_m0 = static_cast<uint64_t>(num_full_tiles) * plan.m_tile;
      NeonRichInstr tail_rich = build_gemm_body(tail_m);
      tail_rich.in_addr = dw_scratch_base + tail_m0 * K;
      tail_rich.out_addr = (nchw ? 0 : kDWWorkBufferOffsetFromOut) + tail_m0;

      if (plan.slices.size() > 1) {
        NeonLoopPatch tail_patches[4] = {};
        tail_patches[0].body_op = 0; tail_patches[0].kind = NEON_LOOP_PATCH_AFFINE; tail_patches[0].field_width = 8;
        tail_patches[0].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, in_addr));
        tail_patches[0].step[0] = static_cast<int32_t>(im2col_bytes_per_channel); // NEW vs conv2d

        tail_patches[1].body_op = 0; tail_patches[1].kind = NEON_LOOP_PATCH_AFFINE; tail_patches[1].field_width = 8;
        tail_patches[1].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, w_addr));
        tail_patches[1].step[0] = w_stride;

        tail_patches[2].body_op = 0; tail_patches[2].kind = NEON_LOOP_PATCH_AFFINE; tail_patches[2].field_width = 8;
        tail_patches[2].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, bias_addr));
        tail_patches[2].step[0] = bias_stride;

        tail_patches[3].body_op = 0; tail_patches[3].kind = NEON_LOOP_PATCH_TABLE; tail_patches[3].field_width = 4;
        tail_patches[3].table_level = 0;
        tail_patches[3].field_offset = static_cast<uint16_t>(offsetof(NeonRichInstr, out_scale));
        tail_patches[3].table_offset = out_scale_table_offset;

        NeonLoopBeginInstr tail_begin = {};
        tail_begin.opcode = NeonOpcode::LOOP_BEGIN;
        tail_begin.num_levels = 1; tail_begin.body_op_count = 1; tail_begin.num_patches = 4;
        tail_begin.trip_count[0] = static_cast<uint32_t>(plan.slices.size());

        ctx.activeEmitter->appendLoopBegin(tail_begin, tail_patches, 4, 1000, 1002);
        ctx.activeEmitter->appendRich(tail_rich, 1000, 1002);
        NeonLoopEndInstr tail_end = {};
        ctx.activeEmitter->appendLoopEnd(tail_end, 1000, 1002);
      } else {
        ctx.activeEmitter->appendRich(tail_rich, 1000, 1002);
      }
    }
  }

  if (!nchw) {
    // Channel-major [C][M] -> spatial-major [M][C] transpose, same instrument conv2d uses.
    NeonCPUFallbackTransposeInstr trans = {};
    trans.opcode = NeonOpcode::CPU_FALLBACK;
    trans.fallback_id = NEON_CPU_FALLBACK_TRANSPOSE;
    trans.rank = 2;
    trans.in_dims[0] = static_cast<uint32_t>(C);
    trans.in_dims[1] = static_cast<uint32_t>(M);
    trans.in_dims[2] = 1; trans.in_dims[3] = 1;
    trans.perm[0] = 1; trans.perm[1] = 0; trans.perm[2] = 2; trans.perm[3] = 3;
    trans.elem_size = 1;
    trans.src_offset = kDWWorkBufferBase;
    trans.dst_offset = kDWOutBufferBase;
    ctx.activeEmitter->appendCPUFallbackTranspose(trans, ctx.modelOutputTensorIdx, ctx.modelOutputTensorIdx);
  }
}

} // namespace npu_mlir
