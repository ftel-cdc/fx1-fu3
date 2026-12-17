#ifndef RUNTIME_INPUT_PROVIDER_H
#define RUNTIME_INPUT_PROVIDER_H

#include <stddef.h>
#include <stdint.h>
#include "FreeRTOS.h"
#include "isp/platform/fx1/fx1_isp_backend.h"

#define RUNTIME_INPUT_FRAME_WIDTH          FX1_ISP_CH2_RGB_WIDTH
#define RUNTIME_INPUT_FRAME_HEIGHT         FX1_ISP_CH2_RGB_HEIGHT
#define RUNTIME_INPUT_FRAME_CHANNELS       3u
#define RUNTIME_INPUT_RGB_FRAME_BYTES      FX1_ISP_CH2_RGB_SLOT_BYTES
#ifndef RUNTIME_INPUT_ISP_BASE
#define RUNTIME_INPUT_ISP_BASE             FX1_ISP_CH2_RGB_BASE
#endif
#define RUNTIME_INPUT_ISP_SLOT_COUNT       FX1_ISP_CH2_RGB_SLOT_COUNT
#define RUNTIME_INPUT_ISP_SLOT_BYTES       FX1_ISP_CH2_RGB_SLOT_BYTES
#define RUNTIME_INPUT_ISP_SLOT_STRIDE      FX1_ISP_CH2_RGB_SLOT_STRIDE
#define RUNTIME_INPUT_ISP_END_EXCLUSIVE    FX1_ISP_CH2_RGB_END_EXCLUSIVE
#ifndef RUNTIME_INPUT_ISP_BYTES
#define RUNTIME_INPUT_ISP_BYTES            0x00800000u
#endif
#ifndef RUNTIME_INPUT_PREPROCESS_BASE
#define RUNTIME_INPUT_PREPROCESS_BASE      (RUNTIME_INPUT_ISP_BASE + RUNTIME_INPUT_ISP_BYTES)
#endif
#ifndef RUNTIME_INPUT_PREPROCESS_BYTES
#define RUNTIME_INPUT_PREPROCESS_BYTES     0x00800000u
#endif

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
    void *data;                    /* One of 0x81000000, 0x8112C000, 0x81258000, 0x81384000 */
    uint32_t slot;                 /* CH2 ODMA slot index 0..3 */
    uint32_t frame_id;             /* ISP ingress frame ID from TUNE_CH2_BUF0_FRAME + 4*slot */
    uint32_t profile_id;           /* ISP profile ID from TUNE_CH2_BUF0_PROFILE + 4*slot */
    uint32_t frame_tag;            /* CH2_ODMA_BUF_TAG for this completed frame */
    uint32_t output_sof;           /* CH2 ODMA SOF timestamp CSR */
    uint32_t output_eof;           /* CH2 ODMA EOF timestamp CSR */
    uint32_t identity_valid;       /* NEON_ISP_ID_* validity mask */
    uint32_t ch2_done_mask;        /* CH2_ODMA_BUF_DONE snapshot right after lock */
    uint32_t ch2_free_mask;        /* CH2_ODMA_BUF_FREE snapshot right after lock */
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
    RUNTIME_INPUT_STOPPED = 5,
} runtime_input_status_t;

/* Owner-task command codes serviced exclusively by runtime_isp_producer_task. */
typedef enum {
    RUNTIME_INPUT_CMD_NONE = 0,
    RUNTIME_INPUT_CMD_ACQUIRE_LATEST = 1,
    RUNTIME_INPUT_CMD_RELEASE = 2,
    RUNTIME_INPUT_CMD_STOP = 3,
} runtime_input_owner_cmd_t;

/* Consumer API (called from NPU inference task):
 * - acquire_latest: selects newest completed CH2 RGB888 frame by ISP frame ID,
 *   immediately unlocks stale older slots via CH2_ODMA_BUF_FREE, and keeps ONLY
 *   the returned slot locked (CH2_ODMA_BUF_FREE bit = 0) until release().
 * - release: immediately unlocks the currently held CH2 slot (DONE W1C ->
 *   readback -> cache prepare -> CH2_ODMA_BUF_FREE W1S). Call after
 *   preprocessing has finished reading the source RGB frame; graph inference
 *   reads the separate model-input tensor in the preprocessing workspace.
 * - request_producer_stop: cleanly drains and stops MIPI CSI-2 + ISP. */
runtime_input_status_t runtime_input_acquire_latest(TickType_t wait_ticks,
                                                    runtime_input_metadata_t *metadata);
runtime_input_status_t runtime_input_release(void);
runtime_input_status_t runtime_input_request_producer_stop(void);

/* Cooperative service hint for long-running consumer work. In task context,
 * not inside an ISR or critical section, it only notifies the ISP owner task;
 * it never polls or touches ISP MMIO from the caller's task. */
void runtime_input_service_poll(void);

/* Owner-side bridge used exclusively by runtime_isp_producer_task. */
void runtime_input_owner_register(void);
runtime_input_owner_cmd_t runtime_input_owner_poll_cmd(void);
void runtime_input_owner_complete_acquire(runtime_input_status_t status,
                                          const runtime_input_metadata_t *metadata);
void runtime_input_owner_complete_simple(runtime_input_status_t status);

#ifdef __cplusplus
}
#endif

#endif
