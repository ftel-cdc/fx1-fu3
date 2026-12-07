#ifndef ISP_FTEL_ISP_V1_H
#define ISP_FTEL_ISP_V1_H

#include "isp_hal.h"
#include "isp_iq_module.h"
#include "isp_profile.h"
#include "isp_pipeline.h"
#include "isp_stream.h"
#include "isp/ftel_isp_v1_regs.h"

#define ISP_FTEL_V1_DMA_SLOTS 4u

typedef struct {
    uint32_t width, height;
    uint32_t stride_y, stride_uv;
    uint32_t crop_x, crop_y, crop_width, crop_height;
    uint8_t resizer_mode; /* Fixed preset; 0 means crop/full-active bypass. */
    isp_pixel_format_t format;
} isp_ftel_v1_output_config_t;

typedef struct {
    isp_ftel_v1_output_config_t config;
    uint8_t owned_mask;
    void *cpu[ISP_FTEL_V1_DMA_SLOTS];
    size_t capacity[ISP_FTEL_V1_DMA_SLOTS];
    uint64_t token[ISP_FTEL_V1_DMA_SLOTS];
} isp_ftel_v1_output_channel_t;

typedef struct {
    uint32_t done_mask, frame_count;
    uint64_t tokens[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t ingress_frame[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t profile_id[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t sensor_tag[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t capture_ticks[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t sof_ticks[ISP_FTEL_V1_DMA_SLOTS];
    uint32_t eof_ticks[ISP_FTEL_V1_DMA_SLOTS];
} isp_ftel_v1_output_status_t;

typedef struct {
    uint32_t irq_status, common_irq_status, output_irq_status;
    uint32_t error_status;
    uint32_t input_done_mask;
    /* Compatibility projection of output[ISP_CH_PREVIEW]. */
    uint32_t output_done_mask;
    uint32_t input_frame_count, output_frame_count;
    uint64_t output_tokens[ISP_FTEL_V1_DMA_SLOTS];
    isp_ftel_v1_output_status_t output[ISP_OUTPUT_CHANNELS];
    uint32_t recovery_status, recovery_sequence;
} isp_ftel_v1_dma_status_t;

typedef struct {
    uint32_t sequence, status, count;
    struct { uint32_t ingress_frame, outcome; } aborted[4];
} isp_ftel_v1_recovery_report_t;

/* Single FTEL ISP v1 CSR/DMA backend. The board owns memory mapping and DMA
 * address translation. Pipeline payload views remain zero-copy into tuning.bin
 * and therefore that package storage must outlive this backend. All calls below
 * run in worker/setup context; the application serializes them with its SOF
 * worker. This backend targets the CSR memory-to-memory DMA topology. */
typedef struct {
    isp_hal_ops_t hal;
    uintptr_t csr_base;
    uint32_t dma_alignment_bytes;
    uint32_t timeout_us;
    isp_sensor_mode_t mode;
    isp_pipeline_block_set_t pipeline;
    isp_iq_module_state_t iq_module;
    isp_profile_manager_t profile_manager;
    isp_iq_module_output_t pending_iq;
    isp_controls_t pending_controls;
    isp_iq_trigger_context_t pending_triggers;
    uint64_t pending_frame_id;
    uint32_t pending_context_id;
    uint8_t automatic_iq;
    uint8_t auto_iq_requested;
    uint8_t iq_pending;
    isp_controls_t tuning_controls;
    isp_iq_trigger_context_t tuning_triggers;
    uint8_t tuning_context_valid;
    isp_ftel_v1_output_channel_t output[ISP_OUTPUT_CHANNELS];
    uint32_t output_enable_mask;
    uint32_t capabilities;
    uint32_t recovery_sequence;
    uint32_t input_stride;
    uint8_t input_owned_mask;
    uint8_t configured;
    uint8_t pipeline_loaded;
    uint8_t running;
    uint8_t ccm_default_profile;
    uint8_t ee_default_profile;
    void *input_cpu[ISP_FTEL_V1_DMA_SLOTS];
    size_t input_capacity[ISP_FTEL_V1_DMA_SLOTS];
} isp_ftel_v1_t;

/* Verify COMMON_VER_ID/DATE and TUNE_ID/REV against the checked-in CSR map.
 * dma_alignment_bytes is supplied by the SoC integration contract; it must be
 * a power of two. */
isp_status_t isp_ftel_v1_init(isp_ftel_v1_t *backend,
                              const isp_hal_ops_t *hal, uintptr_t csr_base,
                              uint32_t dma_alignment_bytes,
                              uint32_t timeout_us);
isp_status_t isp_ftel_v1_bind_engine(isp_ftel_v1_t *backend,
                                     isp_engine_hw_ops_t *engine);

/* Stopped and drained legacy baseline only. This does not acknowledge a frame
 * request. Live legacy IQ changes return EBUSY; use automatic IQ for updates. */
isp_status_t isp_ftel_v1_set_manual_iq(isp_ftel_v1_t *backend,
    const isp_frame_request_t *request);

/* Stopped/idle setup, after geometry/statistics configuration. Queue the
 * baseline profile for NEXT_FRAME, then use engine.stage_request for exact
 * ingress-frame updates. Buffers may be armed while DMA is still disabled.
 * configure_baseline() requests this path at start automatically;
 * set_manual_iq() retains legacy operation.
 * All calls share the serialized ISP worker with the profile manager. */
isp_status_t isp_ftel_v1_enable_auto_iq(isp_ftel_v1_t *backend);
/* ISP_OK confirms ISP profile activation only. The board must separately
 * confirm sensor controls before emitting CONTROLS_APPLIED to the runtime.
 * Returned frame is the original 64-bit ingress target (the startup baseline
 * uses hardware NEXT_FRAME), context is the hardware profile ID/request context.
 * EAGAIN means pending; output arguments are unchanged on failure. */
isp_status_t isp_ftel_v1_poll_iq(isp_ftel_v1_t *backend,
    uint64_t *frame_id, uint32_t *context_id);
isp_status_t isp_ftel_v1_cancel_iq(isp_ftel_v1_t *backend, uint64_t frame_id);

/* Queue a complete native RAW10/12 right-aligned, zero-extended 16-bit Bayer frame for IDMA. CSI-2 capture must
 * have completed before this call. Do not pre-shift RAW10: COMMON_INPUT_FORMAT
 * normalizes it to RAW12 once. If the ISP is already running, the first
 * queued RAW frame enables IDMA; otherwise it is enabled by engine.start(). */
isp_status_t isp_ftel_v1_queue_input(isp_ftel_v1_t *backend, uint32_t slot,
                                     const isp_frame_buffer_t *buffer);
/* Optional CSI timestamp in the same 32-bit core-clock domain as ODMA
 * SOF/EOF counters. queue_input() uses zero when capture time is unavailable. */
isp_status_t isp_ftel_v1_queue_input_at(isp_ftel_v1_t *backend, uint32_t slot,
    const isp_frame_buffer_t *buffer, uint32_t capture_ticks);
/* Stopped/drained only, before queueing buffers. Enabled channels share lossless
 * backpressure: each must have buffers before start. CH2 is packed RGB888. */
isp_status_t isp_ftel_v1_configure_output(isp_ftel_v1_t *backend,
    isp_channel_t channel, const isp_ftel_v1_output_config_t *config);
isp_status_t isp_ftel_v1_set_outputs(isp_ftel_v1_t *backend, uint32_t enable_mask);
isp_status_t isp_ftel_v1_queue_output_channel(isp_ftel_v1_t *backend,
    isp_channel_t channel, uint32_t slot, uint64_t token,
    const isp_frame_buffer_t *buffer);

/* Queue an NV12 output buffer for ODMA. The runtime buffer id is the hardware
 * slot, so this target supports ids 0..3 and one shared line stride. */
isp_status_t isp_ftel_v1_queue_output(isp_ftel_v1_t *backend, uint32_t slot,
                                      uint64_t token,
                                      const isp_frame_buffer_t *buffer);
/* Copy recovery records only while idle, verifying the sequence around reads.
 * EAGAIN means hardware is changing the report; no records are acknowledged.
 * Read before stop/recovery commands, which replace the hardware abort report. */
isp_status_t isp_ftel_v1_read_recovery(isp_ftel_v1_t *backend,
    isp_ftel_v1_recovery_report_t *report);
/* Worker-context snapshot. Captured DMA/output IRQs are acknowledged before
 * draining completions; DONE is acknowledged after metadata copy.
 * Common IRQ and sticky errors remain for explicit handling.
 * A changed recovery generation returns EIO; stop reconciles uncertain buffers.
 * Flow-control flags alone do not turn a successful completion into failure. */
isp_status_t isp_ftel_v1_take_dma_status(isp_ftel_v1_t *backend,
                                         isp_ftel_v1_dma_status_t *status);

#endif
