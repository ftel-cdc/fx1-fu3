#ifndef NEON_CAMERA_STATS_H
#define NEON_CAMERA_STATS_H
#include "isp/neon_isp_stats.h"
/* A frame association is supplied from the runtime's frame/control history.
 * Per-engine context tags may differ. Generation/recovery epoch are software
 * identity, never inferred from the current hardware ACTIVE_ID. */
typedef struct {
    uint64_t generation;
    uint32_t recovery_epoch, frame, profile, context[3];
} neon_camera_stats_key_t;
typedef struct {
    neon_camera_stats_key_t key;
    neon_isp_aec_snapshot_t aec;
    neon_isp_awb_snapshot_t awb;
    neon_isp_af_snapshot_t af;
} neon_camera_stats_snapshot_t;
neon_camera_result_t neon_camera_stats_validate(const neon_camera_stats_snapshot_t *, uint32_t engines);
#define NEON_CAMERA_STATS_AEC 1u
#define NEON_CAMERA_STATS_AWB 2u
#define NEON_CAMERA_STATS_AF 4u
/* Four RAM snapshots; unrelated to two result banks or four ingress credits.
 * Caller supplies stable storage (normally DDR). No allocation in the stream.
 * BUILDING holds only RAM; device leases must already be released by decoder.
 * A held algorithm view survives recovery until explicit return; stale results
 * are refused by generation/epoch, and held slots cannot be overwritten. */
#define NEON_CAMERA_STATS_SLOTS 4u
typedef struct { uint64_t serial; uint8_t slot; } neon_camera_stats_lease_t;
typedef enum { NEON_CAMERA_STATS_FREE, NEON_CAMERA_STATS_BUILDING,
    NEON_CAMERA_STATS_READY, NEON_CAMERA_STATS_HELD } neon_camera_stats_state_t;
typedef struct {
    uint64_t generation, serial;
    uint32_t recovery_epoch;
    struct {
        neon_camera_stats_state_t state;
        uint64_t serial;
        uint32_t engines;
        neon_camera_stats_snapshot_t snapshot;
    } slots[NEON_CAMERA_STATS_SLOTS];
} neon_camera_stats_pool_t;
/* Zero-initialize once. Reset invalidates unconsumed work; a held view retains
 * its storage and lease so the worker can return it after noticing staleness. */
neon_camera_result_t neon_camera_stats_pool_reset(neon_camera_stats_pool_t *, uint64_t generation, uint32_t epoch);
neon_camera_result_t neon_camera_stats_begin(neon_camera_stats_pool_t *, const neon_camera_stats_key_t *, neon_camera_stats_lease_t *, neon_camera_stats_snapshot_t **);
neon_camera_result_t neon_camera_stats_publish(neon_camera_stats_pool_t *, neon_camera_stats_lease_t, uint32_t engines);
neon_camera_result_t neon_camera_stats_take(neon_camera_stats_pool_t *, neon_camera_stats_lease_t *, const neon_camera_stats_snapshot_t **);
neon_camera_result_t neon_camera_stats_release(neon_camera_stats_pool_t *, neon_camera_stats_lease_t);
#endif
