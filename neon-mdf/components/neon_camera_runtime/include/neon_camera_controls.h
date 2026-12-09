#ifndef NEON_CAMERA_CONTROLS_H
#define NEON_CAMERA_CONTROLS_H
#include <stdint.h>
#include "isp/neon_isp_session.h"
/* Exposure/analog-gain validity requires sensor evidence. WB/ISP DG validity
 * comes from the frame's confirmed profile identity. Replay AE stays proposed. */
#define NEON_CAMERA_CONTROL_EXPOSURE 1u
#define NEON_CAMERA_CONTROL_ANALOGUE_GAIN 2u
#define NEON_CAMERA_CONTROL_DIGITAL_GAIN 4u
#define NEON_CAMERA_CONTROL_WB_RED 8u
#define NEON_CAMERA_CONTROL_WB_BLUE 16u
#define NEON_CAMERA_CONTROL_ALL 31u
typedef struct {
    /* digital_gain_q8 is the ISP DG here. Sensor digital gain is outside the
     * delivered 3A ABI and must be fixed/qualified in the sensor mode contract. */
    uint32_t valid, exposure_lines, analogue_gain_q8, digital_gain_q8;
    uint32_t wb_red_q8, wb_blue_q8;
} neon_camera_controls_t;
/* Captured source sequence is distinct from ISP ingress numbering. A driver
 * observation, not a guessed frame latency or successful I2C call, establishes
 * effective controls. Tracking is fixed storage and serialized by the owner. */
#define NEON_CAMERA_CONTROL_RECORDS 8u
typedef struct {
    uint64_t generation, source_sequence;
    uint32_t recovery_epoch, ingress_frame;
    bool ingress_valid;
} neon_camera_control_frame_t;
typedef struct {
    uint64_t serial;
    neon_camera_control_frame_t measured, effective_frame;
    neon_camera_controls_t proposed, effective;
    uint32_t accepted, rejected, observed;
    /* Per-field proof can arrive on different source frames. effective above
     * includes only values observed for effective_frame, never a mixed frame. */
    neon_camera_control_frame_t field_frame[5];
    uint32_t field_value[5];
    int32_t driver_error;
    bool live, acceptance_recorded, effective_observed;
} neon_camera_control_record_t;
typedef struct {
    uint64_t serial;
    neon_camera_control_record_t records[NEON_CAMERA_CONTROL_RECORDS];
} neon_camera_control_history_t;
neon_camera_result_t neon_camera_control_propose(neon_camera_control_history_t *, const neon_camera_control_frame_t *, const neon_camera_controls_t *, uint64_t *serial);
neon_camera_result_t neon_camera_control_accept(neon_camera_control_history_t *, uint64_t serial, uint32_t accepted_mask, int32_t driver_error);
neon_camera_result_t neon_camera_control_observe(neon_camera_control_history_t *, uint64_t serial, const neon_camera_control_frame_t *, const neon_camera_controls_t *);
neon_camera_result_t neon_camera_control_get(const neon_camera_control_history_t *, uint64_t serial, neon_camera_control_record_t *);
/* Accepted but unobserved commands cannot be silently forgotten. */
neon_camera_result_t neon_camera_control_release(neon_camera_control_history_t *, uint64_t serial);
#endif
