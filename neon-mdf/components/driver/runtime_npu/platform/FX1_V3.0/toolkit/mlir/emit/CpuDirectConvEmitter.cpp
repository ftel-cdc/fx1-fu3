// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/emit/CpuDirectConvEmitter.cpp
#include "CpuDirectConvEmitter.h"
#include "SauriaWeights.h"
#include "../cpudirect/CdConvPlanner.h"
#include "core/CpuDirectProgram.h"
#include "core/NPU_ISA.h"
#include <cstdio>

namespace npu_mlir {

bool emitCdConv(const HasConvLayer &L, const HasTilePlan &p, NSMEmitContext &ctx,
                std::string &why) {
  const uint64_t K = uint64_t(L.in_c) * L.kh * L.kw;
  if (L.w_oihw.size() < L.out_c * K || L.bias.size() < L.out_c || L.mult.size() < L.out_c) {
    why = "missing weight / bias / multiplier data";
    return false;
  }
  if (p.dw_group || p.pack) {
    why = "CpuDirect conv emitter requires non-dw_group/pack plan";
    return false;
  }
  const bool rowstack = (p.rowstack != 0);
  const uint32_t rp = (rowstack && p.rowpack > 1) ? p.rowpack : 1u;

  cpudirect::CdConvSpec spec{};
  if (rowstack) {
    const uint32_t s = L.stride ? L.stride : 1u;
    const uint32_t Wq = L.out_w - 1u + (L.kw + s - 1u) / s;
    const uint32_t Wp = s * Wq;
    const uint32_t Hq = (L.out_h + rp - 1u) / rp;
    const uint32_t J  = L.kh + s * (rp - 1u);
    const uint32_t len  = Hq * Wp + (L.kw > s ? (L.kw - s) : 0u);
    const uint32_t outW = Hq * Wq;
    spec.cin    = L.in_c * J;
    spec.H      = 1u;
    spec.W      = len;
    spec.cout   = rp * L.out_c;
    spec.oh     = 1u;
    spec.ow     = outW;
    spec.kh     = 1u;
    spec.kw     = L.kw;
    spec.s      = s;
    spec.dil    = 1u;
    spec.pt     = 0u;
    spec.pl     = 0u;
    spec.pb     = 0u;
    spec.pr     = 0u;
    spec.rp     = rp;
    spec.Wq     = Wq;
    spec.OH     = L.out_h;
    spec.OW     = L.out_w;
    spec.orig_c   = L.in_c;
    spec.orig_h   = L.in_h;
    spec.orig_w   = L.in_w;
    spec.orig_pt  = p.pad_t;
    spec.orig_pl  = p.pad_l;
    spec.orig_J   = J;
    spec.orig_Hq  = Hq;
    spec.orig_Wp  = Wp;
    spec.orig_izp = L.in_zp;
    spec.zp_in    = 0;
  } else {
    spec.cin    = L.in_c;
    spec.H      = p.flat ? 1u : L.in_h;
    spec.W      = p.flat ? (L.out_h * L.out_w) : L.in_w;
    spec.cout   = L.out_c;
    spec.oh     = p.flat ? 1u : L.out_h;
    spec.ow     = p.flat ? (L.out_h * L.out_w) : L.out_w;
    spec.kh     = L.kh;
    spec.kw     = L.kw;
    spec.s      = L.stride;
    spec.dil    = 1;
    spec.pt     = p.flat ? 0u : p.pad_t;
    spec.pl     = p.flat ? 0u : p.pad_l;
    spec.pb     = p.flat ? 0u : p.pad_b;
    spec.pr     = p.flat ? 0u : p.pad_r;
    spec.zp_in  = int8_t(L.in_zp);
  }
  spec.cout_t = p.tile_cout;
  spec.cin_t  = p.tile_cin;
  spec.h_t    = p.tile_h;
  spec.w_t    = p.tile_w;
  spec.y_used = p.y_used;
  spec.pad_tail = (p.pad_tail != 0);
  spec.flat     = (p.flat != 0);
  spec.zp_out   = int8_t(L.out_zp);
  spec.has_act_lut = L.use_lut;
  spec.act_lut     = L.lut;

  // Pack weights in SAURIA order (identical to HasConvEmitter).
  if (rp > 1) {
    const uint32_t J = L.kh + L.stride * (rp - 1u);
    appendSauriaWeights(spec.weights_sauria, rp * L.out_c, spec.cin, 1u, L.kw,
                        p.tile_cout, p.tile_cin, p.pad_tail != 0,
                        [&](uint32_t o, uint32_t cs, uint32_t, uint32_t x) -> int8_t {
                          const uint32_t c = cs / J, j = cs % J, d = o % rp;
                          const int ky = int(j) - int(d * L.stride);
                          return (ky >= 0 && ky < int(L.kh))
                                     ? L.w_oihw[((uint64_t(o / rp) * L.in_c + c) * L.kh + ky) * L.kw + x]
                                     : int8_t(0);
                        });
  } else {
    appendSauriaWeights(spec.weights_sauria, spec.cout, spec.cin, spec.kh, spec.kw,
                        p.tile_cout, p.tile_cin, p.pad_tail != 0,
                        [&](uint32_t o, uint32_t c, uint32_t y, uint32_t x) {
                          return L.w_oihw[((uint64_t(o) * spec.cin + c) * spec.kh + y) * spec.kw + x];
                        });
  }
  spec.bias.resize(spec.cout);
  spec.scale.resize(spec.cout);
  spec.shift.assign(spec.cout, L.shift);
  for (uint32_t o = 0; o < spec.cout; ++o) {
    spec.bias[o]  = L.bias[o / rp];
    spec.scale[o] = uint32_t(L.mult[o / rp]);
  }

  const bool use_opgen = p.cd_opgen != 0;
  cpudirect::CdConvPlanResult plan;
  if (!cpudirect::planCdConv(spec, use_opgen, /*prefetch=*/true, plan, why))
    return false;

  BinaryEmitter &E = *ctx.activeEmitter;
  E.alignWeights(64);
  const uint64_t constOff = E.appendWeights(plan.const_area.data(), plan.const_area.size());
  E.alignWeights(16);

  // Append a 52-byte CdConvMetaTrailer ("CDCM") plus bias/scale/shift tables so
  // nsm_to_dfc.py and cpu_direct_check.py can reconstruct the exact DFC layer
  // and rev-2 tile plan from the CD_PROGRAM fragment .nsm alone.
  const uint64_t bOff  = E.appendWeights(spec.bias.data(),  spec.bias.size()  * sizeof(int32_t));
  const uint64_t scOff = E.appendWeights(spec.scale.data(), spec.scale.size() * sizeof(uint32_t));
  const uint64_t shOff = E.appendWeights(spec.shift.data(), spec.shift.size() * sizeof(uint32_t));
  struct CdConvMetaTrailer {
    uint32_t magic;       // 0x4D434443 ("CDCM")
    uint32_t in_c, in_h, in_w;
    uint32_t out_c, out_h, out_w;
    uint16_t kh, kw, stride, dil;
    uint16_t pt, pb, pl, pr;
    uint32_t tile_cout, tile_h, tile_w, tile_cin, y_used;
    uint8_t  act_type, pad_tail, flat, rowstack, rowpack;
    int8_t   in_zp, out_zp;
    uint8_t  rsv;
    uint32_t w_bytes;
    uint32_t b_off, sc_off, sh_off;
  } meta{};
  meta.magic     = 0x4D434443u;
  meta.in_c      = L.in_c;  meta.in_h  = L.in_h;  meta.in_w  = L.in_w;
  meta.out_c     = L.out_c; meta.out_h = L.out_h; meta.out_w = L.out_w;
  meta.kh        = uint16_t(L.kh); meta.kw = uint16_t(L.kw);
  meta.stride    = uint16_t(L.stride); meta.dil = 1u;
  meta.pt        = uint16_t(p.pad_t); meta.pb = uint16_t(p.pad_b);
  meta.pl        = uint16_t(p.pad_l); meta.pr = uint16_t(p.pad_r);
  meta.tile_cout = p.tile_cout; meta.tile_h = p.tile_h; meta.tile_w = p.tile_w;
  meta.tile_cin  = p.tile_cin;  meta.y_used = p.y_used;
  meta.act_type  = L.use_lut ? 2u : 0u;
  meta.pad_tail  = uint8_t(p.pad_tail != 0);
  meta.flat      = uint8_t(p.flat != 0);
  meta.rowstack  = uint8_t(rowstack);
  meta.rowpack   = uint8_t(rp);
  meta.in_zp     = int8_t(L.in_zp);
  meta.out_zp    = int8_t(L.out_zp);
  meta.w_bytes   = uint32_t(spec.weights_sauria.size());
  meta.b_off     = uint32_t(bOff);
  meta.sc_off    = uint32_t(scOff);
  meta.sh_off    = uint32_t(shOff);
  E.appendWeights(&meta, sizeof(meta));
  E.alignWeights(16);
  const uint64_t progBytes = plan.cdp_words.size() * sizeof(uint32_t);
  const uint64_t progOff   = E.appendWeights(plan.cdp_words.data(), progBytes);

  NeonCdProgramInstr ins{};
  ins.opcode        = NeonOpcode::CD_PROGRAM;
  ins.kind          = 0; // GEMM_FUSED
  ins.flags         = uint8_t((plan.uses_stage ? 2u : 0u) |
                              (plan.uses_opgen ? 4u : 0u) |
                              (L.use_lut       ? 8u : 0u));
  ins.in0_offset    = 0;
  ins.prog_offset   = progOff;
  ins.prog_bytes    = uint32_t(progBytes);
  ins.const_offset  = constOff;
  ins.const_bytes   = uint32_t(plan.const_area.size());
  ins.out_offset    = 0;
  ins.in1_offset    = 0;
  ins.in0_bytes     = L.in_c * L.in_h * L.in_w;
  ins.in1_bytes     = 0;
  ins.out_bytes     = L.out_c * L.out_h * L.out_w;
  ins.total_calls   = plan.total_calls;
  ins.total_enables = plan.total_enables;

  E.appendCdProgram(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);

  std::printf("[CdConv] %ux%ux%u -> %ux%ux%u k%ux%u s%u | TILE %ux%ux%u CIN %u Y %u | "
              "calls %u enables %u prog %u B const %u B%s%s%s%s\n",
              L.in_c, L.in_h, L.in_w, L.out_c, L.out_h, L.out_w, L.kh, L.kw, L.stride,
              p.tile_cout, p.tile_h, p.tile_w, p.tile_cin, p.y_used,
              plan.total_calls, plan.total_enables,
              ins.prog_bytes, ins.const_bytes,
              p.flat ? " FLAT" : "",
              rowstack ? (rp > 1 ? " ROWSTACK ROWPACK" : " ROWSTACK") : "",
              p.pad_tail ? " PAD_TAIL" : "",
              plan.uses_opgen ? " OPGEN" : " DMA1D");
  return true;
}

} // namespace npu_mlir
