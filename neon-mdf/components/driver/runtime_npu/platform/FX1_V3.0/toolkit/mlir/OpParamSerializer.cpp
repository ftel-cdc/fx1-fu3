#include "device/VP_FX1_V2.0/toolkit/mlir/OpParamSerializer.h"
#include "npu_mlir/Support/TfliteRounding.h"
#include <vector>
#include <cassert>

namespace npu_mlir {

std::array<uint8_t, 256> buildBakedActivationLut(
    int actMode, llvm::ArrayRef<int8_t> lutRaw,
    int32_t zpIn, int32_t zpSigmoid, int32_t zpOut,
    int64_t hwScale, int64_t hwShift) {
    std::array<uint8_t, 256> baked_lut;
    baked_lut.fill(0);

    if (actMode == 1) {
        // ReLU
        for (int x_i8 = -128; x_i8 <= 127; ++x_i8) {
            int64_t x_val = x_i8 - zpIn;
            if (x_val < 0) x_val = 0;
            int64_t res = x_val + zpOut;
            int64_t res_clamped = std::max((int64_t)-128, std::min((int64_t)127, res));
            int hw_idx = (x_i8 + 128) & 0xFF;
            baked_lut[hw_idx] = static_cast<uint8_t>(res_clamped & 0xFF);
        }
    } else {
        // SiLU (actMode == 2) or GELU / default
        for (int x_i8 = -128; x_i8 <= 127; ++x_i8) {
            // x_i8 is the final quantized conv output q (zp folded into the OBP bias at
            // runtime, NPUV4Runtime::buildAdjustedBias), so the table covers the full
            // int8 range of q and the sigmoid table is indexed by q directly.
            int64_t x_dequant = x_i8 - zpIn;
            int mlir_idx = x_i8 + 128;
            
            int raw_sig = 0;
            if (lutRaw.size() == 256) {
                raw_sig = static_cast<uint8_t>(lutRaw[mlir_idx]);
            }
            
            int64_t sig_int8 = raw_sig <= 127 ? raw_sig : raw_sig - 256;
            int64_t sig_dequant = sig_int8 - zpSigmoid;
            
            int64_t prod = x_dequant * sig_dequant;
            int64_t res = tfl::multiplyByQuantizedMultiplier(static_cast<int32_t>(prod),
                                                             static_cast<int32_t>(hwScale),
                                                             31 - static_cast<int>(hwShift)) + zpOut;
            
            int64_t res_clamped = std::max((int64_t)-128, std::min((int64_t)127, res));
            int hw_idx = (x_i8 + 128) & 0xFF;
            baked_lut[hw_idx] = static_cast<uint8_t>(res_clamped & 0xFF);
        }
    }
    return baked_lut;
}

std::map<std::string, std::pair<uint64_t, size_t>>
Conv2DOBPSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;

    if (kernelData.empty() || biasData.empty() || multiplierData.empty()) {
        printf("ERROR: Empty data! kernel=%zu, bias=%zu, mult=%zu\n", kernelData.size(), biasData.size(), multiplierData.size());
        return offsets; // return empty if missing data
    }

    // Tile geometry. K and OC are padded up to the systolic array width (saTile);
    // K_padded must match the im2col matrix produced by Im2ColConvToGemmPass
    // (which pads with the same hw_config tile_size), and OC_padded gives whole
    // saTile-column tiles.
    const int64_t T          = (saTile > 0) ? saTile : 32;
    const int64_t K          = KH * KW * CI;
    const int64_t K_padded   = (K + T - 1) / T * T;
    const int64_t OC_padded  = (OC + T - 1) / T * T;
    const int64_t OC_tiles   = OC_padded / T;

    // One OC-tile of weights is [K_padded][T] bytes and must fit ONE SRAM B
    // ping-pong bank (V4.5: 81 KiB, sram_top.h SRAMB_CAP_A = 81*1024/(X_DIM*1)).
    // The native datapath has no cross-K partial-sum accumulation, so a K that
    // does not fit cannot be split — fail loudly.
    const int64_t kSramBBankBytes = 81 * 1024;
    const int64_t kMaxKPadded     = kSramBBankBytes / T;      // 2592 for T = 32
    if (K_padded > kMaxKPadded) {
        printf("ERROR: K_padded=%lld exceeds SRAM B bank capacity %lld rows "
               "(KH=%lld KW=%lld CI=%lld, tile=%lld). The V4.5 32x32 native path "
               "cannot split K (no cross-K psum accumulation).\n",
               (long long)K_padded, (long long)kMaxKPadded,
               (long long)KH, (long long)KW, (long long)CI, (long long)T);
        return offsets;
    }
    if ((int64_t)kernelData.size() < OC * K) {
        printf("ERROR: kernel data too small: have %zu, need OC*K = %lld\n",
               kernelData.size(), (long long)(OC * K));
        return offsets;
    }
    // bias/multiplier are indexed per output channel below.
    if ((int64_t)biasData.size() < OC || (int64_t)multiplierData.size() < OC) {
        printf("ERROR: per-channel data too small for OC=%lld: bias=%zu, mult=%zu\n",
               (long long)OC, biasData.size(), multiplierData.size());
        return offsets;
    }

