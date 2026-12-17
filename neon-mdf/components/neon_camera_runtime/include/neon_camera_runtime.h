#ifndef NEON_CAMERA_RUNTIME_H
#define NEON_CAMERA_RUNTIME_H
#include "neon_camera_frame.h"
#include "neon_camera_profiles.h"
#include "neon_camera_status.h"
#define NEON_CAMERA_HISTORY_SIZE 8u
#define NEON_CAMERA_REQUESTS 8u
#define NEON_CAMERA_SESSION_INITIALIZER {0}

typedef struct {
    void *device;
    const neon_isp_session_backend_t *backend;
    neon_isp_session_config_t stream;
    neon_isp_session_profile_t baseline;
} neon_camera_session_config_t;

typedef struct {
    uint64_t generation, serial;
    neon_isp_session_input_t input;
    neon_camera_result_t result;
    neon_isp_frame_identity_t identity; /* valid only to the extent reported */
} neon_camera_request_result_t;
/* ARMED reserves the output for the backend; acceptance is distinct from
 * the backend actually writing FREE or hardware claiming the slot. */
typedef enum {
    NEON_CAMERA_BUFFER_FREE, NEON_CAMERA_BUFFER_ARMED, NEON_CAMERA_BUFFER_READY, NEON_CAMERA_BUFFER_CONSUMER
} neon_camera_buffer_state_t;
/* Caller-owned, fixed storage. Treat fields as private; never copy a live session.
 * Initialize storage with INITIALIZER once. Reconfigure through init only after
 * CONFIGURED/unclaimed, preserving monotonic generation and lease counters.
 * All APIs, including lease return, must run in the serialized owner context.
 * Other tasks queue commands/returns to that owner through the optional camera
 * FreeRTOS service. Core itself has no RTOS or register access.
 */
typedef struct {
    neon_camera_status_t status;
    neon_camera_session_config_t config;
    neon_camera_buffer_state_t buffers[NEON_ISP_SESSION_SLOTS];
    neon_camera_frame_t frames[NEON_ISP_SESSION_SLOTS];
    neon_camera_frame_t history[NEON_CAMERA_HISTORY_SIZE];
    struct {
        bool active, complete;
        neon_isp_session_request_t request;
        neon_camera_request_result_t result;
    } requests[NEON_CAMERA_REQUESTS];
    bool input_owned[NEON_ISP_SESSION_SLOTS];
    uint64_t next_lease, next_request;
    uint8_t cursor, history_cursor, outstanding;
    bool stop_requested, compute_pending; /* Service retains pure-compute borrows through STOP. */
    neon_isp_session_transaction_t pending;
    neon_camera_profile_pool_t profiles;
    neon_camera_profile_lease_t pending_payload;
    bool pending_payload_live, active_payload_live, previous_payload_live;
    neon_camera_profile_lease_t active_payload, previous_payload;
} neon_camera_session_t;

neon_camera_result_t neon_camera_session_validate(const neon_camera_session_config_t *);
neon_camera_result_t neon_camera_session_init(neon_camera_session_t *, const neon_camera_session_config_t *);
neon_camera_result_t neon_camera_session_start(neon_camera_session_t *);
/* One authoritative poll; call until NO_DATA, yielding/deadline in the service.
 * IRQ notification is only a hint to call this function. */
neon_camera_result_t neon_camera_session_poll(neon_camera_session_t *);
neon_camera_result_t neon_camera_session_submit_batch(neon_camera_session_t *, const neon_isp_session_input_t *, size_t count);
neon_camera_result_t neon_camera_session_submit(neon_camera_session_t *, const neon_isp_session_input_t *);
/* Collect every accepted input request exactly once, including STOP outcomes.
 * Completion releases its input borrow. Full records backpressure new SUBMIT;
 * this queue is independent of output leases and hardware context credits. */
neon_camera_result_t neon_camera_session_collect_request(neon_camera_session_t *, neon_camera_request_result_t *);
neon_camera_result_t neon_camera_session_acquire(neon_camera_session_t *, neon_camera_frame_t *);
/* Keep at most the newest completed RGB frame READY. Older READY RGB slots
 * are retired immediately; CONSUMER slots are never touched. Returns NO_DATA
 * when fewer than two eligible READY RGB frames exist. */
neon_camera_result_t neon_camera_session_recycle_stale_rgb(neon_camera_session_t *);
/* Acquire the newest READY RGB frame by wrap-safe ISP frame ID. Older READY
 * RGB leases are discarded and returned to the backend before this returns. */
neon_camera_result_t neon_camera_session_acquire_latest_rgb(neon_camera_session_t *, neon_camera_frame_t *);
neon_camera_result_t neon_camera_session_return_batch(neon_camera_session_t *, const neon_camera_frame_t *, size_t count);
neon_camera_result_t neon_camera_session_return(neon_camera_session_t *, const neon_camera_frame_t *);
neon_camera_result_t neon_camera_session_apply(neon_camera_session_t *, const neon_isp_session_transaction_t *, uint32_t observed_next_frame);
/* Owner's reserved payload: transfer on PENDING/HW_ERROR/TIMEOUT only. On
 * BUSY/validation error caller retains and must release or retry the lease. */
neon_camera_result_t neon_camera_session_apply_staged(neon_camera_session_t *,neon_camera_profile_lease_t,
    neon_isp_apply_mode_t,uint32_t target,uint32_t observed_next_frame);
neon_camera_result_t neon_camera_session_stop(neon_camera_session_t *);
/* Caller reports deadline expiry; keeps claim, HW ownership and diagnostics. */
neon_camera_result_t neon_camera_session_timeout(neon_camera_session_t *);
/* Owner reports an independent transport/package failure without mislabelling it as a timeout. */
neon_camera_result_t neon_camera_session_report_error(neon_camera_session_t *, neon_camera_result_t);
neon_camera_result_t neon_camera_session_status(const neon_camera_session_t *, neon_camera_status_t *);
neon_camera_result_t neon_camera_session_history(const neon_camera_session_t *, uint64_t generation, uint32_t ingress_frame, neon_camera_frame_t *);
/* SW precheck only; backend must repeat using NEXT_FRAME at command acceptance. */
neon_camera_result_t neon_camera_target_validate(neon_isp_apply_mode_t, uint32_t target, uint32_t next, bool active);
#endif
