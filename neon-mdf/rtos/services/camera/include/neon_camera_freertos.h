#ifndef NEON_CAMERA_FREERTOS_H
#define NEON_CAMERA_FREERTOS_H
#include "neon_camera_runtime.h"
#include "neon_camera_jobs.h"
#include "neon_camera_feedback.h"
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "csi/neon_csi.h"
#define NEON_CAMERA_FREERTOS_ABI 3u
/* Board transport only; geometry/depth/CFA come exclusively from session.stream.
 * validate is pure, prepare selects mode and guarantees standby/LP-11 and applies
 * initial controls. Callbacks are bounded synchronous task-context calls (OK
 * proves completion); stop must be idempotent, including after partial prepare.
 * No callback may call CSI/ISP or retain initial. Evidence stays in feedback port. */
typedef struct {
    void *user;
    neon_camera_result_t (*validate)(void *, const neon_isp_session_config_t *);
    neon_camera_result_t (*prepare)(void *, const neon_isp_session_config_t *, const neon_isp_3a_controls_t *initial);
    neon_camera_result_t (*start)(void *);
    neon_camera_result_t (*stop)(void *);
    neon_phy_mipi_dphy_opts_t link;
    bool test_pattern;
    uint8_t pattern, lead_vc;
    uint16_t hblank_cycles, vblank_lines;
    TickType_t prepare_ticks, link_ticks, first_frame_ticks, stop_ticks;
} neon_camera_source_config_t;
#define NEON_CAMERA_SERVICE_REQUESTS 8u
typedef enum { NEON_CAMERA_CMD_START, NEON_CAMERA_CMD_SUBMIT, NEON_CAMERA_CMD_SUBMIT_BATCH, NEON_CAMERA_CMD_APPLY,
    NEON_CAMERA_CMD_COLLECT_REQUEST, NEON_CAMERA_CMD_ACQUIRE, NEON_CAMERA_CMD_RETURN, NEON_CAMERA_CMD_RETURN_BATCH, NEON_CAMERA_CMD_STATUS, NEON_CAMERA_CMD_CAPTURE_EVIDENCE, NEON_CAMERA_CMD_COLLECT_PROPOSAL,
    NEON_CAMERA_CMD_ACQUIRE_LATEST_RGB } neon_camera_command_kind_t;
typedef struct {
    neon_camera_capture_evidence_t capture;
    neon_camera_command_kind_t kind;
    uint64_t generation; /* Required except START/STATUS. Reject stale queued work. */
    neon_isp_session_input_t input, inputs[NEON_ISP_SESSION_SLOTS];
    size_t count;
    neon_camera_frame_t frames[NEON_ISP_SESSION_SLOTS];
    neon_isp_session_transaction_t transaction;
    neon_camera_frame_t frame;
} neon_camera_command_t;
typedef struct {
    neon_camera_compute_result_t proposal;
    neon_camera_result_t result;
    uint32_t device_version, device_capabilities, tune_id; /* saved probe, no client MMIO */
    neon_camera_frame_t frame;
    neon_camera_request_result_t request;
    neon_camera_status_t status;
} neon_camera_reply_t;
typedef struct { uint64_t serial; uint8_t index; } neon_camera_ticket_t;
typedef struct {
    const neon_camera_source_config_t *source; /* STREAM required; copied at create. DDR ignores it. */
    neon_camera_pipeline_t *pipeline; /* Optional resources; required when stats capture is requested. */
    neon_camera_feedback_t *feedback; /* Automatic owner application; requires prepared IQ pipeline. */
    uint32_t compute_priority, compute_stack_words;
    neon_camera_session_config_t session; /* backend/device overridden with FX1 backend */
    uint32_t irq_priority, worker_priority, stack_words, storm_budget;
    TickType_t poll_ticks, timeout_ticks; /* 1..half tick range, per-work deadlines */
} neon_camera_freertos_config_t;
/* Caller-owned stable storage, zero-initialize ONCE. Do not free or move while
 * worker exists, even after stop. Worker persists to support restart. Requests
 * own copies of descriptors; profile payload remains borrowed until applied or
 * drained. Collect every accepted ticket; full storage/queue returns BUSY without
 * transfer. STOP has its own mailbox, independent of request/result saturation. */
typedef struct {
    neon_camera_session_t session;
    fx1_isp_backend_t backend;
    neon_camera_freertos_config_t config;
    neon_camera_source_config_t source;
    neon_camera_pipeline_status_t source_status;
    neon_phy_t phy;
    neon_csi_handle_t csi;
    neon_csi_config_t csi_config;
    TickType_t source_deadline, source_stop_deadline, source_progress_deadline;
    uint32_t source_progress_frame;
    bool source_stopping, source_stop_expired, csi_bound, csi_uncertain;
    QueueHandle_t commands, compute_jobs, compute_results;
    TaskHandle_t compute_worker;
    TaskHandle_t worker;
    struct {
        uint64_t serial;
        unsigned state; /* 0 free, 1 queued/active, 2 completed */
        neon_camera_command_t command;
        neon_camera_reply_t reply;
    } requests[NEON_CAMERA_SERVICE_REQUESTS];
    uint64_t serial, stop_generation;
    neon_camera_status_t cached_status;
    bool stop_pending, deadline_active, timed_out, storm;
    TickType_t deadline, profile_deadline, stop_deadline;
    bool profile_timing, stop_timing;
    struct { uint64_t serial; TickType_t deadline; bool active; } request_timing[NEON_CAMERA_REQUESTS];
    /* Ingress-only deadline accounting; never sensor capture/effective mapping. */
    struct { uint32_t frame; TickType_t deadline; bool active; } stream_timing[NEON_ISP_SESSION_SLOTS];
    uint32_t stream_next_frame;
    bool stream_counter_valid;
    uint32_t unproductive;
} neon_camera_freertos_t;
neon_camera_result_t neon_camera_freertos_create(neon_camera_freertos_t *, const neon_camera_freertos_config_t *);
neon_camera_result_t neon_camera_freertos_enqueue(neon_camera_freertos_t *, const neon_camera_command_t *, neon_camera_ticket_t *);
neon_camera_result_t neon_camera_freertos_collect(neon_camera_freertos_t *, neon_camera_ticket_t, neon_camera_reply_t *);
neon_camera_result_t neon_camera_freertos_stop(neon_camera_freertos_t *, uint64_t generation);
/* Coherent cached status, no MMIO/core access in client task. */
void neon_camera_freertos_status(neon_camera_freertos_t *, neon_camera_status_t *);
#endif