    // 1. Serialize Kernel into native [OC][CI][KH][KW] order (the IFMAP feeder's
    //    k walk) padded to K_padded. OIHW input is already in that order.
    std::vector<int8_t> padded_kernel(OC_padded * K_padded, 0);
    for (int64_t oc = 0; oc < OC; ++oc) {
        for (int64_t ci = 0; ci < CI; ++ci) {
            for (int64_t kh = 0; kh < KH; ++kh) {
                for (int64_t kw = 0; kw < KW; ++kw) {
                    const int64_t native_k = ci * (KH * KW) + kh * KW + kw;
                    const int64_t src_idx = kernelIsOIHW
                        ? oc * K + native_k                                         // OIHW
                        : oc * (KH * KW * CI) + kh * (KW * CI) + kw * CI + ci;      // OHWI (legacy)
                    padded_kernel[oc * K_padded + native_k] = kernelData[src_idx];
                }
            }
        }
    }

    // Transpose into per-OC-tile [K_padded, T] blocks, which is the [K, N]
    // row-major layout the weight feeder streams.
    std::vector<int8_t> transposed_kernel;
    transposed_kernel.reserve(OC_tiles * K_padded * T);
    for (int64_t tile = 0; tile < OC_tiles; ++tile) {
        for (int64_t k = 0; k < K_padded; ++k) {
            for (int64_t j = 0; j < T; ++j) {
                transposed_kernel.push_back(padded_kernel[(tile * T + j) * K_padded + k]);
            }
        }
    }

    uint64_t kernel_offset = emitter.appendWeights(transposed_kernel.data(), transposed_kernel.size());
    offsets["kernel"] = {kernel_offset, transposed_kernel.size()};

    // 2. Align 16-byte before writing OBP parameters
    emitter.alignWeights(16);

    // 3. Serialize Bias. NOTE: out_zp is deliberately NOT folded here -- it is
    //    folded at RUNTIME, per OC tile, by NPUV4Runtime::buildAdjustedBias().
    //    It cannot be handled by the OBP LUT as originally intended: the OBP
    //    clamps the requantized accumulator to int8 BEFORE forming the LUT
    //    index (verified by disassembly of Obp::pipeline_process), so for
    //    out_zp = -128 the table would only ever be able to emit [-128,-1].
    //    roundTerm is still not folded here.
    std::vector<int32_t> bias_effective(OC_padded, 0);
    for (int64_t oc = 0; oc < OC; ++oc) {
        bias_effective[oc] = biasData[oc];
    }
    uint64_t bias_offset = emitter.appendWeights(bias_effective.data(), bias_effective.size() * sizeof(int32_t));
    offsets["bias"] = {bias_offset, bias_effective.size() * sizeof(int32_t)};

    // 4. Serialize Multiplier
    std::vector<int32_t> mult_int32(OC_padded, 1);
    for (int64_t oc = 0; oc < OC; ++oc) {
        int64_t val = multiplierData[oc];
        if (val > 2147483647LL) val = 2147483647LL;
        if (val < -2147483648LL) val = -2147483648LL;
        mult_int32[oc] = static_cast<int32_t>(val);
    }
    uint64_t mult_offset = emitter.appendWeights(mult_int32.data(), mult_int32.size() * sizeof(int32_t));
    offsets["multiplier"] = {mult_offset, mult_int32.size() * sizeof(int32_t)};

    // 5. Serialize Shift
    std::vector<int32_t> shift_arr(OC_padded, static_cast<int32_t>(shift));
    uint64_t shift_offset = emitter.appendWeights(shift_arr.data(), shift_arr.size() * sizeof(int32_t));
    offsets["shift"] = {shift_offset, shift_arr.size() * sizeof(int32_t)};

