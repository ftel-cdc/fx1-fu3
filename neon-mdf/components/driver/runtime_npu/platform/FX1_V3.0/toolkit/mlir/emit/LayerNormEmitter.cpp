#include "LayerNormEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "npu_mlir/Conversion/TopToLinalg/OpLowering/HelperUtils.h"
#include "core/NPU_ISA.h"
#include "core/NPUUnsupportedOpFallback.h"
#include "../NSMEmitContext.h"
#include <cmath>
#include <cstdio>
#include <vector>
#include <cstdint>

namespace npu_mlir {

// fe_ref_gvu.req_params: real multiplier m > 0 -> S in [2^30, 2^31), shift s in [0, 63].
static bool reqParams(double m, int64_t &S, int64_t &s) {
  if (!(m > 0.0)) return false;
  const int e = static_cast<int>(std::floor(std::log2(m)));
  s = 30 - e;
  S = static_cast<int64_t>(std::floor(m * std::ldexp(1.0, static_cast<int>(s)) + 0.5));
  if (S >= (int64_t{1} << 31)) { S >>= 1; --s; }
  return s >= 0 && s <= 63;
}

static int64_t rnd(double x) { return static_cast<int64_t>(std::floor(x + 0.5)); }

// HasNpuTop LAYERNORM (PLAN_v47_gvu_ops_dma_encoder.md D1): LNP1 from the FuseQuantLayerNorm scales.
// Returns false (CPU fallback) when the block is not expressible for the lane data path of GvuTop.
static bool emitHasLayerNorm(mlir::Operation *op, mlir::DictionaryAttr P, uint64_t rows, int64_t H,
                             llvm::ArrayRef<int8_t> gamma, llvm::ArrayRef<int8_t> beta, NSMEmitContext &ctx) {
  auto f = [&](const char *k) { auto a = P.getAs<mlir::FloatAttr>(k); return a ? a.getValueAsDouble() : 0.0; };
  auto i = [&](const char *k) { auto a = P.getAs<mlir::IntegerAttr>(k); return a ? a.getInt() : int64_t(0); };
  const double s_in = f("s_in"), s_var = f("s_var"), s_7 = f("s_7"), s_div = f("s_div"), s_g = f("s_w");
  const double s_b = f("s_b"), s_out = f("s_out"), eps = f("eps");
  const int64_t z_var = i("z_var"), z_7 = i("z_7"), z_div = i("z_div"), z_out = i("z_out");
  auto i8ok = [](int64_t z) { return z >= -128 && z <= 127; };
  if (H <= 0 || H > 768 || rows == 0 || rows > 0xFFFFFFFFull || !i8ok(z_var) || !i8ok(z_7) || !i8ok(z_div) || !i8ok(z_out) ||
      !(s_in > 0 && s_var > 0 && s_7 > 0 && s_div > 0 && s_g > 0 && s_out > 0))
    return false;
  const uint64_t worst = uint64_t(H) * uint64_t(255 * H) * uint64_t(255 * H);
  const int64_t pre = std::max<int64_t>(0, (64 - __builtin_clzll(worst)) - 31);
  int64_t M0_var, TS_var, M0_7, TS_7, M0_div, TS_div, M0_mul, TS_mul;
  if (!reqParams(std::ldexp(1.0, int(pre)) * s_in * s_in / (double(H) * H * H) / s_var, M0_var, TS_var) ||
      !reqParams(s_var / s_7, M0_7, TS_7) ||
      !reqParams(s_in / (double(H) * std::sqrt(s_7) * s_div) * std::ldexp(1.0, -14), M0_div, TS_div) ||
      !reqParams(s_div * s_g / s_out, M0_mul, TS_mul))
    return false;
  const int64_t E_bias = rnd(eps / s_7 * std::ldexp(1.0, int(TS_7)));
  const int64_t scal[19] = {H, pre, M0_var, TS_var, z_var, M0_7, TS_7, E_bias, z_7, M0_div, TS_div, z_div,
                            /*Z_mul*/ 0, z_out, /*r8_floor_z_out*/ 1, /*r8_z_out*/ 1, /*r9_exact*/ 1,
                            /*r9_lsb_bits*/ 32, /*out_int16*/ 0};
  std::vector<uint8_t> blk;
  auto put = [&](const void *p, size_t n) { blk.insert(blk.end(), (const uint8_t *)p, (const uint8_t *)p + n); };
  const uint32_t magic = 0x31504E4Cu;
  const int32_t h32 = int32_t(H);
  put(&magic, 4); put(&h32, 4); put(scal, sizeof(scal));
  for (int64_t k = 0; k < H; ++k) { int32_t g = gamma[k]; put(&g, 4); }
  for (int64_t k = 0; k < H; ++k) { int64_t bq = rnd(s_b * double(beta[k]) / s_out); put(&bq, 8); }
  for (int64_t k = 0; k < H; ++k) put(&M0_mul, 8);
  for (int64_t k = 0; k < H; ++k) { int32_t t = int32_t(TS_mul); put(&t, 4); }
  ctx.activeEmitter->alignWeights(16);
  const uint64_t off = ctx.activeEmitter->appendWeights(blk.data(), blk.size());
  NeonHasLayerNormInstr ins = {};
  ins.opcode = NeonOpcode::HAS_LAYERNORM;
  ins.rows = uint32_t(rows);
  ins.h = uint32_t(H);
  ins.param_offset = off;
  ins.param_bytes = uint32_t(blk.size());
  ctx.activeEmitter->appendHasLayerNorm(ins, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  std::printf("[HasLN] rows %llu H %lld Pre_Shift %lld M0_div %lld TS_div %lld M0_mul %lld TS_mul %lld\n",
              (unsigned long long)rows, (long long)H, (long long)pre, (long long)M0_div, (long long)TS_div,
              (long long)M0_mul, (long long)TS_mul);
  (void)op;
  return true;
}

void emitLayerNorm(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.layernorm_instr_emitted_) return;

  auto P = dictAttr.getAs<mlir::DictionaryAttr>("param");
  auto G = dictAttr.getAs<mlir::DictionaryAttr>("geometry");
  if (!P || !G) {
    op->emitError("LAYERNORM: missing param/geometry");
    ctx.lowering_failed_ = true;
    return;
  }

  auto f64 = [&](const char *k, double d = 0.0) {
    if (auto a = P.getAs<mlir::FloatAttr>(k)) return a.getValueAsDouble();
    return d;
  };
  auto i32 = [&](const char *k, int32_t d = 0) {
    if (auto a = P.getAs<mlir::IntegerAttr>(k)) return (int32_t)a.getInt();
    return d;
  };

  const double s_in = f64("s_in"), s_var = f64("s_var"), s_7 = f64("s_7");
  const double s_div = f64("s_div"), s_w = f64("s_w"), s_mul = f64("s_mul");
  const double s_b = f64("s_b"), s_out = f64("s_out"), eps = f64("eps");

  auto inShapeAttr = G.getAs<mlir::ArrayAttr>("input_shape");
  if (!inShapeAttr) {
    op->emitError("LAYERNORM: missing input_shape in geometry");
    ctx.lowering_failed_ = true;
    return;
  }
  int64_t rank = static_cast<int64_t>(inShapeAttr.size());
  int64_t H = mlir::cast<mlir::IntegerAttr>(inShapeAttr[rank - 1]).getInt();
  uint64_t rows = 1;
  for (int64_t i = 0; i < rank - 1; ++i) {
    rows *= static_cast<uint64_t>(mlir::cast<mlir::IntegerAttr>(inShapeAttr[i]).getInt());
  }

  auto gammaAttr = P.getAs<mlir::DenseI8ArrayAttr>("gamma");
  auto betaAttr = P.getAs<mlir::DenseI8ArrayAttr>("beta");
  if (!gammaAttr || !betaAttr) {
    op->emitError("LAYERNORM: missing gamma/beta DenseI8ArrayAttr in param");
    ctx.lowering_failed_ = true;
    return;
  }
  llvm::ArrayRef<int8_t> gammaBytes = gammaAttr.asArrayRef();
  llvm::ArrayRef<int8_t> betaBytes = betaAttr.asArrayRef();
  if ((int64_t)gammaBytes.size() != H || (int64_t)betaBytes.size() != H) {
    op->emitError("LAYERNORM: gamma/beta length must equal axis_size");
    ctx.lowering_failed_ = true;
    return;
  }

  if (hasLayerNormEnabled() && emitHasLayerNorm(op, P, rows, H, gammaBytes, betaBytes, ctx)) {
    ctx.layernorm_instr_emitted_ = true;
    return;
  }

  if (H <= 0 || H > 1024) {
    op->emitError("LAYERNORM: axis_size must be in [1,1024]");
    ctx.lowering_failed_ = true;
    return;
  }

  // acc1 = D[j] * r * M0_div must fit int64:
  //   255*(H-1) * 32767 * (2^31-1) < 2^63-1  <=>  H <= 515.
  // Kept deliberately conservative (uses H, not H-1, and 2^31, not 2^31-1),
  // which rejects H >= 514.  See "Full-flow LayerNorm.md" §8.1.
  if ((double)H * 255.0 * 32767.0 * 2147483648.0 >= 9.2233720368547758e18) {
    op->emitError("LAYERNORM: axis_size too large; acc1 would overflow int64 "
                  "(supported envelope is H <= 513)");
    ctx.lowering_failed_ = true;
    return;
  }

  // --- 512-entry Q15 rsqrt LUT (pwl_lut_mapping_en.md Step B3) ---
  std::vector<uint16_t> lut(512);
  for (int a = 0; a < 512; ++a) {
    double Dpp = (1.0 + (double)(a & 0xFF) / 256.0) * (double)(1 << (a >> 8));
    long long v = std::llround(32768.0 / std::sqrt(Dpp));
    lut[a] = (uint16_t)(v > 32767 ? 32767 : v);
  }

  // --- requant multipliers (§4.2) ---
  int32_t m0_div = 0, m0_mul = 0, m0_bias = 0;
  int e_div = 0, e_mul = 0, e_bias = 0;
  const double C = s_in / (std::sqrt(s_7) * s_div);
  quantize_multiplier(C / ((double)H * 32768.0), &m0_div,  &e_div);
  quantize_multiplier(s_div * s_w / s_mul,       &m0_mul,  &e_mul);
  quantize_multiplier(s_b / s_out,               &m0_bias, &e_bias);
  const int ts_bias = 31 - e_bias;

  // --- beta is dequantized HERE, never at runtime (§4.2.5) ---
  // bias[j] = roundShift(beta[j] * m0_bias, ts_bias), emitted as int32[H].
  // m0_bias / ts_bias / s_b are compiler locals and do not enter the descriptor.
  // Open-coded rather than calling HelperUtils' round_shift(), which returns
  // int32_t and would truncate before the range assertion below could fire.
  std::vector<int32_t> bias(static_cast<size_t>(H));
  for (int64_t j = 0; j < H; ++j) {
    const int64_t acc = (int64_t)betaBytes[(size_t)j] * (int64_t)m0_bias;
    const int64_t b   = (ts_bias <= 0)
                          ? (int64_t)((uint64_t)acc << (unsigned)(-ts_bias))
                          : ((acc + ((int64_t)1 << (ts_bias - 1))) >> ts_bias);
    if (b < (int64_t)INT32_MIN || b > (int64_t)INT32_MAX) {
      op->emitError("LAYERNORM: dequantized beta exceeds int32 range "
                    "(s_b/s_out ratio out of the supported envelope)");
      ctx.lowering_failed_ = true;
      return;
    }
    bias[(size_t)j] = (int32_t)b;
  }

  ctx.activeEmitter->alignWeights(16);
  uint64_t lut_off = ctx.activeEmitter->appendWeights(lut.data(), lut.size() * sizeof(uint16_t));
  ctx.activeEmitter->alignWeights(16);
  uint64_t gamma_off = ctx.activeEmitter->appendWeights(gammaBytes.data(), gammaBytes.size());
  ctx.activeEmitter->alignWeights(16);
  uint64_t bias_off  = ctx.activeEmitter->appendWeights(bias.data(), bias.size() * sizeof(int32_t));

  NeonCPUFallbackLayerNormInstr I{};
  I.opcode = NeonOpcode::CPU_FALLBACK;
  I.fallback_id = NEON_CPU_FALLBACK_LAYERNORM;
  I.outer_size = (uint32_t)rows;
  I.axis_size = (uint32_t)H;
  I.s_in = s_in;
  I.s_var = s_var;
  I.z_var = i32("z_var");
  I.s_7 = s_7;
  I.z_7 = i32("z_7");
  I.eps = eps;
  I.m0_div = m0_div;
  I.total_shift_div = 31 - e_div;
  I.z_div = i32("z_div");
  I.m0_mul = m0_mul;
  I.total_shift_mul = 31 - e_mul;
  I.z_mul = i32("z_mul");
  I.output_zero_point = i32("z_out");
  I.rsqrt_lut_offset = lut_off;
  I.gamma_offset = gamma_off;
  I.bias_offset = bias_off;
  I.src_offset = 0;
  I.dst_offset = 0;

  ctx.activeEmitter->appendCPUFallbackLayerNorm(I, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.layernorm_instr_emitted_ = true;
}

} // namespace npu_mlir
