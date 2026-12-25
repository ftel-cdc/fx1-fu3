#include "RuntimePreprocess.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"
#include "fx1_npu/fx1_npu_regs.h"

#include <stdint.h>

#ifndef FX1_NPU_VP_BASE
#define FX1_NPU_VP_BASE 0x13000000u
#endif

namespace {
constexpr uint32_t kRowBytes = RUNTIME_MODEL_INPUT_WIDTH * RUNTIME_MODEL_INPUT_CHANNELS;
constexpr uint32_t kPlaneBytes = RUNTIME_MODEL_INPUT_HEIGHT * RUNTIME_MODEL_INPUT_WIDTH;
constexpr uint32_t kInputBytes = RUNTIME_MODEL_INPUT_BYTES;
constexpr uint32_t kIspRegionBytes = RUNTIME_INPUT_ISP_BYTES;
constexpr uintptr_t kIspBase = RUNTIME_INPUT_ISP_BASE;
constexpr uintptr_t kIspPoolEnd = RUNTIME_INPUT_ISP_END_EXCLUSIVE;
constexpr uintptr_t kIspLimit = kIspBase + kIspRegionBytes;
constexpr uintptr_t kPreprocessBase = RUNTIME_INPUT_PREPROCESS_BASE;
constexpr uint32_t kPreprocessCapacityBytes = RUNTIME_INPUT_PREPROCESS_BYTES;

static_assert((kIspBase & 15u) == 0u, "ISP CH2 RGB pool base must be DMA aligned");
static_assert(kIspPoolEnd == kIspBase +
              RUNTIME_INPUT_ISP_SLOT_COUNT * RUNTIME_INPUT_ISP_SLOT_STRIDE,
              "ISP CH2 RGB pool end disagrees with slot layout");
static_assert(kIspPoolEnd <= kIspLimit, "4 CH2 RGB slots must fit in configured ISP input region");
static_assert(kIspLimit == kPreprocessBase,
              "ISP input region must end at the preprocessing tensor region");
static_assert(kPreprocessCapacityBytes == RUNTIME_INPUT_PREPROCESS_BYTES,
              "preprocessing region size disagrees with the FX1 memory map");
static_assert((RUNTIME_MODEL_INPUT_WIDTH & 3u) == 0u,
              "packed 32-bit deinterleave requires width divisible by 4");

bool checkedSourceSpan(const runtime_input_metadata_t *source, size_t *span_bytes)
{
    if (!source || !source->data || !span_bytes) return false;
    if (source->slot >= RUNTIME_INPUT_ISP_SLOT_COUNT ||
        source->shape[0] != RUNTIME_MODEL_INPUT_BATCH ||
        source->shape[1] != RUNTIME_MODEL_INPUT_HEIGHT ||
        source->shape[2] != RUNTIME_MODEL_INPUT_WIDTH ||
        source->shape[3] != RUNTIME_MODEL_INPUT_CHANNELS ||
        source->layout != RUNTIME_INPUT_NHWC ||
        source->dtype != RUNTIME_INPUT_UINT8 ||
        source->channel_order != RUNTIME_INPUT_RGB ||
        source->quant_scale != 1.0f || source->zero_point != 0 ||
        source->row_stride_bytes < kRowBytes)
        return false;

    const uintptr_t address = reinterpret_cast<uintptr_t>(source->data);
    const uintptr_t expected_slot_addr =
        kIspBase + static_cast<uintptr_t>(source->slot) * RUNTIME_INPUT_ISP_SLOT_STRIDE;
    if (address != expected_slot_addr || address < kIspBase ||
        address >= kIspPoolEnd || (address & 15u) != 0u)
        return false;

    const uint64_t rows_before_last = RUNTIME_MODEL_INPUT_HEIGHT - 1u;
    if (source->row_stride_bytes > (UINT64_MAX - kRowBytes) / rows_before_last)
        return false;
    const uint64_t span =
        static_cast<uint64_t>(source->row_stride_bytes) * rows_before_last + kRowBytes;
    if (span == 0 || span > source->data_bytes || span > source->buffer_bytes ||
        span > kIspPoolEnd - address)
        return false;
    *span_bytes = static_cast<size_t>(span);
    return true;
}

uint32_t probeNpuVpFeature(void)
{
    const uint32_t vp_id = fx1_read32(FX1_NPU_VP_BASE + FX1_NPU_BANK(FX1_NPU_VP_ID));
    if (vp_id != FX1_NPU_VP_ID_VALUE) return 0u;
    return fx1_read32(FX1_NPU_VP_BASE + FX1_NPU_BANK(FX1_NPU_VP_FEATURE));
}

void convertNhwcToNchwPacked32(const uint8_t *src, uint32_t row_stride_bytes,
                               uint8_t *dst, uint32_t xor_mask)
{
    constexpr uint32_t kWidthWords = RUNTIME_MODEL_INPUT_WIDTH / 4u;
    uint32_t *dst_r = reinterpret_cast<uint32_t *>(dst);
    uint32_t *dst_g = reinterpret_cast<uint32_t *>(dst + kPlaneBytes);
    uint32_t *dst_b = reinterpret_cast<uint32_t *>(dst + 2u * kPlaneBytes);

    for (uint32_t y = 0; y < RUNTIME_MODEL_INPUT_HEIGHT; ++y) {
        const uint32_t *src_w = reinterpret_cast<const uint32_t *>(
            src + static_cast<size_t>(y) * row_stride_bytes);
        uint32_t *row_r = dst_r + static_cast<size_t>(y) * kWidthWords;
        uint32_t *row_g = dst_g + static_cast<size_t>(y) * kWidthWords;
        uint32_t *row_b = dst_b + static_cast<size_t>(y) * kWidthWords;

        for (uint32_t xq = 0; xq < kWidthWords; ++xq) {
            /* 4 RGB888 pixels (12 bytes) = 3 little-endian 32-bit loads:
             *   w0 = [R0, G0, B0, R1]
             *   w1 = [G1, B1, R2, G2]
             *   w2 = [B2, R3, G3, B3] */
            const uint32_t w0 = src_w[3u * xq + 0u];
            const uint32_t w1 = src_w[3u * xq + 1u];
            const uint32_t w2 = src_w[3u * xq + 2u];

            const uint32_t r_word =
                (w0 & 0x000000FFu) |
                ((w0 >> 16) & 0x0000FF00u) |
                (w1 & 0x00FF0000u) |
                ((w2 << 16) & 0xFF000000u);
            const uint32_t g_word =
                ((w0 >> 8) & 0x000000FFu) |
                ((w1 << 8) & 0x0000FF00u) |
                ((w1 >> 8) & 0x00FF0000u) |
                ((w2 << 8) & 0xFF000000u);
            const uint32_t b_word =
                ((w0 >> 16) & 0x000000FFu) |
                (w1 & 0x0000FF00u) |
                ((w2 << 16) & 0x00FF0000u) |
                (w2 & 0xFF000000u);

            row_r[xq] = r_word ^ xor_mask;
            row_g[xq] = g_word ^ xor_mask;
            row_b[xq] = b_word ^ xor_mask;
        }
        if ((y & 63u) == 63u) runtime_input_service_poll();
    }
}

void convertNhwcToNchwScalar(const uint8_t *src, uint32_t row_stride_bytes,
                             uint8_t *dst, uint8_t xor_byte)
{
    uint8_t *dst_r = dst;
    uint8_t *dst_g = dst + kPlaneBytes;
    uint8_t *dst_b = dst + 2u * kPlaneBytes;

    for (uint32_t y = 0; y < RUNTIME_MODEL_INPUT_HEIGHT; ++y) {
        const uint8_t *src_row = src + static_cast<size_t>(y) * row_stride_bytes;
        const size_t row_off = static_cast<size_t>(y) * RUNTIME_MODEL_INPUT_WIDTH;
        for (uint32_t x = 0; x < RUNTIME_MODEL_INPUT_WIDTH; ++x) {
            dst_r[row_off + x] = src_row[3u * x + 0u] ^ xor_byte;
            dst_g[row_off + x] = src_row[3u * x + 1u] ^ xor_byte;
            dst_b[row_off + x] = src_row[3u * x + 2u] ^ xor_byte;
        }
        if ((y & 63u) == 63u) runtime_input_service_poll();
    }
}
} // namespace

