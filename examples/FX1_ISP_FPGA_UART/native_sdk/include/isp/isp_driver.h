#ifndef ISP_DRIVER_H
#define ISP_DRIVER_H

#include "isp_bin.h"
#include "isp_iq_interpolation.h"

typedef struct {
    uint64_t target_frame_id;
    /* Tag programmed into AEC/AWB/AF context registers for this frame. */
    uint32_t context_id;
    isp_mode_t mode;
    uint32_t profile_id;
    isp_controls_t controls;
    isp_static_cfg_t iq;
    /* Lux/CCT/gain context for the target-frame IQ request. CCT may be the
     * startup seed or last valid estimator output while new data is missing.
     * Gain matches normalized controls for the target frame; Lux/CCT originate
     * from the tagged source statistics frame.
     * This is copied synchronously by queue_frame. */
    isp_iq_trigger_context_t iq_triggers;
    /* Immutable package blocks; buffers must remain alive through queue_frame. */
    const isp_pipeline_block_set_t *pipeline;
} isp_frame_request_t;

/* Implemented by the SoC/sensor backend. Calls run in worker context.
 * queue_frame success means accepted for the target frame, not yet applied.
 * Backend must coordinate sensor/ISP timing or reject an unsupported request.
 * It must consume/copy the request before returning (no retained stack pointer).
 * A failed queue_frame must cancel its staged work; start must unwind on failure.
 * When used with isp_runtime, emit CONTROLS_APPLIED only after proving the whole
 * request effective, including lens settling if focus_valid is set. */
typedef struct {
    void *user;
    isp_status_t (*init)(void *user, const isp_sensor_mode_t *mode,
                         const isp_static_cfg_t *initial_iq);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
    isp_status_t (*queue_frame)(void *user, const isp_frame_request_t *request);
    /* Optional pure sensor quantization, called before init and before IQ/history.
     * No I/O. May change exposure_lines/analog_gain_q8 only; must be idempotent.
     * Zero-initialize ops when unused. Appended field changes the source ABI. */
    isp_status_t (*normalize_controls)(void *user, isp_controls_t *controls);
    /* Required for tuning schemas carrying normalized pipeline blocks.
     * Load/copy the complete block set before start; a board backend translates
     * it to its own CSR/LUT writes. */
    isp_status_t (*configure_pipeline)(void *user,
                                      const isp_pipeline_block_set_t *blocks);
    /* Optional hardware statistics configuration from the decoded 3A sections.
     * Called after configure_pipeline and before start; zero when unsupported. */
    isp_status_t (*configure_statistics)(void *user, const isp_tuning_t *tuning);
    /* Optional stopped-device baseline from the existing 3A startup controls.
     * Called before configure_pipeline, so all blocks can select the same gain/CCT. */
    isp_status_t (*configure_baseline)(void *user, const isp_frame_request_t *baseline);
} isp_driver_ops_t;

#endif
