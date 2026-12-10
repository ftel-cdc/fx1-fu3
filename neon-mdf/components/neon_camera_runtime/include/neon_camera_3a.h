#ifndef NEON_CAMERA_3A_H
#define NEON_CAMERA_3A_H
#include "neon_camera_stats.h"
#include <stddef.h>
#include "isp/isp_bin.h"
#include "isp/isp_3a.h"
#define NEON_ISP_3A_ABI_VERSION 2u
#define NEON_ISP_3A_MAX_ZONES 768u
#define NEON_ISP_3A_HIST_BINS 64u
/* Receiver CFA: RGGB=0, GRBG=1, GBRG=2, BGGR=3. Native wire CFA is
 * explicitly mapped by the adapter. raw_bits is capture depth, not storage. */
#define NEON_ISP_3A_REPLAY 1u
#define NEON_ISP_3A_RESULT_REPLAY 1u
#define NEON_ISP_3A_RESULT_AWB_HELD 2u
#define NEON_ISP_3A_RESULT_LUX_VALID 8u
#define NEON_ISP_3A_RESULT_CCT_VALID 16u
#define NEON_ISP_3A_RESULT_CCT_INITIAL 32u

typedef enum {
    NEON_ISP_3A_OK = 0, NEON_ISP_3A_E_PARAM = -1, NEON_ISP_3A_E_BINARY = -2,
    NEON_ISP_3A_E_MODE = -3, NEON_ISP_3A_E_STATS = -4, NEON_ISP_3A_E_STATE = -5
} neon_isp_3a_status_t;
typedef struct {
    uint32_t abi_version, width, height, raw_bits, bayer_pattern, flags;
} neon_isp_3a_config_t;
typedef struct {
    uint32_t exposure_lines, analog_gain_q8, wb_red_q8, wb_blue_q8;
} neon_isp_3a_controls_t;
typedef struct {
    uint32_t sensor_width, sensor_height, sensor_raw_bits, sensor_bayer_pattern;
    uint32_t aec_columns, aec_rows, awb_columns, awb_rows;
    uint32_t awb_ue_raw12, awb_oe_raw12, flags;
    neon_isp_3a_controls_t initial;
} neon_isp_3a_info_t;
typedef struct {
    uint32_t frame_id, context_id, flags, current_luma;
    int32_t lux_index_q16_16;
    uint32_t cct_kelvin, awb_valid_rois;
    neon_isp_3a_controls_t proposed;
} neon_isp_3a_result_t;

/* The workspace owns decoded views and temporal/mapping scratch. Both binaries
 * remain immutable/live through reset. No native SDK lifecycle is used. */
typedef struct {
    isp_package_t package;
    isp_aec_state_t ae;
    isp_awb_state_t awb;
    isp_aec_zone_stats_t aec[ISP_STATS_MAX_ZONES];
    uint32_t histogram[ISP_AEC_HISTOGRAM_MAX_BINS];
} neon_isp_3a_workspace_t;

typedef struct {
    void *workspace;
    size_t workspace_bytes;
    const void *sensor_bin, *tuning_bin;
    size_t sensor_bytes, tuning_bytes;
    neon_isp_3a_config_t config;
    neon_isp_3a_info_t info;
    uint64_t generation;
    uint32_t recovery_epoch, last_frame;
    bool initialized, have_frame;
    uint64_t native_frame_sequence; /* Extend modulo-32 frame IDs for native AWB. */
} neon_isp_3a_adapter_t;
size_t neon_isp_3a_workspace_size(void);
size_t neon_isp_3a_workspace_alignment(void);
/* Shared native decoder + mode validator, also used by IQ. Never parse the
 * container privately. External mode and active raster must agree with config. */
neon_isp_3a_status_t neon_isp_package_open(isp_package_t *,const neon_isp_3a_config_t *,
    const void *,size_t,const void *,size_t);
neon_isp_3a_status_t neon_isp_3a_init(neon_isp_3a_adapter_t *,void *,size_t,
    const neon_isp_3a_config_t *,const void *,size_t,const void *,size_t,uint64_t,uint32_t);
/* Effective controls require independent capture evidence; no inferred validity.
 * Success consumes a measured frame once, even if subsequent IQ or completion
 * fails. Preflight failures leave temporal state untouched. Reset on new run. */
neon_camera_result_t neon_isp_3a_process(neon_isp_3a_adapter_t *,
    const neon_camera_stats_snapshot_t *,const neon_isp_3a_controls_t *,bool,
    neon_isp_3a_result_t *,neon_isp_3a_status_t *);
void neon_isp_3a_reset(neon_isp_3a_adapter_t *);
#endif
