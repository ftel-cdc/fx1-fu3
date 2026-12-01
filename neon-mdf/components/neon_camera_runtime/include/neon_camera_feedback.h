#ifndef NEON_CAMERA_FEEDBACK_H
#define NEON_CAMERA_FEEDBACK_H
#include "neon_camera_runtime.h"
#include "neon_camera_jobs.h"
#include "isp/platform/fx1/fx1_isp_profile.h"
/* Board transport/evidence, never algorithm injection. All calls are bounded,
 * nonblocking owner calls. Successful I2C submission is acceptance only.
 * capture receives an evidence envelope initialized with frame/profile/context
 * identity and WB already attributed through the frame's profile serial;
 * return those WB values plus independently proven sensor exposure/analog gain. */
typedef struct {
    void *user;
    neon_camera_result_t (*capture)(void *,const neon_camera_frame_t *,neon_camera_capture_evidence_t *);
    neon_camera_result_t (*submit)(void *,uint64_t,const neon_camera_controls_t *,uint32_t *accepted);
    neon_camera_result_t (*observe)(void *,uint64_t *,neon_camera_control_frame_t *,neon_camera_controls_t *);
} neon_camera_feedback_port_t;
typedef struct {
    neon_camera_feedback_port_t port;
    fx1_isp_statistics_config_t statistics;
    neon_camera_control_history_t controls;
    neon_camera_controls_t startup_isp;
    uint32_t startup_gain;
    struct { uint64_t generation,serial;uint32_t context;neon_camera_controls_t value;neon_camera_iq_trace_t source; } isp_history[14];
    unsigned isp_cursor;
    neon_camera_compute_result_t pending;
    neon_camera_profile_lease_t staged;
    uint64_t last_capture_lease,control_serial;
    uint32_t next_profile_id,deadline,queued,unchanged,discarded,blocked,observed;
    neon_camera_result_t last_error;
    bool have_pending,have_staged,control_submitted;
} neon_camera_feedback_t;
/* Startup must precede creation of workers; caller supplies verified AE
 * measurement bounds, public package supplies AWB grid/strict clipping limits. */
neon_camera_result_t neon_camera_feedback_prepare(neon_camera_feedback_t *,neon_camera_pipeline_t *,
    const fx1_isp_statistics_config_t *,const neon_camera_feedback_port_t *,fx1_isp_profile_t *,uint32_t profile_id);
neon_camera_result_t neon_camera_feedback_turn(neon_camera_feedback_t *,neon_camera_session_t *,neon_camera_pipeline_t *,uint32_t now);
void neon_camera_feedback_cancel(neon_camera_feedback_t *,neon_camera_session_t *,neon_camera_pipeline_t *);
void neon_camera_feedback_baseline(neon_camera_feedback_t *,const neon_camera_session_t *);
#endif
