#ifndef RUNTIME_PREPROCESS_H
#define RUNTIME_PREPROCESS_H

#include <stddef.h>
#include <stdint.h>
#include "RuntimeInputProvider.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RUNTIME_MODEL_INPUT_BATCH 1u
#define RUNTIME_MODEL_INPUT_HEIGHT RUNTIME_INPUT_FRAME_HEIGHT
#define RUNTIME_MODEL_INPUT_WIDTH RUNTIME_INPUT_FRAME_WIDTH
#define RUNTIME_MODEL_INPUT_CHANNELS RUNTIME_INPUT_FRAME_CHANNELS
#define RUNTIME_MODEL_INPUT_BYTES \
    (RUNTIME_MODEL_INPUT_BATCH * RUNTIME_MODEL_INPUT_HEIGHT * \
     RUNTIME_MODEL_INPUT_WIDTH * RUNTIME_MODEL_INPUT_CHANNELS)

typedef enum {
    RUNTIME_MODEL_INPUT_UINT8_RGB = 0,
    RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128 = 1,
} runtime_model_input_encoding_t;

typedef enum {
    RUNTIME_PREPROCESS_BACKEND_NPU_DMA = 1,
    RUNTIME_PREPROCESS_BACKEND_CPU_PACKED32 = 2,
    RUNTIME_PREPROCESS_BACKEND_CPU_SCALAR = 3,
} runtime_preprocess_backend_t;

typedef struct {
    runtime_preprocess_backend_t backend;
    uint32_t npu_vp_feature;
    uint8_t dma_tensor_supported;
    uint8_t reserved[3];
} runtime_preprocess_report_t;

const char *runtime_preprocess_backend_name(runtime_preprocess_backend_t backend);

/* Convert ISP CH2 RGB888 [1,640,640,3] NHWC from 0x81000000..0x814AFFFF into
 * model input [1,3,640,640] NCHW at 0x81800000..0x8192BFFF (inside
 * 0x81800000..0x81FFFFFF). Probes NPU VP_FEATURE.DMA_TENSOR; when unavailable
 * on VP_FX1_V3.0, executes a 32-bit word-packed CPU deinterleave + optional
 * INT8 (-128) XOR transform. The caller must keep the source slot leased while
 * this function reads it; after successful return, graph inference uses only
 * the separate model-input tensor and the source slot may be released. The
 * caller should service the ISP owner periodically during long preprocessing. */
int runtime_preprocess_isp_rgb888_to_nchw(const runtime_input_metadata_t *source,
                                          runtime_model_input_encoding_t encoding,
                                          void **model_input,
                                          size_t *model_input_bytes,
                                          size_t *source_span_bytes,
                                          runtime_preprocess_report_t *report);

#ifdef __cplusplus
}
#endif

#endif
