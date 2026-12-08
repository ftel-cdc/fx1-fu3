#ifndef ISP_DEBUG_H
#define ISP_DEBUG_H

#include <stdint.h>
#include "isp_3a.h"
#include "isp_iq_setting.h"

#define ISP_DEBUG_RECORD_ABI_VERSION 3u

#define ISP_DEBUG_VALID_STATS             (1u << 0)
#define ISP_DEBUG_VALID_EFFECTIVE_CONTROL (1u << 1)
#define ISP_DEBUG_VALID_TARGET            (1u << 2)
#define ISP_DEBUG_VALID_REQUESTED_CONTROL (1u << 3)
#define ISP_DEBUG_VALID_3A_EXPOSURE_INDEX (1u << 4)
#define ISP_DEBUG_VALID_3A_LUX_INDEX      (1u << 5)
#define ISP_DEBUG_VALID_3A_CCT            (1u << 6)
#define ISP_DEBUG_VALID_STATIC_IQ         (1u << 7)
#define ISP_DEBUG_VALID_PIPELINE          (1u << 8)
#define ISP_DEBUG_VALID_SENSOR_CONFIG     (1u << 9)
#define ISP_DEBUG_VALID_SENSOR_TIMING     (1u << 10)
#define ISP_DEBUG_VALID_FRAME_IQ_SETTING  (1u << 11)
#define ISP_DEBUG_VALID_AWB_SCREENING     (1u << 12)
#define ISP_DEBUG_CCT_INITIAL             (1u << 13)

typedef enum {
    ISP_DEBUG_APPLY_NONE = 0,
    ISP_DEBUG_APPLY_PENDING,
    ISP_DEBUG_APPLY_CONFIRMED,
    ISP_DEBUG_APPLY_CANCELLED
} isp_debug_apply_state_t;

/* Scalar snapshot of one stats frame and the controls/IQ request it produced.
 * `source_stats` passed to the sink may be used for full histogram/zone detail;
 * its pointers are borrowed only until the sink returns. */
typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t valid_mask;
    int32_t process_status;
    uint64_t stream_id;
    uint64_t stats_frame_id;
    uint64_t stats_timestamp_us;
    uint64_t target_frame_id;
    uint32_t stats_context_id;
    uint32_t target_context_id;
    uint32_t tuning_schema_version;
    uint32_t mode;
    uint32_t profile_id;
    uint32_t sensor_id;
    uint32_t sensor_mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t bayer_pattern;
    uint64_t frame_duration_ns;
    uint32_t stats_valid_mask;
    uint32_t aec_zone_count;
    uint32_t awb_zone_count;
    uint32_t histogram_bins;
    uint32_t aec_underexposed_count;
    uint32_t aec_saturated_count;
    uint32_t awb_underexposed_count;
    uint32_t awb_saturated_count;
    uint8_t mean_luma;
    uint8_t reserved[3];
    uint64_t aec_bayer_sum;
    uint64_t aec_reserved_sum;
    uint64_t awb_red_sum;
    uint64_t awb_green_sum;
    uint64_t awb_blue_sum;
    uint64_t effective_exposure_time_ns;
    uint64_t requested_exposure_time_ns;
    isp_controls_t effective_controls;
    isp_controls_t requested_controls;
    uint32_t exposure_index;
    int32_t lux_index_q16_16;
    uint32_t cct_kelvin;
    isp_frame_iq_setting_t frame_iq_setting;
    isp_static_cfg_t requested_static_iq;
    uint32_t pipeline_block_mask; /* bit N means block ID N+1 is present */
    uint32_t pipeline_block_count;
    uint32_t pipeline_crc32;       /* CRC-32 over ordered normalized block views */
    uint32_t apply_state;
    isp_awb_screening_result_t awb_screening;
} isp_debug_record_t;

typedef void (*isp_runtime_debug_sink_fn)(
    void *user, const isp_debug_record_t *record,
    const isp_stats_t *source_stats,
    const isp_pipeline_block_set_t *tuning_blocks);

#endif
