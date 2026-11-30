#ifndef NEON_FPT_3A_ADAPTER_H
#define NEON_FPT_3A_ADAPTER_H
#include "neon_camera_stats.h"
#include "fpt_3a.h"
/* Fixed caller-owned mapping scratch, separate from algorithm workspace. The
 * distribution owns binary validation and all AE/AWB decisions. No AF/IQ API
 * exists in this public ABI. Do not infer effective controls from proposals. */
typedef struct {
    void *workspace;
    size_t workspace_bytes;
    const void *sensor_bin, *tuning_bin;
    size_t sensor_bytes, tuning_bytes;
    fpt_3a_config_t config;
    fpt_3a_info_t info;
    uint64_t generation;
    uint32_t recovery_epoch, last_frame;
    bool initialized, have_frame;
    fpt_3a_aec_zone_t aec[FPT_3A_MAX_ZONES];
    fpt_3a_awb_zone_t awb[FPT_3A_MAX_ZONES];
    uint32_t histogram[FPT_3A_HIST_BINS];
} neon_fpt_3a_adapter_t;
/* INITIALIZER {0}; live adapter must be reset before re-init. Binaries and
 * aligned workspace remain immutable/live until reset, even after init fails. */
fpt_3a_status_t neon_fpt_3a_init(neon_fpt_3a_adapter_t *, void *, size_t,
    const fpt_3a_config_t *, const void *, size_t, const void *, size_t,
    uint64_t generation, uint32_t recovery_epoch);
/* effective_valid certifies ALL four ABI controls for this measured frame.
 * false refuses temporal update; replay still requires capture provenance. */
neon_camera_result_t neon_fpt_3a_process(neon_fpt_3a_adapter_t *,
    const neon_camera_stats_snapshot_t *, const fpt_3a_controls_t *, bool effective_valid,
    fpt_3a_result_t *, fpt_3a_status_t *library_status);
void neon_fpt_3a_reset(neon_fpt_3a_adapter_t *);
#endif
