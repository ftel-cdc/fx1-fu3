#ifndef NEON_CAMERA_FRAME_H
#define NEON_CAMERA_FRAME_H
#include "isp/neon_isp_session.h"
#include "neon_camera_controls.h"
#include "neon_camera_profiles.h"
typedef struct {
    uint64_t source_sequence;
    uint32_t measured_frame,measured_profile,algorithm_flags,exposure_lines,gain_q8,cct_kelvin;
    int32_t lux_index_q16_16;
    bool measured_valid; /* false for authored startup, not a measured trigger */
} neon_camera_iq_trace_t;
typedef struct {
    uint64_t generation, lease, request_serial;
    uint8_t slot, input_slot;
    neon_isp_frame_identity_t identity;
    neon_isp_rgb_output_t rgb;
    neon_camera_controls_t effective, proposed;
    neon_camera_iq_trace_t iq_source;
    uint64_t profile_serial; /* Identity only; not a retained payload lease. */
    uint32_t requested_target, observed_applied_frame, recovery_sequence;
    bool requested_target_valid, observed_applied_valid, recovery_sequence_valid;
    bool replay;
} neon_camera_frame_t;
/* Arithmetic modulo 2^32. This span measures output processing, not capture latency. */
static inline uint32_t neon_camera_timestamp_span(uint32_t sof, uint32_t eof)
{ return eof - sof; }
#endif
