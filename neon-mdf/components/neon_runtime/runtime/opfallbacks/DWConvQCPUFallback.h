#pragma once

// ============================================================
// NEON STUDIO — QUANTIZED DEPTHWISE CONV2D CPU FALLBACK
//
// Portable scalar reference for NEON_CPU_FALLBACK_DWCONV_Q.
// Registered with fallback_id == NEON_CPU_FALLBACK_DWCONV_Q.
// ============================================================

#include "../loader/NPUModel.h"
#include <cstdint>
#include <cstddef>

#ifdef __cplusplus
extern "C++" {

struct DWQView {
    const int8_t* in;
    int8_t* out;
    const int8_t* weight;
    const int32_t* bias;
    const int32_t* mult;
    const int32_t* shift_per_ch;
    uint32_t channels;
    uint32_t in_h, in_w;
    uint32_t out_h, out_w;
    uint16_t kh, kw;
    uint16_t stride_h, stride_w;
    uint16_t dilation_h, dilation_w;
    uint16_t pad_top, pad_left;
    int32_t in_zp;
    int32_t out_zp;
    int32_t act_min, act_max;
    int32_t shift;
    uint8_t layout;    // NEON_LAYOUT_NCHW or NEON_LAYOUT_NHWC
    uint8_t rounding;  // 0 = HasNpuTop, 1 = TFLite
};

bool dwconvQFallback(const RuntimeOp& op, const NPUModel& model);

} // extern "C++"
#endif
