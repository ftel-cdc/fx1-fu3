#include "AttentionEmitter.h"
#include "core/NPU_ISA.h"
#include <cmath>
#include <cstdio>
#include <vector>

namespace npu_mlir {

static bool reqParamsA(double m, int64_t &S, int32_t &s) {
  if (!(m > 0.0)) return false;
  const int e = static_cast<int>(std::floor(std::log2(m)));
  s = 30 - e;
  S = static_cast<int64_t>(std::floor(m * std::ldexp(1.0, s) + 0.5));
  if (S >= (int64_t{1} << 31)) { S >>= 1; --s; }
  return s >= 0 && s <= 63;
}

// ATTENTION (top.FAttention via fx1-fuse-attention) -> HAS_ATTN with the ATN1 block (has/gvu_rce_params.h) and the mask.
// PLAN_v47_gvu_ops_dma_encoder.md D2. q is the op input (fragment argument 0), k / v arguments 1 / 2.
void emitAttention(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.attention_instr_emitted_) return;
  auto P = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!P) { op->emitError("ATTENTION: missing param"); ctx.lowering_failed_ = true; return; }
  auto f = [&](const char *k) { auto a = P.getAs<mlir::FloatAttr>(k); return a ? a.getValueAsDouble() : 0.0; };
  auto i = [&](const char *k) { auto a = P.getAs<mlir::IntegerAttr>(k); return a ? a.getInt() : int64_t(0); };
  const int64_t H = i("heads"), D = i("head_dim"), L = i("seq");
  const double s_q = f("s_q"), s_k = f("s_k"), s_v = f("s_v"), s_x = f("s_x"), s_o = f("s_o");
  const int64_t z_q = i("z_q"), z_k = i("z_k"), z_v = i("z_v"), z_x = i("z_x"), z_o = i("z_o");
  int64_t Mqk = 0, Mav = 0;
  int32_t TSqk = 0, TSav = 0;
  // FUSED_ATTN register limits: L in the 9-bit token length of SOFTMAX_0 through the register file (P-SMX3)
  if (H <= 0 || H > 255 || D <= 0 || L <= 0 || L > 511 || !reqParamsA(s_q * s_k / s_x, Mqk, TSqk) ||
      !reqParamsA(s_v / (256.0 * s_o), Mav, TSav)) {
    op->emitError("ATTENTION: parameters not expressible for HasNpuTop FUSED_ATTN");
    ctx.lowering_failed_ = true;
    return;
  }
  std::vector<int32_t> exp(256);
  for (int d = 0; d < 256; ++d) exp[d] = static_cast<int32_t>(std::floor(255.0 * std::exp(-d * s_x) + 0.5));
  auto maskAttr = P.getAs<mlir::DenseI8ArrayAttr>("mask");
  const bool hasMask = maskAttr && (int64_t)maskAttr.size() == L * L;
  const uint32_t flags = 1u | ((hasMask && exp[64] != 0) ? 2u : 0u) | (z_v != 0 ? 4u : 0u);
  std::vector<uint8_t> blk;
  auto put = [&](const void *p, size_t n) { blk.insert(blk.end(), (const uint8_t *)p, (const uint8_t *)p + n); };
  const uint32_t magic = 0x314E5441u, zero = 0;
  const int32_t z[5] = {int32_t(z_q), int32_t(z_k), int32_t(z_v), int32_t(z_x), int32_t(z_o)};
  put(&magic, 4); put(z, 20); put(&Mqk, 8); put(&TSqk, 4); put(&Mav, 8); put(&TSav, 4); put(&flags, 4); put(&zero, 4);
  put(exp.data(), 1024);
  if (blk.size() != 1080) { op->emitError("ATTENTION: ATN1 block must be 1080 bytes"); ctx.lowering_failed_ = true; return; }
  ctx.activeEmitter->alignWeights(16);
  const uint64_t poff = ctx.activeEmitter->appendWeights(blk.data(), blk.size());
  uint64_t moff = 0;
  if (hasMask) {
    ctx.activeEmitter->alignWeights(16);
    moff = ctx.activeEmitter->appendWeights(maskAttr.asArrayRef().data(), size_t(L * L));
  }
  NeonHasAttnInstr ins = {};
  ins.opcode = NeonOpcode::HAS_ATTN;
  ins.heads = uint8_t(H);
  ins.flags = hasMask ? NEON_HAS_ATTN_MASK : 0;
  ins.k_operand = 1;
  ins.v_operand = 2;
  ins.rows_q = uint32_t(L); ins.seq_k = uint32_t(L); ins.head_dim = uint32_t(D); ins.model_dim = uint32_t(H * D);
  ins.param_offset = poff;
  ins.mask_offset = moff;
  ctx.activeEmitter->appendHasAttn(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.attention_instr_emitted_ = true;
  std::printf("[HasAttn] heads %lld D %lld L %lld Mqk %lld TSqk %d Mav %lld TSav %d flags %u%s\n", (long long)H,
              (long long)D, (long long)L, (long long)Mqk, TSqk, (long long)Mav, TSav, flags, hasMask ? " mask" : "");
}

} // namespace npu_mlir

