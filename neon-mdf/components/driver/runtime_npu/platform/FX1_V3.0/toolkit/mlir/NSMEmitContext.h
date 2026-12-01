#pragma once

#include <vector>
#include <string>
#include <cstdlib>
#include <cstring>
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Value.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "llvm/ADT/DenseMap.h"
#include "core/NPU_ISA.h"
#include "toolkit/codegen/BinaryEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/CpuOpEmitHook.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/OpParamSerializer.h"

namespace npu_mlir {

constexpr size_t kOutputAccumulatorSRAMBytes = 65536;
constexpr int32_t kConvOutputZeroPoint = -8;
constexpr int32_t kMulOutputZeroPoint = -127;

// HasNpuTop ELEM_WISE (HAS_ELEMWISE): ADD / SUB / MAX_POOL go to the VP vector unit unless
// NEON_HAS_NO_ELEM=1 (A/B runs against the CPU fallbacks). NEON_HAS_CAST=1 also maps requant-only
// casts (rounding differs from the LUT on exact ties; off by default).
inline bool nsmEnvFlag(const char *name) {
  const char *v = std::getenv(name);
  return v && *v && std::strcmp(v, "0") != 0;
}
inline bool hasElemwiseEnabled() { return !nsmEnvFlag("NEON_HAS_NO_ELEM"); }
inline bool hasCastOnElemEnabled() { return hasElemwiseEnabled() && nsmEnvFlag("NEON_HAS_CAST"); }
inline bool hasLayerNormEnabled() { return !nsmEnvFlag("NEON_HAS_NO_LN"); }
inline bool hasDmaEnabled() { return !nsmEnvFlag("NEON_HAS_NO_DMA"); }
inline bool hasAvgPoolEnabled() { return hasElemwiseEnabled() && !nsmEnvFlag("NEON_HAS_NO_AVG"); }

enum class RichEligibility {
  Ok,
  NonUnitKernel,
  ActNeedsRealDomain,
  ReluNonZeroOutZp,
  PlanarNeedsDeinterleave,
  Im2colTooLarge,
  SramOverflow
};

struct RichSlice {
  uint32_t n = 1;
  uint32_t first_channel = 0;
  float w_scale = 1.0f;
  uint64_t w_offset = 0;
  uint64_t bias_offset = 0;
  uint64_t out_offset = 0;
};

struct RichPlan {
  RichEligibility status = RichEligibility::Ok;
  const char *reason = nullptr;
  float in_scale = 1.0f;
  float out_scale = 1.0f;
  bool fold_out_zp_into_bias = false;
  bool needs_deinterleave = false;
  int64_t act_mode = 0;
  bool needs_lut = false;
  bool needs_im2col = false;
  bool nchw = false;   // activation + output tensors are NCHW (plan §2.5)
  uint32_t im2col_ih = 0, im2col_iw = 0, im2col_ic = 0;
  uint32_t im2col_kh = 1, im2col_kw = 1;
  uint32_t im2col_stride_h = 1, im2col_stride_w = 1;
  uint32_t im2col_dilation_h = 1, im2col_dilation_w = 1;
  uint32_t im2col_pad_t = 0, im2col_pad_l = 0;
  uint32_t im2col_ho = 0, im2col_wo = 0;
  uint32_t m_tile = 0;
  uint32_t num_m_tiles = 1;
  llvm::SmallVector<RichSlice> slices;
  llvm::SmallVector<int32_t> bias;
  llvm::SmallVector<float> float_bias;
};

RichPlan planRichGemm(llvm::ArrayRef<double> w_scales, double s_in, double s_out,
                      int32_t z_in, int32_t z_out, int32_t z_cv,
                      int64_t act_mode,
                      int64_t kh, int64_t kw, int64_t M, int64_t K, int64_t OC,
                      llvm::ArrayRef<int32_t> bias_raw,
                      llvm::ArrayRef<int64_t> multiplier_data,
                      int64_t requant_shift,
                      llvm::ArrayRef<int8_t> kernel, bool kernel_is_oc_major,
                      uint32_t ih = 0, uint32_t iw = 0, uint32_t ic = 0,
                      uint32_t stride_h = 1, uint32_t stride_w = 1,
                      uint32_t dilation_h = 1, uint32_t dilation_w = 1,
                      uint32_t pad_t = 0, uint32_t pad_l = 0,
                      uint32_t ho = 0, uint32_t wo = 0,
                      uint64_t a_buffer_size = 80896,
                      uint64_t c_buffer_size = 1536 * 32 * sizeof(int32_t),
                      uint64_t b_bank_size = 82944,
                      bool nchw_io = false);


struct OBPEpilogueState {
  std::vector<int8_t> kernel_data;
  int64_t oc = 32, kh = 3, kw = 3, ci = 3;
  std::vector<int32_t> bias_data;
  std::vector<int64_t> multiplier_data;
  std::vector<int8_t> silu_lut_data;
  std::vector<int32_t> shift_data;
  bool has_addbias_requant = false;
  bool has_sigmoid_lut = false;
  bool has_silu_multiply = false;
  bool flushed = false;
  bool is_silu = false;
  int32_t output_zp = kConvOutputZeroPoint;
};

struct NSMEmitContext {
  BinaryEmitter *activeEmitter = nullptr;
  llvm::DenseMap<mlir::Value, uint32_t> tensorMap;
  std::vector<uint64_t> tensor_sizes_;
  uint32_t nextTensorIdx = 0;
  uint64_t current_weight_offset = 0;
  uint64_t cached_bias_offset_ = 0;
  uint64_t cached_scale_offset_ = 0;
  uint64_t cached_shift_offset_ = 0;
  uint64_t cached_lut_offset_ = 0;
  uint32_t modelInputTensorIdx = 0;
  uint32_t modelOutputTensorIdx = 1;
  NeonDtype modelDtype = NeonDtype::INT8;
  int32_t modelInputZeroPoint = 0;
  int32_t convOutputZeroPoint = kConvOutputZeroPoint;
  int32_t modelOutputZeroPoint = kMulOutputZeroPoint;
  int32_t siluSigmoidZeroPoint = -128;
  int64_t siluMulScale = 0;
  int32_t siluMulShift = 0;
  bool hasSiluMulParams = false;
  bool hasQuantMetadata = false;
  bool customQuantEmitted = false;
  bool hasEmittedNativeConfig = false;
  bool hasEmittedDWNativeConfig = false;
  bool richMode = false;
  bool emitLoops_ = false;
  bool cpuDirect = false;
  bool cdOpgen = true;
  std::string targetName = "VP_FX1_V2.0";
  // Vector-core code generator of the target (nullptr = none, e.g. VP_FX1_V2.0). Set by
  // convert-accel-to-nsm from the backend; used for dw_backend = "vcore".
  CpuOpEmitHook *cpuOpHook = nullptr;