    // 6. Serialize activation LUT (T lanes x 256 bytes for OBP RAM) if requested.
    //    V4.5 OBP has 32 lanes; the compact alias window is 0x20000..0x21FFF
    //    (CDC_NPU_VP_OBP_A_LUT_SIZE = 0x2000 = 32 * 256). Writing 64 lanes here
    //    would overrun the alias into the bias window.
    if (actMode == 2) {
        std::array<uint8_t, 256> baked_lut = buildBakedActivationLut(
            /*actMode=*/2, siluLutRaw, siluZpInput, siluZpSigmoid, siluZpOutput,
            siluHwScale, siluHwShift);

        std::vector<uint8_t> baked_lut_lanes(static_cast<size_t>(T) * 256, 0);
        for (int64_t l = 0; l < T; ++l) {
            std::memcpy(baked_lut_lanes.data() + l * 256, baked_lut.data(), 256);
        }
        uint64_t lut_offset = emitter.appendWeights(baked_lut_lanes.data(), baked_lut_lanes.size());
        offsets["lut"] = {lut_offset, baked_lut_lanes.size()};
        offsets["lut_single"] = {lut_offset, 256};
    }

    return offsets;
}

std::map<std::string, std::pair<uint64_t, size_t>>
AddFusedParamSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;

    const uint64_t ub = static_cast<uint64_t>(bias);
    std::vector<int32_t> add_params = {
        m_a, m_b,
        static_cast<int32_t>(static_cast<uint32_t>(ub & 0xFFFFFFFFu)),
        static_cast<int32_t>(static_cast<uint32_t>(ub >> 32)),
        n, z_c,
        static_cast<int32_t>(NEON_ADD_FUSED_PARAMS_MAGIC),
        0
    };
    assert(add_params.size() == NEON_ADD_FUSED_PARAMS_WORDS);

    emitter.alignWeights(16);
    uint64_t offset = emitter.appendWeights(add_params.data(), add_params.size() * sizeof(int32_t));
    offsets["add_params"] = {offset, add_params.size() * sizeof(int32_t)};
    return offsets;
}

std::map<std::string, std::pair<uint64_t, size_t>>
MulFusedParamSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;

    std::vector<int32_t> mul_params = {
        m, n, z_a, z_b, z_c,
        static_cast<int32_t>(NEON_MUL_FUSED_PARAMS_MAGIC),
        0, 0
    };
    assert(mul_params.size() == NEON_MUL_FUSED_PARAMS_WORDS);

    emitter.alignWeights(16);
    uint64_t offset = emitter.appendWeights(mul_params.data(), mul_params.size() * sizeof(int32_t));
    offsets["mul_params"] = {offset, mul_params.size() * sizeof(int32_t)};
    return offsets;
}

