#include "EmbeddingEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "core/NPU_ISA.h"
#include "core/NPUUnsupportedOpFallback.h"
#include <vector>
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace npu_mlir {

static bool extractBytes(mlir::Operation *op, mlir::DenseElementsAttr attr, size_t expectedBytes,
                         std::vector<int8_t> &outBytes, NSMEmitContext &ctx) {
  if (!attr) {
    op->emitError("EMBEDDING: missing constant init value");
    ctx.lowering_failed_ = true;
    return false;
  }
  if (attr.isSplat()) {
    int64_t numElems = attr.getNumElements();
    if (static_cast<size_t>(numElems) != expectedBytes) {
      op->emitError("EMBEDDING: splat size mismatch, expected ") << expectedBytes << " but got " << numElems;
      ctx.lowering_failed_ = true;
      return false;
    }
    llvm::ArrayRef<char> raw = attr.getRawData();
    if (raw.empty()) {
      op->emitError("EMBEDDING: empty splat raw data");
      ctx.lowering_failed_ = true;
      return false;
    }
    outBytes.resize(expectedBytes);
    for (size_t i = 0; i < expectedBytes; ++i) {
      outBytes[i] = static_cast<int8_t>(raw[i % raw.size()]);
    }
    return true;
  }
  llvm::ArrayRef<char> raw = attr.getRawData();
  if (raw.size() != expectedBytes) {
    op->emitError("EMBEDDING: data size mismatch, expected ") << expectedBytes << " bytes but got " << raw.size();
    ctx.lowering_failed_ = true;
    return false;
  }
  outBytes.assign(reinterpret_cast<const int8_t*>(raw.data()),
                  reinterpret_cast<const int8_t*>(raw.data()) + raw.size());
  return true;
}

void emitEmbedding(mlir::Operation *op, mlir::DictionaryAttr dictAttr, NSMEmitContext &ctx) {
  if (ctx.embedding_instr_emitted_) return;

  auto P = dictAttr.getAs<mlir::DictionaryAttr>("param");
  if (!P) {
    op->emitError("EMBEDDING: missing param in dictAttr");
    ctx.lowering_failed_ = true;
    return;
  }

  auto f64 = [&](const char *k, double d = 0.0) {
    if (auto a = P.getAs<mlir::FloatAttr>(k)) return a.getValueAsDouble();
    return d;
  };
  auto i64 = [&](const char *k, int64_t d = 0) {
    if (auto a = P.getAs<mlir::IntegerAttr>(k)) return a.getInt();
    return d;
  };
  auto str = [&](const char *k) -> llvm::StringRef {
    if (auto a = P.getAs<mlir::StringAttr>(k)) return a.getValue();
    return "";
  };

  llvm::StringRef table_global = str("table_global");
  llvm::StringRef bias_global = str("bias_global");
  uint32_t num_indices = static_cast<uint32_t>(i64("num_indices"));
  uint32_t vocab_size = static_cast<uint32_t>(i64("vocab_size"));
  uint32_t embed_dim = static_cast<uint32_t>(i64("embed_dim"));
  uint8_t index_bytes = static_cast<uint8_t>(i64("index_bytes"));

  float table_scale = static_cast<float>(f64("table_scale"));
  int32_t table_zp = static_cast<int32_t>(i64("table_zp"));
  float bias_scale = static_cast<float>(f64("bias_scale"));
  int32_t bias_zp = static_cast<int32_t>(i64("bias_zp"));
  float out_scale = static_cast<float>(f64("out_scale"));
  int32_t out_zp = static_cast<int32_t>(i64("out_zp"));

  if (table_global.empty()) {
    op->emitError("EMBEDDING: missing table_global");
    ctx.lowering_failed_ = true;
    return;
  }

  auto module = op->getParentOfType<mlir::ModuleOp>();
  if (!module) {
    op->emitError("EMBEDDING: cannot find parent ModuleOp");
    ctx.lowering_failed_ = true;
    return;
  }

  auto getDenseAttr = [&](llvm::StringRef globalName) -> mlir::DenseElementsAttr {
    if (globalName.empty()) return nullptr;
    auto globalOp = module.lookupSymbol<mlir::memref::GlobalOp>(globalName);
    if (!globalOp) return nullptr;
    return mlir::dyn_cast_or_null<mlir::DenseElementsAttr>(globalOp.getConstantInitValue());
  };

  mlir::DenseElementsAttr tableAttr = getDenseAttr(table_global);
  if (!tableAttr) {
    op->emitError("EMBEDDING: could not resolve table_global symbol: ") << table_global;
    ctx.lowering_failed_ = true;
    return;
  }

  std::vector<int8_t> tableBytes;
  size_t expectedTableBytes = static_cast<size_t>(vocab_size) * embed_dim;
  if (!extractBytes(op, tableAttr, expectedTableBytes, tableBytes, ctx)) {
    return;
  }

  bool has_bias = !bias_global.empty();
  std::vector<float> P_vec;
  if (has_bias) {
    mlir::DenseElementsAttr biasAttr = getDenseAttr(bias_global);
    if (!biasAttr) {
      op->emitError("EMBEDDING: could not resolve bias_global symbol: ") << bias_global;
      ctx.lowering_failed_ = true;
      return;
    }
    std::vector<int8_t> biasBytes;
    size_t expectedBiasBytes = static_cast<size_t>(num_indices) * embed_dim;
    if (!extractBytes(op, biasAttr, expectedBiasBytes, biasBytes, ctx)) {
      return;
    }
    // Constant-fold position bias at compile time:
    // P[i] = (float)((int32_t)pos8[i] - bias_zp) * (float)bias_scale
    P_vec.resize(expectedBiasBytes);
    for (size_t i = 0; i < expectedBiasBytes; ++i) {
      P_vec[i] = static_cast<float>(static_cast<int32_t>(biasBytes[i]) - bias_zp) * bias_scale;
    }
  }

  ctx.activeEmitter->alignWeights(16);
  uint64_t table_off = ctx.activeEmitter->appendWeights(tableBytes.data(), tableBytes.size());

  uint64_t bias_off = 0;
  if (has_bias) {
    ctx.activeEmitter->alignWeights(16);
    bias_off = ctx.activeEmitter->appendWeights(P_vec.data(), P_vec.size() * sizeof(float));
  }

  NeonCPUFallbackEmbeddingInstr I{};
  I.opcode = NeonOpcode::CPU_FALLBACK;
  I.fallback_id = NEON_CPU_FALLBACK_EMBEDDING;
  I.src_offset = 0;
  I.dst_offset = 0;
  I.table_offset = table_off;
  I.bias_offset = bias_off;
  I.num_indices = num_indices;
  I.vocab_size = vocab_size;
  I.embed_dim = embed_dim;
  I.index_bytes = index_bytes;
  I.has_bias = has_bias ? 1 : 0;
  I._pad[0] = 0;
  I._pad[1] = 0;
  I.table_scale = table_scale;
  I.table_zero_point = table_zp;
  I.output_scale = out_scale;
  I.output_zero_point = out_zp;

  ctx.activeEmitter->appendCPUFallbackEmbedding(I, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
  ctx.embedding_instr_emitted_ = true;
}

} // namespace npu_mlir
