#ifndef NEON_CAMERA_STATUS_H
#define NEON_CAMERA_STATUS_H
#define NEON_CAMERA_STATUS_ABI 2u
#include "isp/neon_isp_session.h"
/* Software lifecycle only. RUNNING does not imply COMMON_STATUS.BUSY. */
typedef enum {
    NEON_CAMERA_UNINITIALIZED, NEON_CAMERA_CONFIGURED, NEON_CAMERA_STARTING,
    NEON_CAMERA_RUNNING, NEON_CAMERA_STOPPING, NEON_CAMERA_DRAINING, NEON_CAMERA_FAULTED
} neon_camera_state_t;
/* Latest accepted transaction in this generation. PREPARING includes load and
 * SEAL; ARMED proves hardware APPLY acceptance and may still need ingress SOF.
 * APPLIED carries actual activation frame. DRAINED ends an unresolved borrow,
 * without asserting activation/cancellation. Fault/timeout retains last evidence;
 * consult last_error/state. Read via owner API or service's synchronized copy. */
typedef enum {
    NEON_CAMERA_PROFILE_NONE, NEON_CAMERA_PROFILE_PREPARING,
    NEON_CAMERA_PROFILE_ARMED, NEON_CAMERA_PROFILE_APPLIED, NEON_CAMERA_PROFILE_DRAINED
} neon_camera_profile_progress_t;
/* Service lifecycle surrounds the ISP core state. No CSI/RTOS dependency. */
typedef enum {
    NEON_CAMERA_PIPELINE_STOPPED, NEON_CAMERA_PIPELINE_PREPARING,
    NEON_CAMERA_PIPELINE_WAIT_INGRESS, NEON_CAMERA_PIPELINE_LINK,
    NEON_CAMERA_PIPELINE_FIRST_FRAME, NEON_CAMERA_PIPELINE_RUNNING,
    NEON_CAMERA_PIPELINE_STOPPING, NEON_CAMERA_PIPELINE_FAULTED
} neon_camera_pipeline_phase_t;
typedef struct {
    neon_camera_pipeline_phase_t phase, fault_phase;
    neon_camera_result_t error, cleanup_error; /* First cause and latest cleanup result. */
    int32_t driver_error;
    bool source_owned, sensor_off, csi_off, link_confirmed;
    uint32_t csi_state, packet_count, frame_count, ecc_errors, crc_errors, drops, lane_aborts;
    uint32_t axi_slave_errors, axi_decode_errors, phy_errors[6]; /* Sticky PHY masks/vendor. */
    uint32_t events[6]; /* Sticky diagnostic union of CSI sub-event groups, per generation. */
} neon_camera_pipeline_status_t;
typedef struct {
    neon_camera_pipeline_status_t pipeline;
    neon_camera_state_t state;
    neon_camera_result_t last_error;
    uint64_t generation;
    uint32_t submitted, retired;
    uint8_t consumer_held, ready;
    bool claimed, drained, profile_pending;
    neon_camera_profile_progress_t profile_progress;
    uint64_t profile_serial;
    uint32_t profile_id, profile_applied_frame; /* frame meaningful only at APPLIED */
    bool pipeline_configured, compute_pending, capture_quarantined;
    uint32_t stats_copied, stats_lost, proposals_ready;
    uint32_t feedback_queued,feedback_unchanged,feedback_discarded,sensor_blocked,sensor_observed;
    neon_camera_result_t feedback_error;
    neon_isp_hw_snapshot_t hardware;
} neon_camera_status_t;
#endif