extern "C" const char *runtime_preprocess_backend_name(runtime_preprocess_backend_t backend)
{
    switch (backend) {
    case RUNTIME_PREPROCESS_BACKEND_NPU_DMA: return "npu_dma";
    case RUNTIME_PREPROCESS_BACKEND_CPU_PACKED32: return "cpu_packed32";
    case RUNTIME_PREPROCESS_BACKEND_CPU_SCALAR: return "cpu_scalar";
    default: return "unknown";
    }
}

extern "C" int runtime_preprocess_isp_rgb888_to_nchw(const runtime_input_metadata_t *source,
                                                     runtime_model_input_encoding_t encoding,
                                                     void **model_input,
                                                     size_t *model_input_bytes,
                                                     size_t *source_span_bytes,
                                                     runtime_preprocess_report_t *report)
{
    if (!model_input || !model_input_bytes || !source_span_bytes) return -1;
    size_t source_span = 0;
    if (!checkedSourceSpan(source, &source_span)) return -2;

    if (encoding != RUNTIME_MODEL_INPUT_UINT8_RGB &&
        encoding != RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128)
        return -4;

    if (kPreprocessCapacityBytes < kInputBytes) return -3;
    void *workspace = reinterpret_cast<void *>(kPreprocessBase);

    const uintptr_t destination = reinterpret_cast<uintptr_t>(workspace);
    const uintptr_t source_address = reinterpret_cast<uintptr_t>(source->data);
    if ((destination & 63u) != 0u ||
        (destination < source_address + source_span && source_address < destination + kInputBytes))
        return -4;

    const uint32_t vp_feature = probeNpuVpFeature();
    const bool dma_tensor = (vp_feature & FX1_NPU_FEATURE_DMA_TENSOR) != 0u;

    /* SAURIA v4.7 on VP_FX1_V3.0 reports VP_FEATURE = 0x77 (DMA_TENSOR bit 3 = 0).
     * When future silicon enables DMA_TENSOR, NPU DMA transpose hooks in here;
     * otherwise execute word-packed 32-bit CPU deinterleave directly into 0x81800000. */
    const uint8_t *src = static_cast<const uint8_t *>(source->data);
    uint8_t *dst = static_cast<uint8_t *>(workspace);
    const bool int8_offset = (encoding == RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128);
    runtime_preprocess_backend_t used_backend = RUNTIME_PREPROCESS_BACKEND_CPU_SCALAR;

    (void)dma_tensor;
    if (((source_address | destination | source->row_stride_bytes) & 3u) == 0u) {
        convertNhwcToNchwPacked32(src, source->row_stride_bytes, dst,
                                  int8_offset ? 0x80808080u : 0u);
        used_backend = RUNTIME_PREPROCESS_BACKEND_CPU_PACKED32;
    } else {
        convertNhwcToNchwScalar(src, source->row_stride_bytes, dst,
                                int8_offset ? 0x80u : 0u);
        used_backend = RUNTIME_PREPROCESS_BACKEND_CPU_SCALAR;
    }

    fx1_dma_prepare(workspace, kInputBytes, FX1_DMA_TO_DEVICE);

    if (report) {
        report->backend = used_backend;
        report->npu_vp_feature = vp_feature;
        report->dma_tensor_supported = dma_tensor ? 1u : 0u;
        report->reserved[0] = 0u;
        report->reserved[1] = 0u;
        report->reserved[2] = 0u;
    }

    *model_input = workspace;
    *model_input_bytes = kInputBytes;
    *source_span_bytes = source_span;
    return 0;
}
