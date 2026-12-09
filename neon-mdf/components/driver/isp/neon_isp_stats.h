#ifndef NEON_ISP_STATS_H
#define NEON_ISP_STATS_H
#include "neon_isp_session.h"
#define NEON_ISP_AEC_ZONES 768u
#define NEON_ISP_AWB_ZONES 2048u
#define NEON_ISP_AF_WINDOWS 16u
typedef enum { NEON_ISP_STATS_AEC, NEON_ISP_STATS_AWB, NEON_ISP_STATS_AF } neon_isp_stats_engine_t;
typedef struct {
    uint32_t frame, context, profile, width, height, drops;
    bool valid, overflow;
} neon_isp_stats_identity_t;
typedef struct { uint64_t sum, count, oe, ue, minimum, maximum; } neon_isp_aec_zone_t;
typedef struct {
    neon_isp_stats_identity_t identity;
    uint32_t columns, rows, zone_width, zone_height, source, domain, native_depth;
    uint32_t percent_q8, roi_start, roi_end, steps;
    neon_isp_aec_zone_t global, zones[NEON_ISP_AEC_ZONES];
    uint64_t weighted_total, weighted_sum, histogram[64], weighted_histogram[64];
} neon_isp_aec_snapshot_t;
typedef struct { uint64_t red, green, blue; uint32_t cells; } neon_isp_awb_zone_t;
typedef struct {
    neon_isp_stats_identity_t identity;
    uint32_t columns, rows;
    neon_isp_awb_zone_t global, zones[NEON_ISP_AWB_ZONES];
    /* MAS exports qualified cells, not scalar UE/OE populations per ROI. */
} neon_isp_awb_snapshot_t;
typedef struct {
    uint64_t focus, luma, count;
    uint32_t start, end;
} neon_isp_af_window_t;
typedef struct {
    neon_isp_stats_identity_t identity;
    uint32_t mask, mode;
    neon_isp_af_window_t windows[NEON_ISP_AF_WINDOWS];
} neon_isp_af_snapshot_t;
typedef struct neon_isp_stats_sample {
    neon_isp_stats_engine_t engine;
    union {
        neon_isp_aec_snapshot_t aec;
        neon_isp_awb_snapshot_t awb;
        neon_isp_af_snapshot_t af;
    } data;
} neon_isp_stats_sample_t;
#endif
