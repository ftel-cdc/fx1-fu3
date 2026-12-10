// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/emit/CpuDirectElemEmitter.cpp
#include "CpuDirectElemEmitter.h"
#include "../cpudirect/CdProgramWriter.h"
#include "../cpudirect/CdTarget.h"
#include "npu_mlir/Conversion/TopToLinalg/OpLowering/HelperUtils.h"
#include "core/CpuDirectProgram.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace npu_mlir {

namespace {

constexpr uint32_t kGvuOpResidual = 6u;
constexpr uint32_t kGvuOpMaxPool  = 7u;
constexpr uint32_t kAddChunkRows  = 128u; // vbank1 holds 128 rows of 32 int8

} // namespace

bool emitCdAddOrSub(mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx, bool isSub) {
  if (!ctx.cpuDirect || !hasElemwiseEnabled())
    return false;
  auto bScalarAttr = dictAttr.getAs<mlir::BoolAttr>("b_is_scalar");
  if (bScalarAttr && bScalarAttr.getValue())
    return false;
  auto lenAttr = dictAttr.getAs<mlir::IntegerAttr>("num_elements");
  auto zAAttr  = dictAttr.getAs<mlir::IntegerAttr>("input1_zero_point");
  auto zBAttr  = dictAttr.getAs<mlir::IntegerAttr>("input2_zero_point");
  auto zCAttr  = dictAttr.getAs<mlir::IntegerAttr>("output_zero_point");
  if (!lenAttr || !zAAttr || !zBAttr || !zCAttr)
    return false;
  const int64_t len = lenAttr.getInt();
  const int64_t zA  = zAAttr.getInt();
  const int64_t zB  = zBAttr.getInt();
  const int64_t zC  = zCAttr.getInt();
  auto fit8 = [](int64_t v) { return v >= -128 && v <= 127; };
  if (len <= 0 || len > int64_t(UINT32_MAX) || !fit8(zA) || !fit8(zB) || !fit8(zC))
    return false;

  // Prefer single-rounding derivation directly from scale_a, scale_b, scale_c with 30-bit mantissa
  // so SA, SB fit signed 32-bit RESIDUAL_1 / RESIDUAL_2 and sh in [0, 63].
  int32_t sa = 0, sb = 0;
  int64_t bias = 0;
  uint32_t sh = 0;
  bool haveParams = false;

  auto sAAttr = dictAttr.getAs<mlir::FloatAttr>("scale_a");
  auto sBAttr = dictAttr.getAs<mlir::FloatAttr>("scale_b");
  auto sCAttr = dictAttr.getAs<mlir::FloatAttr>("scale_c");
  if (sAAttr && sBAttr && sCAttr) {
    const double sA = sAAttr.getValueAsDouble();
    const double sB = sBAttr.getValueAsDouble();
    const double sC = sCAttr.getValueAsDouble();
    if (sA > 0.0 && sB > 0.0 && sC > 0.0) {
      const AddFusedParams P = deriveAddFusedParams(
          sA, zA, sB, zB, sC, zC, std::nullopt, /*signB=*/isSub ? -1 : 1, /*mantissaBits=*/30);
      if (P.n >= 0 && P.n <= 63 &&
          P.m_a >= INT32_MIN && P.m_a <= INT32_MAX &&
          P.m_b >= INT32_MIN && P.m_b <= INT32_MAX) {
        sa = static_cast<int32_t>(P.m_a);
        sb = static_cast<int32_t>(P.m_b);
        bias = P.bias;
        sh = static_cast<uint32_t>(P.n);
        haveParams = true;
      }
    }
  }
  if (!haveParams) {
    auto mA = dictAttr.getAs<mlir::IntegerAttr>("add_m_a");
    auto mB = dictAttr.getAs<mlir::IntegerAttr>("add_m_b");
    auto b  = dictAttr.getAs<mlir::IntegerAttr>("add_bias");
    auto rs = dictAttr.getAs<mlir::IntegerAttr>("add_rshift");
    if (!mA || !mB || !b || !rs)
      return false;
    if (rs.getInt() < 0 || rs.getInt() > 63 ||
        mA.getInt() < INT32_MIN || mA.getInt() > INT32_MAX ||
        mB.getInt() < INT32_MIN || mB.getInt() > INT32_MAX)
      return false;
    sa = static_cast<int32_t>(mA.getInt());
    sb = static_cast<int32_t>(mB.getInt());
    bias = b.getInt();
    sh = static_cast<uint32_t>(rs.getInt());
  }

  const uint32_t n = static_cast<uint32_t>(len);
  const uint32_t rows_total = (n + 31u) / 32u;
  cpudirect::CdProgramWriter W;
  uint32_t n_runs = 0;

  for (uint32_t r0 = 0; r0 < rows_total; r0 += kAddChunkRows) {
    const uint32_t rows = std::min(kAddChunkRows, rows_total - r0);
    const uint32_t off  = r0 * 32u;
    const uint32_t nb   = std::min(rows * 32u, n - off);

    W.emitDma1d(CDP_SPACE_IN0, off, CDP_SPACE_LOCAL, cpudirect::kBusVbank0, nb);
    W.emitDma1d(CDP_SPACE_IN1, off, CDP_SPACE_LOCAL, cpudirect::kBusVbank1, nb);

    // sub bit (bit 30 of RESIDUAL_0) is 0 because sb already carries the negative sign for SUB.
    const uint32_t r7 = ((sh & 0x3Fu) << 24) |
                        ((uint32_t(uint8_t(zC)) & 0xFFu) << 16) |
                        (rows & 0xFFFFu);
    const uint64_t uBias = static_cast<uint64_t>(bias);
    W.emitGvuRegs({
        {0x04, kGvuOpResidual},
        {0x1C, r7},
        {0x20, static_cast<uint32_t>(sa)},
        {0x24, static_cast<uint32_t>(sb)},
        {0x28, static_cast<uint32_t>(uBias & 0xFFFFFFFFull)},
        {0x2C, static_cast<uint32_t>(uBias >> 32)},
        {0x00, 1u},
    }, /*wait_after=*/true);

    W.emitDma1d(CDP_SPACE_LOCAL, cpudirect::kBusVbank2, CDP_SPACE_OUT, off, nb);
    ++n_runs;
  }

  std::vector<uint32_t> cdp = W.finalize(/*header_flags=*/1u); // bit0: uses_in1
  BinaryEmitter &E = *ctx.activeEmitter;
  E.alignWeights(16);
  const uint64_t progBytes = cdp.size() * sizeof(uint32_t);
  const uint64_t progOff   = E.appendWeights(cdp.data(), progBytes);

  NeonCdProgramInstr ins{};
  ins.opcode        = NeonOpcode::CD_PROGRAM;
  ins.kind          = 1; // ADD/SUB (RESIDUAL)
  ins.flags         = 1u; // bit0: uses_in1
  ins.in0_offset    = 0;
  ins.prog_offset   = progOff;
  ins.prog_bytes    = static_cast<uint32_t>(progBytes);
  ins.const_offset  = 0;
  ins.const_bytes   = 0;
  ins.out_offset    = 0;
  ins.in1_offset    = 0;
  ins.in0_bytes     = n;
  ins.in1_bytes     = n;
  ins.out_bytes     = n;
  ins.total_calls   = 0;
  ins.total_enables = n_runs;

  E.appendCdProgram(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  std::printf("[CdElem] %s (RESIDUAL) len %u rows %u runs %u SA %d SB %d bias %lld sh %u zpO %d\n",
              isSub ? "SUB" : "ADD", n, rows_total, n_runs, sa, sb,
              static_cast<long long>(bias), sh, static_cast<int>(zC));
  return true;
}

bool emitCdMaxPool(uint32_t c, uint32_t h, uint32_t w,
                   uint32_t k, uint32_t s, uint32_t p,
                   uint32_t oh, uint32_t ow,
                   NSMEmitContext &ctx) {
  if (!ctx.cpuDirect || !hasElemwiseEnabled())
    return false;
  const bool shape = (k == 2 && (s == 1 || s == 2)) || (k == 3 && s == 1) ||
                     (k == 4 && (s == 1 || s == 2 || s == 4)) || (k == 5 && s == 1);
  const uint32_t hp = h + 2 * p, wp = w + 2 * p, wt = (wp + 31u) / 32u;
  if (!shape || c == 0 || hp < k || wp < k)
    return false;
  if (oh != (hp - k) / s + 1 || ow != (wp - k) / s + 1)
    return false;
  const uint32_t ol = (s == 1) ? 32u : ((k == s) ? ((32u - k) / s + 1u) : ((32u - k) / s + 2u));
  if (oh > 255 || wt > 255 || ow > wt * ol || hp * wt > 800 || oh * wt > 1024 || hp * wp > 4096)
    return false;
  if (wt * hp > 1023 || wt * s > 1023)
    return false;

  // Channel grouping: HasElemwise::maxpool (sp_v0=10784, sp_v1=5600) and GvuTopStream::pool_geom
  const uint32_t group = std::min(10784u / (hp * wp), 5600u / (oh * ow));
  const uint32_t cmax  = std::min({800u / std::max(1u, hp * wt),
                                   1024u / std::max(1u, oh * wt),
                                   255u});
  if (group < 1 || cmax < 1)
    return false;

  const bool use_opgen = ctx.cdOpgen;
  const uint32_t padr_32 = wt * 32u - w - p;
  const bool can_pad2d = use_opgen && (padr_32 <= 255u) && (p <= 255u);
  const uint32_t wpr   = (s == 2 || s == 4) ? ((wt + s - 1u) / s) : wt;
  const uint32_t lanes = (s == 2 || s == 4) ? 32u : ol;

  cpudirect::CdProgramWriter W;
  bool uses_stage = false;
  bool uses_opgen = false;
  uint32_t n_runs = 0;

  for (uint32_t g0 = 0; g0 < c; g0 += group) {
    const uint32_t g = std::min(group, c - g0);
    for (uint32_t sub = 0; sub < g; sub += cmax) {
      const uint32_t nc = std::min(cmax, g - sub);
      const uint32_t c0 = g0 + sub;
      const uint32_t nb_in = nc * hp * wt * 32u;

      if (can_pad2d) {
        W.emitPad2d(CDP_SPACE_IN0, c0 * h * w, CDP_SPACE_STAGE, 0,
                    /*n0=*/1, /*n1=*/uint16_t(h), /*n2=*/uint16_t(nc), /*row_bytes=*/uint16_t(w),
                    /*rs1=*/int32_t(w), /*ws1=*/int32_t(wt * 32u),
                    /*rs2=*/int32_t(h * w), /*ws2=*/int32_t(hp * wt * 32u),
                    uint8_t(p), uint8_t(padr_32), uint8_t(p), uint8_t(p),
                    /*full_row=*/wt * 32u, /*fill=*/0x80u);
        W.emitDma1d(CDP_SPACE_STAGE, 0, CDP_SPACE_LOCAL, cpudirect::kBusVbank0, nb_in);
        uses_stage = true;
        uses_opgen = true;
      } else {
        std::vector<uint8_t> frame(nb_in, 0u);
        for (uint32_t cc = 0; cc < nc; ++cc) {
          for (uint32_t y = 0; y < hp; ++y) {
            const uint32_t row = (cc * hp + y) * wt * 32u;
            for (uint32_t x = 0; x < wp; ++x) {
              if (y < p || y >= h + p || x < p || x >= w + p)
                frame[row + x] = 0x80u;
            }
          }
        }
        const uint32_t f_off = W.putConst(frame.data(), frame.size(), 64);
        W.emitDma1d(CDP_SPACE_CONST, f_off, CDP_SPACE_LOCAL, cpudirect::kBusVbank0, nb_in);
        std::vector<cpudirect::CopyRun> isegs;
        isegs.reserve(size_t(nc) * h);
        for (uint32_t cc = 0; cc < nc; ++cc) {
          for (uint32_t y = 0; y < h; ++y) {
            isegs.push_back(cpudirect::CopyRun{
                ((c0 + cc) * h + y) * w,
                ((cc * hp + y + p) * wt) * 32u + p,
                w});
          }
        }
        for (const auto &seg : cpudirect::mergeCopyRuns(isegs)) {
          W.emitDma1d(CDP_SPACE_IN0, seg.src_off, CDP_SPACE_LOCAL,
                      cpudirect::kBusVbank0 + seg.dst_off, seg.len);
        }
      }

      // GVU POOLING_0 (0x30) and POOLING_1 (0x34) for NEO_REV_2 (r1=true: C at [31:24], OH at [23:16])
      const uint32_t mode   = (k - 2u) & 3u;
      const uint32_t c_move = wt * hp;
      const uint32_t h_move = wt * s;
      const uint32_t pool0  = mode | ((s & 7u) << 2) | ((wt & 0xFFu) << 8) |
                              ((oh & 0xFFu) << 16) | ((nc & 0xFFu) << 24);
      const uint32_t pool1  = (h_move & 0x3FFu) | ((c_move & 0x3FFu) << 16);
      W.emitGvuRegs({
          {0x30, pool0},
          {0x34, pool1},
          {0x04, kGvuOpMaxPool},
          {0x00, 1u},
      }, /*wait_after=*/true);
      ++n_runs;

      // Read-back vbank2 -> output tensor
      std::vector<cpudirect::CopyRun> osegs;
      osegs.reserve(size_t(nc) * oh * ow);
      uint32_t max_v2_end = 0;
      for (uint32_t cc = 0; cc < nc; ++cc) {
        for (uint32_t y = 0; y < oh; ++y) {
          for (uint32_t x = 0; x < ow; ++x) {
            const uint32_t row = (cc * oh + y) * wpr + (x / lanes);
            const uint32_t v2_off = row * 32u + (x % lanes);
            const uint32_t dst_off = ((c0 + cc) * oh + y) * ow + x;
            osegs.push_back(cpudirect::CopyRun{v2_off, dst_off, 1u});
            max_v2_end = std::max(max_v2_end, v2_off + 1u);
          }
        }
      }
      const auto oruns = cpudirect::mergeCopyRuns(osegs);
      const uint32_t v2_bytes = (max_v2_end + 31u) & ~31u;
      if (use_opgen && oruns.size() > 2) {
        W.emitDma1d(CDP_SPACE_LOCAL, cpudirect::kBusVbank2, CDP_SPACE_STAGE, 0, v2_bytes);
        for (const auto &d : cpudirect::compressCopyRuns(oruns)) {
          W.emitCopy3(CDP_SPACE_STAGE, CDP_SPACE_OUT, d);
        }
        uses_stage = true;
        uses_opgen = true;
      } else {
        for (const auto &r : oruns) {
          W.emitDma1d(CDP_SPACE_LOCAL, cpudirect::kBusVbank2 + r.src_off,
                      CDP_SPACE_OUT, r.dst_off, r.len);
        }
      }
    }
  }

  const uint8_t flags = uint8_t((uses_stage ? 2u : 0u) | (uses_opgen ? 4u : 0u));
  std::vector<uint32_t> cdp = W.finalize(flags);
  const auto &constArea = W.constArea();

  BinaryEmitter &E = *ctx.activeEmitter;
  uint64_t constOff = 0;
  if (!constArea.empty()) {
    E.alignWeights(64);
    constOff = E.appendWeights(constArea.data(), constArea.size());
  }
  E.alignWeights(16);
  struct CdPoolMetaTrailer {
    uint32_t magic; // 0x4D504443 ("CDPM")
    uint32_t c, h, w, k, s, p, oh, ow;
  } pmeta{0x4D504443u, c, h, w, k, s, p, oh, ow};
  E.appendWeights(&pmeta, sizeof(pmeta));
  E.alignWeights(16);
  const uint64_t progBytes = cdp.size() * sizeof(uint32_t);
  const uint64_t progOff   = E.appendWeights(cdp.data(), progBytes);

  NeonCdProgramInstr ins{};
  ins.opcode        = NeonOpcode::CD_PROGRAM;
  ins.kind          = 2; // MAXPOOL
  ins.flags         = flags;
  ins.in0_offset    = 0;
  ins.prog_offset   = progOff;
  ins.prog_bytes    = static_cast<uint32_t>(progBytes);
  ins.const_offset  = constOff;
  ins.const_bytes   = static_cast<uint32_t>(constArea.size());
  ins.out_offset    = 0;
  ins.in1_offset    = 0;
  ins.in0_bytes     = c * h * w;
  ins.in1_bytes     = 0;
  ins.out_bytes     = c * oh * ow;
  ins.total_calls   = 0;
  ins.total_enables = n_runs;

  E.appendCdProgram(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  std::printf("[CdElem] MAXPOOL %ux%ux%u k%u s%u p%u -> %ux%u runs %u%s\n",
              c, h, w, k, s, p, oh, ow, n_runs, uses_opgen ? " OPGEN" : " DMA1D");
  return true;
}

static void view3_cd(const uint32_t d[4], int a, uint32_t &c, uint32_t &h, uint32_t &w) {
  c = 1; w = 1;
  for (int k = 0; k < a; ++k) c *= d[k];
  h = d[a];
  for (int k = a + 1; k < 4; ++k) w *= d[k];
}

// Emit a DRAM -> DRAM copy or 2-D strided slice/concat piece as a CD_PROGRAM (kind=3).
// When opgen is unavailable, runtime expands CDP_COPY3 DRAM->DRAM via staging or 1-D DMA through vbank2.
static void appendCdCopyProgram(NSMEmitContext &ctx,
                                uint32_t src_off, uint32_t dst_off,
                                uint32_t row_bytes, uint32_t n0,
                                int32_t rs0, int32_t ws0,
                                uint32_t in_bytes, uint32_t out_bytes,
                                uint32_t in_idx, uint32_t out_idx) {
  cpudirect::CdProgramWriter W;
  cpudirect::Copy3Desc d{};
  d.s0 = src_off;
  d.d0 = dst_off;
  d.len = row_bytes;
  d.n0 = n0;
  d.rs0 = rs0;
  d.ws0 = ws0;
  d.n1 = 1; d.rs1 = 0; d.ws1 = 0;
  d.n2 = 1; d.rs2 = 0; d.ws2 = 0;
  W.emitCopy3(CDP_SPACE_IN0, CDP_SPACE_OUT, d);

  const uint8_t flags = 4u; // uses_opgen (or fallback expansion in executor)
  std::vector<uint32_t> cdp = W.finalize(flags);
  BinaryEmitter &E = *ctx.activeEmitter;
  E.alignWeights(16);
  const uint64_t progBytes = cdp.size() * sizeof(uint32_t);
  const uint64_t progOff   = E.appendWeights(cdp.data(), progBytes);

  NeonCdProgramInstr ins{};
  ins.opcode        = NeonOpcode::CD_PROGRAM;
  ins.kind          = 3; // COPY/CONCAT/SLICE
  ins.flags         = flags;
  ins.in0_offset    = 0;
  ins.prog_offset   = progOff;
  ins.prog_bytes    = static_cast<uint32_t>(progBytes);
  ins.const_offset  = 0;
  ins.const_bytes   = 0;
  ins.out_offset    = 0;
  ins.in1_offset    = 0;
  ins.in0_bytes     = in_bytes;
  ins.in1_bytes     = 0;
  ins.out_bytes     = out_bytes;
  ins.total_calls   = 0;
  ins.total_enables = 1;

  E.appendCdProgram(ins, in_idx, out_idx);
}

bool emitCdSlice(NSMEmitContext &ctx, const NeonCPUFallbackSliceInstr &s,
                 uint32_t in_idx, uint32_t out_idx) {
  if (!ctx.cpuDirect || !hasDmaEnabled())
    return false;
  const uint32_t in[4]  = {s.in_n, s.in_h, s.in_w, s.in_c};
  const uint32_t beg[4] = {s.begin_n, s.begin_h, s.begin_w, s.begin_c};
  const uint32_t sz[4]  = {s.size_n, s.size_h, s.size_w, s.size_c};
  int cut = -1, ncut = 0;
  for (int k = 0; k < 4; ++k) {
    if (sz[k] != in[k] || beg[k] != 0) { cut = k; ++ncut; }
  }
  if (ncut > 1) return false;
  if (ncut == 0) cut = 3;
  uint32_t c, h, w;
  view3_cd(in, cut, c, h, w);
  if (c > 65535u) return false;
  const uint32_t in_bytes  = c * h * w;
  const uint32_t out_bytes = c * sz[cut] * w;
  const uint32_t src_off   = beg[cut] * w;
  const uint32_t row_bytes = sz[cut] * w;
  appendCdCopyProgram(ctx, src_off, /*dst_off=*/0, row_bytes,
                      /*n0=*/c, /*rs0=*/int32_t(h * w), /*ws0=*/int32_t(row_bytes),
                      in_bytes, out_bytes, in_idx, out_idx);
  return true;
}

bool emitCdConcat(NSMEmitContext &ctx, const NeonCPUFallbackConcatInstr &instr,
                  const NeonCPUFallbackConcatInput *inputs, size_t num_inputs,
                  uint32_t out_idx) {
  if (!ctx.cpuDirect || !hasDmaEnabled() || instr.axis > 3 || num_inputs == 0)
    return false;
  const uint32_t od[4] = {instr.out_n, instr.out_h, instr.out_w, instr.out_c};
  uint32_t c, h, w, start = 0;
  view3_cd(od, int(instr.axis), c, h, w);
  if (c > 65535u) return false;
  const uint32_t out_bytes = c * h * w;
  for (size_t k = 0; k < num_inputs; ++k) {
    const uint32_t len = inputs[k].channels;
    const uint32_t row_bytes = len * w;
    const uint32_t in_bytes  = c * row_bytes;
    appendCdCopyProgram(ctx, /*src_off=*/0, /*dst_off=*/start * w, row_bytes,
                        /*n0=*/c, /*rs0=*/int32_t(row_bytes), /*ws0=*/int32_t(h * w),
                        in_bytes, out_bytes, static_cast<uint32_t>(k), out_idx);
    start += len;
  }
  return true;
}

} // namespace npu_mlir