  uint32_t sa_tile_ = 32;               // systolic tile (X_DIM == Y_DIM)
  uint64_t a_buffer_size_ = 161792;     // SRAM A total
  uint64_t b_buffer_size_ = 165888;
  uint64_t c_buffer_size_ = 196608;     // SRAM C total
  uint64_t a_bank_size_   = 80896;      // rich DMA prefetch cap (79 KiB)
  uint64_t b_bank_size_   = 82944;      // rich DMA prefetch cap (81 KiB)

  OBPEpilogueState pending_obp_;
  struct { bool flushed = false; } pending_mul_obp_;
  struct { bool flushed = false; } pending_sub_obp_;

  llvm::DenseSet<mlir::Operation *> emitted_;
  bool lowering_failed_ = false;
  bool fc_instr_emitted_ = false;
  bool sum_instr_emitted_ = false;
  bool conv_rich_instr_emitted_ = false;
  bool transpose_instr_emitted_ = false;
  bool add_instr_emitted_ = false;
  bool mul_instr_emitted_ = false;
  bool sub_instr_emitted_ = false;
  bool dw_instr_emitted_ = false;
  bool layernorm_instr_emitted_ = false;
  bool embedding_instr_emitted_ = false;
  // A whole-layer HAS_CONV2D (nsm_config.has_tiling) was emitted for this op; later visits
  // of the same compute op (loop iterations) must not emit it again.
  bool has_conv_emitted_ = false;
  bool attention_instr_emitted_ = false;

