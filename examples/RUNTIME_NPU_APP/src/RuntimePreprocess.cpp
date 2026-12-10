#include "RuntimePreprocess.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"

#include <stdint.h>

namespace {
constexpr uint32_t kRowBytes = RUNTIME_MODEL_INPUT_WIDTH * RUNTIME_MODEL_INPUT_CHANNELS;
constexpr uint32_t kPlaneBytes = RUNTIME_MODEL_INPUT_HEIGHT * RUNTIME_MODEL_INPUT_WIDTH;
constexpr uint32_t kInputBytes = RUNTIME_MODEL_INPUT_BYTES;
constexpr uint32_t kDmaRegionBytes = FX1_CDC_RAW_IN0_SIZE / 2u;
constexpr uintptr_t kDmaBase = FX1_CDC_RAW_IN0_BASE;
constexpr uintptr_t kDmaLimit = kDmaBase + kDmaRegionBytes;
constexpr uintptr_t kPreprocessBase = kDmaLimit;
constexpr uint32_t kPreprocessCapacityBytes = FX1_CDC_RAW_IN0_SIZE - kDmaRegionBytes;

bool checkedSourceSpan(const runtime_input_metadata_t *source, size_t *span_bytes)
{
    if (!source || !source->data || !span_bytes) return false;
    if (source->shape[0] != RUNTIME_MODEL_INPUT_BATCH ||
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
    if (address < kDmaBase || address >= kDmaLimit || (address & 15u)) return false;
    const uint64_t rows_before_last = RUNTIME_MODEL_INPUT_HEIGHT - 1u;
    if (source->row_stride_bytes >
        (UINT64_MAX - kRowBytes) / rows_before_last)
        return false;
    const uint64_t span = static_cast<uint64_t>(source->row_stride_bytes) * rows_before_last + kRowBytes;
    if (span == 0 || span > source->data_bytes || span > source->buffer_bytes ||
        span > kDmaLimit - address)
        return false;
    *span_bytes = static_cast<size_t>(span);
    return true;
}
} // namespace

extern "C" int runtime_preprocess_isp_rgb888_to_nchw(const runtime_input_metadata_t *source,
                                                      runtime_model_input_encoding_t encoding,
                                                      void **model_input,
                                                      size_t *model_input_bytes,
                                                      size_t *source_span_bytes)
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
    if ((destination & 63u) != 0 ||
        (destination < source_address + source_span && source_address < destination + kInputBytes))
        return -4;

    const uint8_t *src = static_cast<const uint8_t *>(source->data);
    uint8_t *dst = static_cast<uint8_t *>(workspace);
    for (uint32_t y = 0; y < RUNTIME_MODEL_INPUT_HEIGHT; ++y) {
        const uint8_t *src_row = src + static_cast<size_t>(y) * source->row_stride_bytes;
        for (uint32_t x = 0; x < RUNTIME_MODEL_INPUT_WIDTH; ++x) {
            for (uint32_t c = 0; c < RUNTIME_MODEL_INPUT_CHANNELS; ++c) {
                const uint8_t pixel = src_row[x * RUNTIME_MODEL_INPUT_CHANNELS + c];
                const size_t dst_index = static_cast<size_t>(c) * kPlaneBytes +
                                         static_cast<size_t>(y) * RUNTIME_MODEL_INPUT_WIDTH + x;
                dst[dst_index] = encoding == RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128
                    ? static_cast<uint8_t>(static_cast<int16_t>(pixel) - 128)
                    : pixel;
            }
        }
    }

    fx1_dma_prepare(workspace, kInputBytes, FX1_DMA_TO_DEVICE);
    *model_input = workspace;
    *model_input_bytes = kInputBytes;
    *source_span_bytes = source_span;
    return 0;
}
