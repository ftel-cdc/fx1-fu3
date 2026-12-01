#ifndef NPU_MLIR_OP_PARAM_SERIALIZER_H
#define NPU_MLIR_OP_PARAM_SERIALIZER_H

#include "toolkit/codegen/BinaryEmitter.h"
#include "mlir/IR/BuiltinAttributes.h"
#include <map>
#include <string>

namespace npu_mlir {

/// Build 256-byte baked activation LUT for SiLU, ReLU, GELU, etc.
std::array<uint8_t, 256> buildBakedActivationLut(
    int actMode, llvm::ArrayRef<int8_t> lutRaw,
    int32_t zpIn, int32_t zpSigmoid, int32_t zpOut,
    int64_t hwScale, int64_t hwShift);

/// Abstract base: serialize parameters của một Op group vào BinaryEmitter.
/// Trả về byte offset của các parameter được ghi.
struct OpParamSerializer {
    virtual ~OpParamSerializer() = default;
    
    /// Ghi tất cả parameter bytes vào emitter.
    /// Trả về map: param_name -> (offset_in_weights_section, size_bytes)
    virtual std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) = 0;
};

/// Conv2D + AddBias + Requant + SiLU serializer
struct Conv2DOBPSerializer : public OpParamSerializer {
    // Inputs extracted from MLIR IR:
    llvm::ArrayRef<int8_t>   kernelData;    // raw weights: OIHW (kernelIsOIHW) or OHWI
    bool                     kernelIsOIHW = false;   // true when the frontend emitted OIHW (NCHW mode)
    int64_t                  OC, KH, KW, CI;
    llvm::ArrayRef<int32_t>  biasData;      // per-channel bias
    llvm::ArrayRef<int64_t>  multiplierData;// per-channel M_int
    int64_t                  shift;         // SHIFT scalar (= 30)
    int64_t                  roundTerm;     // 2^(SHIFT-1)
    llvm::ArrayRef<int8_t>   siluLutRaw;    // 256-entry raw sigmoid LUT from MLIR
    
    // SiLU hardware baking params
    int64_t                  siluHwScale = 2024603793;
    int                      siluHwShift = 38;
    int64_t                  siluZpInput = 0;
    int64_t                  siluZpSigmoid = 0;
    int64_t                  siluZpOutput = 0;

    int64_t                  input_zero_point = 0;
    int64_t                  convOutputZeroPoint = 0;
    int64_t                  modelOutputZeroPoint = 0;
    int                      actMode = 0;
    int64_t                  saTile = 32;   // X_DIM == Y_DIM, set from NSMEmitContext::sa_tile_

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};

struct FCParamSerializer : public OpParamSerializer {
    int64_t                  K = 0, N = 0;
    int64_t                  saTile = 32;
    int32_t                  shift = -30;
    llvm::ArrayRef<int8_t>   kernelData;   // [K][N] row-major
    llvm::ArrayRef<int32_t>  biasData;
    llvm::ArrayRef<int64_t>  multiplierData;
    int64_t                  roundTerm = 536870912;

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};

/// Fused-requant ADD / SUB block ("Full-flow Add (Optimized).md" §2.4, §11; SUB
/// has m_b < 0), layout in
/// core/NPU_ISA.h (NEON_ADD_FUSED_PARAMS_*):
///   [0] m_a  [1] m_b  [2] bias_lo  [3] bias_hi  [4] n  [5] z_c  [6] magic  [7] 0
struct AddFusedParamSerializer : public OpParamSerializer {
    int32_t m_a = 0;
    int32_t m_b = 0;
    int64_t bias = 0;
    int32_t n = 0;
    int32_t z_c = 0;

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};

/// Fused-requant MUL block ("Full-flow Mul (Optimized).md" §3.4), layout in
/// core/NPU_ISA.h (NEON_MUL_FUSED_PARAMS_*):
///   [0] m  [1] n  [2] z_a  [3] z_b  [4] z_c  [5] magic  [6] 0  [7] 0
struct MulFusedParamSerializer : public OpParamSerializer {
    int32_t m = 0;
    int32_t n = 0;
    int32_t z_a = 0;
    int32_t z_b = 0;
    int32_t z_c = 0;

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};

struct SumParamSerializer : public OpParamSerializer {
    int64_t K;
    int64_t N;
    int32_t input_zero_point;
    int32_t output_zero_point;
    int64_t m0;
    int32_t shift = -30;

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};

struct RichGemmParamSerializer : public OpParamSerializer {
    llvm::ArrayRef<int8_t>  kernelData;
    int64_t                 K = 64;
    int64_t                 OC = 1;
    llvm::ArrayRef<int32_t> int32BiasData;
    bool                    kernel_is_oc_major = false;

    std::vector<uint64_t>   slice_w_offsets;
    uint64_t                bias_base_offset = 0;

    std::map<std::string, std::pair<uint64_t, size_t>>
    serialize(BinaryEmitter& emitter) override;
};


} // namespace npu_mlir


#endif // NPU_MLIR_OP_PARAM_SERIALIZER_H
