#ifndef NEON_CAMERA_JOBS_H
#define NEON_CAMERA_JOBS_H
#include "neon_camera_3a.h"
#include "neon_camera_iq.h"
/* Owner owns pool/evidence/job accounting. Compute receives immutable envelopes,
 * owns the adapter/workspace exclusively, and returns values, never MMIO/I2C.
 * All storage, binaries and workspace survive active jobs, including STOP. */
#define NEON_CAMERA_COMPUTE_JOBS 2u
#define NEON_CAMERA_CAPTURE_RECORDS 8u
#define NEON_CAMERA_PROPOSALS 2u
typedef struct {
    neon_camera_stats_key_t key; /* Includes expected per-engine contexts. */
    uint64_t source_sequence;
    neon_isp_3a_controls_t effective;
    bool controls_valid, capture_valid, source_sequence_valid;
} neon_camera_capture_evidence_t;
typedef struct {
    uint64_t serial, run;
    uint32_t started, deadline;
    neon_camera_stats_lease_t lease;
    const neon_camera_stats_snapshot_t *snapshot;
    neon_camera_capture_evidence_t capture;
} neon_camera_compute_job_t;
typedef struct {
    uint64_t serial;
    neon_camera_stats_key_t key;
    neon_camera_result_t result;
    neon_isp_3a_status_t library_status;
    neon_isp_3a_result_t proposal;
    neon_camera_capture_evidence_t capture;
    const fx1_isp_iq_payload_t *iq; /* Borrowed through explicit release_iq. */
    neon_isp_iq_status_t iq_status;
} neon_camera_compute_result_t;
typedef struct {
    neon_isp_3a_config_t algorithm;
    void *workspace; size_t workspace_bytes;
    void *iq_workspace; size_t iq_workspace_bytes;
    const void *sensor_bin, *tuning_bin;
    size_t sensor_bytes, tuning_bytes;
    uint32_t engines, timeout_ticks; /* uint32 modulo; 1..INT32_MAX. */
} neon_camera_pipeline_config_t;
typedef struct {
    neon_camera_pipeline_config_t config;
    /* Compute worker only, after creation. No owner reads of adapter state. */
    neon_isp_3a_adapter_t adapter;
    neon_isp_iq_adapter_t iq_adapter;
    neon_isp_3a_info_t startup;
    fx1_isp_iq_payload_t iq_output; /* Exclusive compute scratch, pinned at dispatch. */
    uint64_t iq_borrow_serial;
    bool prepared;
    neon_camera_stats_pool_t pool;
    neon_isp_stats_sample_t scratch;
    neon_camera_capture_evidence_t captures[NEON_CAMERA_CAPTURE_RECORDS];
    uint32_t capture_created[NEON_CAMERA_CAPTURE_RECORDS];
    bool capture_live[NEON_CAMERA_CAPTURE_RECORDS];
    struct { bool live, expired; neon_camera_compute_job_t job; } jobs[NEON_CAMERA_COMPUTE_JOBS];
    neon_camera_compute_result_t proposals[NEON_CAMERA_PROPOSALS];
    unsigned proposal_head, proposal_count, engine_cursor;
    uint32_t created[NEON_CAMERA_STATS_SLOTS];
    uint64_t serial, generation, run_serial;
    uint64_t compute_run; /* Compute worker only; context reset between owner runs. */
    uint32_t epoch, copied, invalid, unmatched, incomplete, saturated, stale, computed;
    uint32_t last_enqueued_frame;
    bool running, have_enqueued_frame;
} neon_camera_pipeline_t;
neon_camera_result_t neon_camera_pipeline_init(neon_camera_pipeline_t *, const neon_camera_pipeline_config_t *);
/* Before worker creation; strict package mode, startup library defaults. */
neon_camera_result_t neon_camera_pipeline_prepare(neon_camera_pipeline_t *,fx1_isp_iq_payload_t *);
neon_camera_result_t neon_camera_pipeline_release_iq(neon_camera_pipeline_t *,uint64_t serial);
/* Owner only. Does not reset worker workspace while an old job is alive. */
neon_camera_result_t neon_camera_pipeline_start(neon_camera_pipeline_t *, uint64_t generation, uint32_t epoch);
void neon_camera_pipeline_stop(neon_camera_pipeline_t *);
bool neon_camera_pipeline_idle(const neon_camera_pipeline_t *);
neon_camera_result_t neon_camera_pipeline_capture(neon_camera_pipeline_t *, const neon_camera_capture_evidence_t *, uint32_t now);
/* Caller is the ISP owner. One result bank maximum per call, copied and released
 * before any job is exposed. No data/scratch pointer escapes to the compute task. */
neon_camera_result_t neon_camera_pipeline_pump(neon_camera_pipeline_t *, const neon_isp_session_backend_t *, void *device, uint32_t now);
neon_camera_result_t neon_camera_pipeline_job(neon_camera_pipeline_t *, uint32_t now, neon_camera_compute_job_t *);
/* Exclusive compute-worker call; never reads owner-mutated fields. */
void neon_camera_pipeline_compute(neon_camera_pipeline_t *, const neon_camera_compute_job_t *, neon_camera_compute_result_t *);
neon_camera_result_t neon_camera_pipeline_complete(neon_camera_pipeline_t *, const neon_camera_compute_result_t *, uint32_t now);
neon_camera_result_t neon_camera_pipeline_collect(neon_camera_pipeline_t *, neon_camera_compute_result_t *);
void neon_camera_pipeline_expire(neon_camera_pipeline_t *, uint32_t now);
#endif