std::map<std::string, std::pair<uint64_t, size_t>>
FCParamSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;

    const int64_t T         = (saTile > 0) ? saTile : 32;
    const int64_t K_padded  = (K + T - 1) / T * T;
    const int64_t N_padded  = (N + T - 1) / T * T;
    const int64_t OC_tiles  = N_padded / T;

    // Same SRAM B bank bound as Conv2D: one OC-tile is [K_padded][T] bytes.
    const int64_t kMaxKPadded = (81 * 1024) / T;              // 2592 for T = 32
    if (K_padded > kMaxKPadded) {
        printf("ERROR: FC K_padded=%lld exceeds SRAM B bank capacity %lld (K=%lld, tile=%lld)\n",
               (long long)K_padded, (long long)kMaxKPadded, (long long)K, (long long)T);
        return offsets;
    }

    // 1. Kernel: OC_tiles blocks of [K_padded][T], row-major inside each block.
    //    Source `kernelData` is [K][N] row-major (MatMul.cpp rhs layout).
    std::vector<int8_t> tiled_kernel(static_cast<size_t>(OC_tiles) * K_padded * T, 0);
    for (int64_t t = 0; t < OC_tiles; ++t) {
        for (int64_t k = 0; k < K_padded; ++k) {
            for (int64_t j = 0; j < T; ++j) {
                const int64_t n = t * T + j;
                int8_t v = 0;
                if (k < K && n < N) {
                    const int64_t idx = k * N + n;
                    if (idx < (int64_t)kernelData.size())
                        v = kernelData[idx];
                }
                tiled_kernel[((size_t)t * K_padded + k) * T + j] = v;
            }
        }
    }
    uint64_t kernel_offset = emitter.appendWeights(tiled_kernel.data(), tiled_kernel.size());
    offsets["kernel"] = {kernel_offset, tiled_kernel.size()};
    // Per-OC-tile stride, consumed by FCEmitter when it emits one FC instr per tile.
    offsets["kernel_tile_stride"] = {(uint64_t)(K_padded * T), (size_t)OC_tiles};

    emitter.alignWeights(16);

    // 2/3/4. bias | multiplier | shift, each N_padded int32 entries, back to back —
    //        EXACTLY the layout Conv2DOBPSerializer emits, so NPUV4Runtime can use
    //        one `obp_bias_base_ + oc_padded * 4 * section` formula for CONV2D and FC.
    std::vector<int32_t> bias_effective(N_padded, 0);
    for (int64_t n = 0; n < N && n < (int64_t)biasData.size(); ++n)
        bias_effective[n] = biasData[n];
    uint64_t bias_offset = emitter.appendWeights(bias_effective.data(),
                                                 bias_effective.size() * sizeof(int32_t));
    offsets["bias"] = {bias_offset, bias_effective.size() * sizeof(int32_t)};

    std::vector<int32_t> mult_int32(N_padded, 1);
    for (int64_t n = 0; n < N; ++n) {
        int64_t val = (n < (int64_t)multiplierData.size()) ? multiplierData[n] : 1;
        if (val >  2147483647LL) val =  2147483647LL;
        if (val < -2147483648LL) val = -2147483648LL;
        mult_int32[n] = static_cast<int32_t>(val);
    }
    uint64_t mult_offset = emitter.appendWeights(mult_int32.data(),
                                                 mult_int32.size() * sizeof(int32_t));
    offsets["multiplier"] = {mult_offset, mult_int32.size() * sizeof(int32_t)};

    std::vector<int32_t> shift_arr(N_padded, static_cast<int32_t>(shift));
    uint64_t shift_offset = emitter.appendWeights(shift_arr.data(),
                                                  shift_arr.size() * sizeof(int32_t));
    offsets["shift"] = {shift_offset, shift_arr.size() * sizeof(int32_t)};

    return offsets;
}

std::map<std::string, std::pair<uint64_t, size_t>>
SumParamSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;

    int32_t bias = static_cast<int32_t>(-K * (int64_t)input_zero_point);
    int32_t m0_i32 = static_cast<int32_t>(m0);
    int32_t shift_i32 = static_cast<int32_t>(shift);
    int32_t z_out_i32 = output_zero_point;

    std::vector<int32_t> sum_params = {
        bias,
        m0_i32,
        shift_i32,
        z_out_i32
    };

    emitter.alignWeights(16);
    uint64_t offset = emitter.appendWeights(sum_params.data(), sum_params.size() * sizeof(int32_t));
    offsets["sum_params"] = {offset, sum_params.size() * sizeof(int32_t)};
    return offsets;
}

std::map<std::string, std::pair<uint64_t, size_t>>
RichGemmParamSerializer::serialize(BinaryEmitter& emitter) {
    std::map<std::string, std::pair<uint64_t, size_t>> offsets;
    slice_w_offsets.clear();

    for (int64_t c = 0; c < OC; ++c) {
        std::vector<int8_t> slice_w(K, 0);
        if (kernel_is_oc_major) {
            for (int64_t k = 0; k < K; ++k) {
                int64_t idx = c * K + k;
                if (idx < (int64_t)kernelData.size()) {
                    slice_w[k] = kernelData[idx];
                }
            }
        } else {
            for (int64_t k = 0; k < K; ++k) {
                int64_t idx = k * OC + c;
                if (idx < (int64_t)kernelData.size()) {
                    slice_w[k] = kernelData[idx];
                }
            }
        }
        uint64_t w_off = emitter.appendWeights(
            reinterpret_cast<const uint8_t*>(slice_w.data()),
            slice_w.size());
        emitter.alignWeights(16);
        slice_w_offsets.push_back(w_off);
    }
    if (!slice_w_offsets.empty()) {
        offsets["kernel"] = {slice_w_offsets[0], (size_t)(OC * K)};
    }

    if (!int32BiasData.empty()) {
        emitter.alignWeights(16);
        bias_base_offset = emitter.appendWeights(
            reinterpret_cast<const uint8_t*>(int32BiasData.data()),
            int32BiasData.size() * sizeof(int32_t));
        offsets["bias"] = {bias_base_offset, int32BiasData.size() * sizeof(int32_t)};
        emitter.alignWeights(16);
    } else {
        bias_base_offset = 0;
    }

    return offsets;
}





} // namespace npu_mlir

