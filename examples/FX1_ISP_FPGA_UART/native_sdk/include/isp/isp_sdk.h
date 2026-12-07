#ifndef ISP_SDK_H
#define ISP_SDK_H

#include "isp_driver.h"
#include "isp_bin.h"
#include "isp_3a.h"

typedef enum { ISP_SDK_CLOSED, ISP_SDK_READY, ISP_SDK_STREAMING,
               ISP_SDK_FAULT } isp_sdk_state_t;

/* Caller owns storage. No allocation and no global state.
 * Driver init/start/stop errors enter FAULT; validation errors before init do
 * not touch hardware. Standalone callers must quiesce/shutdown their backend
 * before reinitializing. Camera integrations should use isp_runtime for this
 * lifecycle and for confirmed frame controls and buffer ownership. */
typedef struct {
    isp_driver_ops_t driver;
    isp_3a_ops_t algorithm;
    isp_package_t package;
    isp_controls_t controls;
    isp_aec_state_t aec_state;
    isp_awb_state_t awb_state;
    uint32_t awb_cct_kelvin; /* Startup seed, then last valid estimator output. */
    uint8_t awb_cct_is_initial;
    uint64_t last_frame_id;
    uint32_t control_latency_frames;
    isp_sdk_state_t state;
    /* Current compiler/runtime enable Linear only. */
    isp_mode_t mode;
    uint32_t profile_id;
    uint8_t have_frame;
} isp_sdk_t;

isp_status_t isp_sdk_init(isp_sdk_t *sdk, const isp_driver_ops_t *driver,
                          const isp_package_t *package, uint32_t actual_hw_id);
isp_status_t isp_sdk_start(isp_sdk_t *sdk);
/* READY only, pure quantization/validation. Runtime applies this baseline through
 * stream.prepare before start. Standalone SDK users must implement that hardware
 * preparation themselves; this setter performs no register writes. */
isp_status_t isp_sdk_set_initial_controls(isp_sdk_t *sdk, const isp_controls_t *controls);
/* Current startup gain/CCT context, before streaming; source IDs are zero.
 * Board integrations can use this to select the first frame's typed IQ. */
isp_status_t isp_sdk_initial_iq_triggers(const isp_sdk_t *sdk,
                                        isp_iq_trigger_context_t *triggers);
isp_status_t isp_sdk_set_3a(isp_sdk_t *sdk, const isp_3a_ops_t *algorithm);
isp_status_t isp_sdk_on_stats(isp_sdk_t *sdk, const isp_stats_t *stats);
/* Runtime supplies controls confirmed effective for this statistics frame.
 * sdk->controls remains the last successfully queued request, not HW feedback. */
isp_status_t isp_sdk_on_stats_with_controls(isp_sdk_t *sdk, const isp_stats_t *stats,
                                           const isp_controls_t *effective);
/* Runtime variant that also returns optional values supplied by a v3 3A
 * callback. The output is zeroed when the callback does not report them. */
isp_status_t isp_sdk_on_stats_with_controls_debug(
    isp_sdk_t *sdk, const isp_stats_t *stats, const isp_controls_t *effective,
    isp_3a_debug_result_t *debug_result);
isp_status_t isp_sdk_stop(isp_sdk_t *sdk);

#endif
