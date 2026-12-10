#include "DWConvQCPUFallback.h"
#include "CPUFallbackRegistry.h"
#include "FallbackIO.h"
#include "../../core/NPUUnsupportedOpFallback.h"
#include "../../core/NPU_ISA.h"
#include "../support/NeonLog.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

static inline int8_t clamp8(int32_t v, int32_t act_min, int32_t act_max) {
    if (v < act_min) return static_cast<int8_t>(act_min);
    if (v > act_max) return static_cast<int8_t>(act_max);
    return static_cast<int8_t>(v);
}

static inline int32_t sat16(int64_t v) {
    if (v < -32768) return -32768;
    if (v > 32767) return 32767;
    return static_cast<int32_t>(v);
}

static inline int8_t requantHw(int32_t acc, int32_t m, int32_t shift, int32_t zp, int32_t act_min, int32_t act_max) {
    int64_t p = static_cast<int64_t>(acc) * static_cast<int64_t>(m);
    int64_t r;
    if (shift > 0) {
        int64_t half = 1LL << (shift - 1);
        r = (p + half) >> shift;
    } else {
        r = p;
    }
    int32_t n = sat16(r);
    int32_t y = n + zp;
    return clamp8(y, act_min, act_max);
}

static inline int8_t requantTflite(int32_t acc, int32_t m, int32_t shift, int32_t zp, int32_t act_min, int32_t act_max) {
    int32_t res = multiplyByQuantizedMultiplier(acc, m, shift);
    res += zp;
    return clamp8(res, act_min, act_max);
}

static int8_t dwq_point(const DWQView& v, uint32_t c, uint32_t oy, uint32_t ox) {
    int32_t acc = v.bias ? v.bias[c] : 0;
    const int8_t* w_ch = v.weight + static_cast<size_t>(c) * v.kh * v.kw;

    for (uint16_t ky = 0; ky < v.kh; ++ky) {
        int32_t iy = static_cast<int32_t>(oy * v.stride_h + ky * v.dilation_h) - static_cast<int32_t>(v.pad_top);
        for (uint16_t kx = 0; kx < v.kw; ++kx) {
            int32_t ix = static_cast<int32_t>(ox * v.stride_w + kx * v.dilation_w) - static_cast<int32_t>(v.pad_left);
            int32_t in_val;
            if (iy >= 0 && iy < static_cast<int32_t>(v.in_h) && ix >= 0 && ix < static_cast<int32_t>(v.in_w)) {
                if (v.layout == NEON_LAYOUT_NCHW) {
                    in_val = v.in[(static_cast<size_t>(c) * v.in_h + iy) * v.in_w + ix];
                } else {
                    in_val = v.in[(static_cast<size_t>(iy) * v.in_w + ix) * v.channels + c];
                }
            } else {
                in_val = v.in_zp;
            }
            int32_t w_val = w_ch[ky * v.kw + kx];
            acc += in_val * w_val;
        }
    }

    int32_t m = v.mult ? v.mult[c] : 0;
    int32_t sh = v.shift_per_ch ? v.shift_per_ch[c] : v.shift;
    if (v.rounding == 0) {
        return requantHw(acc, m, sh, v.out_zp, v.act_min, v.act_max);
    } else {
        return requantTflite(acc, m, sh, v.out_zp, v.act_min, v.act_max);
    }
}

