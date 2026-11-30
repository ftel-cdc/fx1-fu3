#ifndef RUNTIME_INPUT_PROVIDER_H
#define RUNTIME_INPUT_PROVIDER_H

#include <stddef.h>
#include <stdint.h>
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    RUNTIME_INPUT_UINT8 = 1,
    RUNTIME_INPUT_INT8 = 2,
} runtime_input_dtype_t;

typedef enum {
    RUNTIME_INPUT_NHWC = 1,
    RUNTIME_INPUT_NCHW = 2,
} runtime_input_layout_t;

typedef enum {
    RUNTIME_INPUT_RGB = 1,
    RUNTIME_INPUT_BGR = 2,
} runtime_input_channel_order_t;

typedef struct {
    void *data;
    uint32_t buffer_bytes;
    uint32_t data_bytes;
    uint32_t shape[4];             /* N, H, W, C */
    uint32_t row_stride_bytes;
    runtime_input_dtype_t dtype;
    runtime_input_layout_t layout;
    runtime_input_channel_order_t channel_order;
    float quant_scale;
    int32_t zero_point;
} runtime_input_metadata_t;

typedef enum {
    RUNTIME_INPUT_OK = 0,
    RUNTIME_INPUT_BUSY = 1,
    RUNTIME_INPUT_TIMEOUT = 2,
    RUNTIME_INPUT_BAD_STATE = 3,
    RUNTIME_INPUT_BAD_ARGUMENT = 4,
} runtime_input_status_t;

/* Producer task reserves CDC_RAW_IN0 before submitting ISP/VPU DMA work. */
runtime_input_status_t runtime_input_begin_write(TickType_t wait_ticks,
                                                 void **buffer,
                                                 uint32_t *capacity_bytes);
/* Preprocessing output lives in a reserved CDC_RAW_IN0 window separate from
 * the ISP's RGB ring buffers. It remains owned by the runtime for one run. */
runtime_input_status_t runtime_input_get_preprocess_buffer(void **buffer,
                                                            uint32_t *capacity_bytes);
/* Give the reservation back if the producer cannot submit/finish its frame. */
runtime_input_status_t runtime_input_cancel_write(void);
/* Call from task context after DMA completion; metadata is copied into the mailbox. */
runtime_input_status_t runtime_input_publish_ready(const runtime_input_metadata_t *metadata);
/* VP replay adapter: publish the RGB888 frame loaded into CDC_RAW_IN0. */
runtime_input_status_t runtime_input_publish_preloaded_rgb888_frame(void);
/* Runtime blocks until the producer publishes a completed frame, then holds its lease. */
runtime_input_status_t runtime_input_wait_ready(TickType_t wait_ticks,
                                                runtime_input_metadata_t *metadata);
/* Runtime calls this only after graph execution has stopped reading the input. */
runtime_input_status_t runtime_input_release(void);

#ifdef __cplusplus
}
#endif

#endif
