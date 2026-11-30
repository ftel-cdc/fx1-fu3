#ifndef RUNTIME_PREPROCESS_H
#define RUNTIME_PREPROCESS_H

#include <stddef.h>
#include "RuntimeInputProvider.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RUNTIME_MODEL_INPUT_BATCH 1u
#define RUNTIME_MODEL_INPUT_HEIGHT 640u
#define RUNTIME_MODEL_INPUT_WIDTH 640u
#define RUNTIME_MODEL_INPUT_CHANNELS 3u
#define RUNTIME_MODEL_INPUT_BYTES \
    (RUNTIME_MODEL_INPUT_BATCH * RUNTIME_MODEL_INPUT_HEIGHT * \
     RUNTIME_MODEL_INPUT_WIDTH * RUNTIME_MODEL_INPUT_CHANNELS)

typedef enum {
    RUNTIME_MODEL_INPUT_UINT8_RGB = 0,
    RUNTIME_MODEL_INPUT_INT8_RGB_OFFSET_128 = 1,
} runtime_model_input_encoding_t;

/* Convert ISP RGB888 [1,640,640,3] NHWC into the fixed model input
 * [1,3,640,640] NCHW. UINT8 values are copied as-is; the INT8 pixel-128
 * transform is applied only when declared by the model .nsm. Row padding is
 * removed. Output uses separate RAW_IN0 staging; ISP source remains intact. */
int runtime_preprocess_isp_rgb888_to_nchw(const runtime_input_metadata_t *source,
                                          runtime_model_input_encoding_t encoding,
                                          void **model_input,
                                          size_t *model_input_bytes,
                                          size_t *source_span_bytes);

#ifdef __cplusplus
}
#endif

#endif
