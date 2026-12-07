#ifndef ISP_HAL_STATS_FTEL_ISP_3A_H
#define ISP_HAL_STATS_FTEL_ISP_3A_H

#include "isp/ftel_isp_v1.h"
#include "isp/isp_3a.h"

/* Hardware statistics only. CPU exposure/WB/AF policies remain in algorithms/3a. */
isp_status_t isp_ftel_hal_configure_statistics(void *user, const isp_tuning_t *tuning);

/* CSR v1.07 supplies qualified Bayer-cell RGB sums/counts, but no per-ROI
 * scalar UE/OE populations needed by the existing AWB screening algorithm.
 * A BSP with real sideband counts may supply them for the same leased frame.
 * EAGAIN means unavailable. Never substitute qualified RGB count for samples. */
typedef isp_status_t (*isp_ftel_awb_population_fn)(void *user,
    uint32_t frame_id, uint32_t context_id, uint16_t zone_index,
    uint32_t *sample_count, uint32_t *underexposed_count, uint32_t *saturated_count);

/* Caller-owned, zero-initialize before use, typically static per stream.
 * No hidden allocation or retention
 * of stack pointers. Output views remain valid until the next collection call. */
typedef struct {
    isp_ftel_awb_population_fn awb_population;
    void *population_user;
    isp_aec_zone_stats_t aec_zones[ISP_STATS_MAX_ZONES];
    isp_awb_zone_stats_t awb_zones[ISP_STATS_MAX_ZONES];
    uint32_t histogram[ISP_AEC_HISTOGRAM_MAX_BINS];
} isp_ftel_3a_workspace_t;

/* Worker context; expected_frame is the hardware ingress sequence, not a
 * guessed sensor frame. Acquire/copy/release stats, normalize RAW12 sums to the
 * existing algorithms' 8-bit domain, then publish a complete bounded view.
 * Without real AWB populations only global AWB is exposed: ROI-dependent AWB
 * keeps its previous controls rather than receiving invented screening data. */
isp_status_t isp_ftel_hal_collect_stats(isp_ftel_v1_t *device, uint64_t expected_frame,
    isp_ftel_3a_workspace_t *workspace, isp_stats_t *out);

#endif