bool dwconvQFallback(const RuntimeOp& op, const NPUModel& model) {
    if (!op.instr_ptr || op.instr_size < sizeof(NeonCPUFallbackDWConvQInstr)) {
        return false;
    }

    const auto* instr = static_cast<const NeonCPUFallbackDWConvQInstr*>(op.instr_ptr);
    if (instr->fallback_id != NEON_CPU_FALLBACK_DWCONV_Q) {
        return false;
    }

    if (op.input_tensor_idx >= model.tensors.size() || op.output_tensor_idx >= model.tensors.size()) {
        return false;
    }

    const auto& in_tensor = model.tensors[op.input_tensor_idx];
    const auto& out_tensor = model.tensors[op.output_tensor_idx];

    const size_t in_elements = static_cast<size_t>(instr->channels) * instr->input_h * instr->input_w;
    const size_t out_elements = static_cast<size_t>(instr->channels) * instr->output_h * instr->output_w;
    if (in_tensor.size_bytes < in_elements || out_tensor.size_bytes < out_elements) {
        return false;
    }

    const int8_t* in = neon_fb::srcPtr<const int8_t>(op, model, 0);
    int8_t* out = neon_fb::dstPtr<int8_t>(op, model, 0);
    if (!in || !out || !model.weight_buffer) {
        return false;
    }

    const size_t w_bytes = static_cast<size_t>(instr->channels) * instr->kernel_h * instr->kernel_w;
    const size_t b_bytes = static_cast<size_t>(instr->channels) * sizeof(int32_t);
    const size_t m_bytes = static_cast<size_t>(instr->channels) * sizeof(int32_t);

    if (instr->weight_offset + w_bytes > model.weight_buffer_size ||
        instr->bias_offset + b_bytes > model.weight_buffer_size ||
        instr->multiplier_offset + m_bytes > model.weight_buffer_size) {
        return false;
    }

    const uint8_t* wb = static_cast<const uint8_t*>(model.weight_buffer);
    const int8_t* weight = reinterpret_cast<const int8_t*>(wb + instr->weight_offset);
    const int32_t* bias = reinterpret_cast<const int32_t*>(wb + instr->bias_offset);
    const int32_t* mult = reinterpret_cast<const int32_t*>(wb + instr->multiplier_offset);
    const int32_t* shift_per_ch = nullptr;
    if (instr->rounding == 1 && instr->shift == 0 &&
        instr->multiplier_offset + 2 * m_bytes <= model.weight_buffer_size) {
        shift_per_ch = reinterpret_cast<const int32_t*>(wb + instr->multiplier_offset + m_bytes);
    }

    DWQView v{};
    v.in = in;
    v.out = out;
    v.weight = weight;
    v.bias = bias;
    v.mult = mult;
    v.shift_per_ch = shift_per_ch;
    v.channels = instr->channels;
    v.in_h = instr->input_h;
    v.in_w = instr->input_w;
    v.out_h = instr->output_h;
    v.out_w = instr->output_w;
    v.kh = instr->kernel_h;
    v.kw = instr->kernel_w;
    v.stride_h = instr->stride_h ? instr->stride_h : 1;
    v.stride_w = instr->stride_w ? instr->stride_w : 1;
    v.dilation_h = instr->dilation_h ? instr->dilation_h : 1;
    v.dilation_w = instr->dilation_w ? instr->dilation_w : 1;
    v.pad_top = instr->pad_top;
    v.pad_left = instr->pad_left;
    v.in_zp = instr->input_zero_point;
    v.out_zp = instr->output_zero_point;
    v.act_min = instr->act_min;
    v.act_max = instr->act_max;
    v.shift = instr->shift;
    v.layout = instr->layout;
    v.rounding = instr->rounding;

    for (uint32_t c = 0; c < v.channels; ++c) {
        for (uint32_t oy = 0; oy < v.out_h; ++oy) {
            for (uint32_t ox = 0; ox < v.out_w; ++ox) {
                int8_t val = dwq_point(v, c, oy, ox);
                if (v.layout == NEON_LAYOUT_NCHW) {
                    v.out[(static_cast<size_t>(c) * v.out_h + oy) * v.out_w + ox] = val;
                } else {
                    v.out[(static_cast<size_t>(oy) * v.out_w + ox) * v.channels + c] = val;
                }
            }
        }
    }

    return true;
}

NEON_REGISTER_CPU_FALLBACK(NEON_CPU_FALLBACK_DWCONV_Q, dwconvQFallback);