  void resetPerOpState() {
    hasEmittedNativeConfig = false;
    hasEmittedDWNativeConfig = false;
    cached_bias_offset_ = 0;
    cached_scale_offset_ = 0;
    cached_shift_offset_ = 0;
    cached_lut_offset_ = 0;
    fc_instr_emitted_ = false;
    sum_instr_emitted_ = false;
    conv_rich_instr_emitted_ = false;
    transpose_instr_emitted_ = false;
    add_instr_emitted_ = false;
    mul_instr_emitted_ = false;
    sub_instr_emitted_ = false;
    dw_instr_emitted_ = false;
    layernorm_instr_emitted_ = false;
    embedding_instr_emitted_ = false;
    has_conv_emitted_ = false;
    attention_instr_emitted_ = false;
    pending_obp_ = OBPEpilogueState{};
    pending_mul_obp_.flushed = false;
    pending_sub_obp_.flushed = false;
  }


  // Running high-water mark of the DRAM scratch arena, in bytes. Real bump
  // allocation -- replaces the old `idx * kOutputAccumulatorSRAMBytes` stride,
  // which placed tensor N at N*64KB inside a declared 64KB arena.
  // Seeded by AccelToNSMPass to clear the 1000/1001/1002 SRAM tile descriptors.
  uint64_t scratch_high_water_ = 0;

  uint32_t getTensorIdx(mlir::Value v, uint64_t size_bytes) {
    mlir::Value root = v;
    while (root) {
      if (auto subview = root.getDefiningOp<mlir::memref::SubViewOp>()) {
        root = subview.getSource();
        continue;
      }
      if (auto cast = root.getDefiningOp<mlir::memref::CastOp>()) {
        root = cast.getSource();
        continue;
      }
      if (auto recast = root.getDefiningOp<mlir::memref::ReinterpretCastOp>()) {
        root = recast.getSource();
        continue;
      }
      break;
    }

    auto it = tensorMap.find(root);
    if (it != tensorMap.end())
      return it->second;
    uint32_t idx = nextTensorIdx++;
    tensorMap[root] = idx;
    if (idx >= tensor_sizes_.size())
      tensor_sizes_.resize(idx + 1, 0);
    tensor_sizes_[idx] = size_bytes;

    if (activeEmitter) {
      NeonMemAlloc alloc = {};
      alloc.tensor_idx = idx;
      // func.func arguments are the model input/output. They live in DRAM
      // (CDC_RAW_IN0 / CDC_ISP_OUT0) and main.cpp's getTensorPtr resolves them
      // directly, never through this plan -- so they must not consume scratch,
      // or every fragment would declare a multi-megabyte arena and be rejected.
      if (mlir::isa<mlir::BlockArgument>(root)) {
        alloc.offset = 0;
      } else {
        uint64_t off = (scratch_high_water_ + 63ull) & ~63ull; // 64-byte align
        alloc.offset = off;
        scratch_high_water_ = off + size_bytes;
      }
      alloc.size_bytes = size_bytes;
      alloc.first_use_op = 0;
      alloc.last_use_op = 1000;
      activeEmitter->appendMemAlloc(alloc);
    }
    return idx;
  }

  uint32_t allocateTensor(uint64_t size_bytes, bool isModelIO = false) {
    uint32_t idx = nextTensorIdx++;
    if (idx >= tensor_sizes_.size())
      tensor_sizes_.resize(idx + 1, 0);
    tensor_sizes_[idx] = size_bytes;

    if (activeEmitter) {
      NeonMemAlloc alloc = {};
      alloc.tensor_idx = idx;
      if (isModelIO) {
        alloc.offset = 0;
      } else {
        uint64_t off = (scratch_high_water_ + 63ull) & ~63ull; // 64-byte align
        alloc.offset = off;
        scratch_high_water_ = off + size_bytes;
      }
      alloc.size_bytes = size_bytes;
      alloc.first_use_op = 0;
      alloc.last_use_op = 1000;
      activeEmitter->appendMemAlloc(alloc);
    }
    return idx;
  }
};

uint64_t getMemRefSizeBytes(mlir::Type type);
uint64_t getMemRefNumElements(mlir::MemRefType type);
int64_t evaluateValue(mlir::Value val, const llvm::DenseMap<mlir::Value, int64_t> &env);
uint64_t computeSubViewDramOffset(mlir::Value val, const llvm::DenseMap<mlir::Value, int64_t> &env);
mlir::memref::GetGlobalOp findGetGlobal(mlir::Value val);
mlir::DenseElementsAttr getGlobalDenseAttrFromVal(mlir::Value val);

} // namespace npu_mlir
