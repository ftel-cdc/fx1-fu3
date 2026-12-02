#ifndef ISP_TYPES_H
#define ISP_TYPES_H

#include <stdint.h>

typedef enum {
    ISP_OK = 0,
    ISP_EINVAL = -1,
    ISP_ESTATE = -2,
    ISP_EIO = -3,
    ISP_EAGAIN = -4,
    ISP_EBUSY = -5,
    ISP_ETIMEDOUT = -6
} isp_status_t;

/* Each borrowed wire record is LE u16 address, u8 value, u8 reserved=0,
 * u32 delay_us. Keep binary storage alive through the final sensor operation. */
typedef struct {
    const uint8_t *data;
    uint32_t count;
} isp_sensor_reg_sequence_t;
typedef struct {
    isp_sensor_reg_sequence_t init, mode;
} isp_sensor_register_data_t;

/* All gains are Q8: 256 means 1.0x. */
typedef struct {
    uint32_t min_exposure_lines;
    uint32_t max_exposure_lines;
    uint32_t min_analog_gain_q8;
    uint32_t max_analog_gain_q8;
} isp_sensor_limits_t;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t fps_num;
    uint32_t fps_den;
    uint32_t line_length_pck;
    uint32_t frame_length_lines;
    uint32_t pixel_clock_hz;
    uint32_t csi_lanes;
    uint32_t csi_lane_rate_mbps;
    uint32_t csi_virtual_channels;
    uint32_t raw_bits;
    uint32_t bayer_pattern;
    isp_sensor_limits_t limits;
    uint32_t control_latency_frames;
} isp_sensor_mode_t;

typedef struct {
    uint16_t black_level[4];
    int16_t ccm_q10[9];
    uint16_t denoise;
    uint16_t sharpen;
} isp_static_cfg_t;

/* Camera operating context carried by one tuning package. Enum membership
 * does not mean the current ISP hardware supports every mode. */
typedef enum {
    ISP_MODE_LINEAR = 0,
    ISP_MODE_HDR = 1,
    ISP_MODE_IR = 2
} isp_mode_t;

typedef struct {
    isp_mode_t mode;
    uint32_t profile_id;
    uint32_t gain_q8;
    isp_static_cfg_t cfg;
} isp_iq_profile_t;

#define ISP_MAX_IQ_PROFILES 32u
typedef struct {
    uint32_t count;
    isp_iq_profile_t profiles[ISP_MAX_IQ_PROFILES];
} isp_iq_table_t;

typedef enum {
    ISP_AEC_EXPOSURE_TIME_THEN_GAIN = 0,
    ISP_AEC_GAIN_THEN_EXPOSURE_TIME = 1
} isp_aec_exposure_priority_t;

typedef struct {
    uint8_t grid_columns;
    uint8_t grid_rows;
    uint8_t histogram_bins;
    /* Bit 0: 50 Hz, bit 1: 60 Hz; zero disables line quantization. */
    uint8_t anti_flicker_mask;
    /* Active mains frequency: 0 disabled, otherwise 50 or 60. */
    uint8_t anti_flicker_hz;
    uint8_t exposure_priority;
} isp_aec_tuning_t;

#define ISP_AEC_METERING_GRID_CELLS 256u
#define ISP_AEC_MAX_EXPOSURE_KNEES 32u
#define ISP_AEC_MAX_LUX_TARGET_REGIONS 16u
#define ISP_AEC_MAX_BRIGHT_DARK_REGIONS 16u

typedef enum {
    ISP_AEC_METERING_AVERAGE = 0,
    ISP_AEC_METERING_CENTER_WEIGHTED = 1,
    ISP_AEC_METERING_SPOT = 2
} isp_aec_metering_mode_t;

typedef enum {
    ISP_AEC_ANTIBANDING_LEGACY_ALLOW_FPS_DROP = 0,
    ISP_AEC_ANTIBANDING_STRICT_FPS = 1,
    ISP_AEC_ANTIBANDING_MAXIMIZE_EXPOSURE = 2
} isp_aec_antibanding_fps_method_t;

/* Schema-5 AEC tuning payload, decoded from section 0x103. Fixed-point units
 * are named on every field. The 16x16 metering tables remain in authoring
 * order; mapping them onto the hardware's AEC grid is an algorithm concern. */
typedef struct {
    int32_t exposure_index_q16_16;
    uint32_t gain_q16_16;
    uint64_t exposure_time_ns;
    uint8_t increment_priority;
} isp_aec_exposure_knee_t;

typedef struct {
    int32_t lux_index_min_q16_16;
    int32_t lux_index_max_q16_16;
    uint8_t luma_target;
} isp_aec_lux_target_region_t;

typedef struct {
    int32_t lux_index_min_q16_16;
    int32_t lux_index_max_q16_16;
    uint32_t bright_luma_min_q16_16;
    uint32_t bright_luma_max_q16_16;
    uint32_t dark_luma_min_q16_16;
    uint32_t dark_luma_max_q16_16;
    uint32_t bright_weight_scale_q16_16;
    uint32_t dark_weight_scale_q16_16;
} isp_aec_bright_dark_region_t;

typedef struct {
    int32_t lux_index_min_q16_16;
    int32_t lux_index_max_q16_16;
    uint32_t min_target_adjust_ratio_q16_16;
    uint32_t max_target_adjust_ratio_q16_16;
    uint32_t hist_sat_low_ref_q16_16;
    uint32_t hist_sat_high_ref_q16_16;
    uint16_t pushup_start_q0_15, pushup_end_q0_15;
    uint16_t pushdown_start_q0_15, pushdown_end_q0_15;
} isp_aec_histogram_region_t;

typedef struct {
    uint8_t valid; /* Set only when the revisioned section decoded cleanly. */
    uint16_t revision; /* AEC extension payload revision: 1 through 6. */
    uint8_t metering_mode;
    uint8_t anti_banding_enabled;
    uint8_t supported_flicker_mask; /* bit 0=50 Hz, bit 1=60 Hz */
    uint8_t active_flicker_hz;
    uint8_t anti_banding_fps_method;
    uint8_t prefer_anti_banding_over_iso;
    uint8_t bright_regions_enabled;
    uint8_t dark_regions_enabled;
    uint16_t exposure_knee_count;
    uint16_t lux_target_region_count;
    uint16_t bright_dark_region_count;
    uint32_t lux_index_filter_factor_q16_16;
    int32_t convergence_tolerance_q16_16;
    uint32_t convergence_unit_step_size_q16_16;
    uint32_t convergence_tolerance_multiplier_q16_16;
    uint32_t convergence_aggressiveness_q16_16;
    uint32_t minimum_exposure_period_fraction_q16_16;
    uint16_t minimum_table_weight_for_bright_q0_15;
    uint16_t maximum_stats_fraction_for_bright_q0_15;
    uint16_t minimum_table_weight_for_dark_q0_15;
    uint16_t maximum_stats_fraction_for_dark_q0_15;
    uint16_t average_weights_q0_15[ISP_AEC_METERING_GRID_CELLS];
    uint16_t center_weights_q0_15[ISP_AEC_METERING_GRID_CELLS];
    uint16_t spot_weights_q0_15[ISP_AEC_METERING_GRID_CELLS];
    isp_aec_exposure_knee_t exposure_knees[ISP_AEC_MAX_EXPOSURE_KNEES];
    isp_aec_lux_target_region_t lux_target_regions[ISP_AEC_MAX_LUX_TARGET_REGIONS];
    isp_aec_bright_dark_region_t bright_dark_regions[ISP_AEC_MAX_BRIGHT_DARK_REGIONS];
    /* Revision 4: aggregate Bayer histogram bright-tail target adjustment.
     * Dark-end and ADRC parameters remain authoring-only. */
    uint8_t histogram_enabled;
    uint16_t histogram_region_count;
    uint32_t histogram_target_filter_factor_q16_16;
    isp_aec_histogram_region_t histogram_regions[ISP_AEC_MAX_LUX_TARGET_REGIONS];
    /* Revision 5: startup controls and one Lux lookup per measured frame. */
    uint8_t startup_enabled;
    int32_t start_exposure_index_q16_16;
    uint8_t startup_luma_target;
} isp_aec_extended_tuning_t;

#define ISP_AWB_MAX_SCREEN_REGIONS 16u
#define ISP_AWB_MAX_REFERENCE_POINTS 15u
#define ISP_AWB_MAX_DISTANCE_LUX_REGIONS 8u
#define ISP_AWB_MAX_DISTANCE_CCT_REGIONS 8u
#define ISP_AWB_MAX_DISTANCE_BANDS 8u
#define ISP_AWB_MAX_ILLUMINANT_LUX_REGIONS 8u
#define ISP_AWB_MAX_ILLUMINANT_CCT_REGIONS 16u
#define ISP_AWB_ILLUMINANT_WEIGHT_MAX_Q16_16 655353446u /* 9999.9 */

typedef struct {
    uint8_t enabled;
    uint16_t cct_kelvin;
    uint32_t rg_q16_16;
    uint32_t bg_q16_16;
} isp_awb_reference_point_t;

typedef struct {
    int32_t start_q16_16;
    int32_t end_q16_16;
    uint32_t weight_q16_16; /* 0..65536 = 0..1. */
} isp_awb_distance_band_t;

typedef struct {
    int32_t start_q16_16;
    int32_t end_q16_16;
    uint16_t band_count;
    isp_awb_distance_band_t bands[ISP_AWB_MAX_DISTANCE_BANDS];
} isp_awb_distance_cct_region_t;

typedef struct {
    int32_t start_q16_16;
    int32_t end_q16_16;
    uint16_t cct_count;
    isp_awb_distance_cct_region_t cct_regions[ISP_AWB_MAX_DISTANCE_CCT_REGIONS];
} isp_awb_distance_lux_region_t;

typedef struct {
    int32_t start_q16_16;
    int32_t end_q16_16;
    uint32_t weight_q16_16; /* Relative weight; values above unity are allowed. */
} isp_awb_illuminant_cct_region_t;

typedef struct {
    int32_t start_q16_16;
    int32_t end_q16_16;
    uint16_t cct_count;
    isp_awb_illuminant_cct_region_t cct_regions[ISP_AWB_MAX_ILLUMINANT_CCT_REGIONS];
} isp_awb_illuminant_lux_region_t;

typedef struct {
    int32_t lux_start_q16_16;
    int32_t lux_end_q16_16;
    uint32_t percent_q16_16; /* Population percentage, 0..100, not RGB intensity. */
} isp_awb_percentage_region_t;

typedef isp_awb_percentage_region_t isp_awb_dark_region_t;
typedef isp_awb_percentage_region_t isp_awb_saturation_region_t;

typedef struct {
    uint8_t grid_columns;
    uint8_t grid_rows;
    uint8_t reject_underexposed;
    uint8_t reject_saturated;
    /* Daylight, tungsten, fluorescent, IR in bits 0..3. */
    uint8_t illuminant_mask;
    uint16_t min_gain_q8;
    uint16_t max_gain_q8;
    uint8_t screening_present; /* AWB section revision 4 and later. */
    uint8_t screening_enabled;
    uint8_t dark_region_count;
    uint8_t saturation_region_count;
    uint16_t ue_threshold_raw12;
    uint16_t oe_threshold_raw12;
    isp_awb_dark_region_t dark_regions[ISP_AWB_MAX_SCREEN_REGIONS];
    isp_awb_saturation_region_t saturation_regions[ISP_AWB_MAX_SCREEN_REGIONS];
    uint8_t startup_enabled;
    uint16_t startup_gain_q8[3]; /* R/G/B; current WB control requires G=256. */
    uint16_t startup_cct_kelvin;
    uint8_t reference_points_enabled;
    uint8_t distance_enabled;
    uint16_t reference_point_count;
    uint16_t distance_lux_count;
    isp_awb_reference_point_t reference_points[ISP_AWB_MAX_REFERENCE_POINTS];
    isp_awb_distance_lux_region_t distance_lux_regions[ISP_AWB_MAX_DISTANCE_LUX_REGIONS];
    uint8_t illuminant_weight_enabled;
    uint16_t illuminant_lux_count;
    isp_awb_illuminant_lux_region_t illuminant_lux_regions[ISP_AWB_MAX_ILLUMINANT_LUX_REGIONS];
    uint8_t temporal_convergence_present; /* AWB payload revision 8 and later. */
    uint8_t temporal_convergence_enabled;
    uint16_t camera_start_frame_count;
    uint32_t normal_speed_q16_16;
    uint32_t camera_start_speed_q16_16;
} isp_awb_tuning_t;

typedef struct {
    uint32_t version; /* ISP_TUNING_SCHEMA_V1..V5; see isp_bin.h. */
    uint32_t default_profile_id;
    /* Reference AE target in normalized luma units 1..255. */
    uint8_t ae_target_luma;
    /* Convergence fractions, each 0..100 percent. */
    uint8_t ae_speed_percent;
    uint8_t awb_speed_percent;
    isp_static_cfg_t static_cfg;
    isp_aec_tuning_t aec;
    isp_awb_tuning_t awb;
    isp_aec_extended_tuning_t aec_extended; /* Valid for schema 5. */
} isp_tuning_t;

/* Set for each statistics engine that completed a valid, frame-latched result.
 * A set bit means the corresponding sums/counts (or grid/histogram) are valid,
 * even when every measured sum is zero. A zero mask is reserved for the legacy
 * aggregate layout below; it is not a valid normalized-record marker. */
#define ISP_STATS_VALID_AEC_GLOBAL (1u << 0)
#define ISP_STATS_VALID_AEC_ZONES  (1u << 1)
#define ISP_STATS_VALID_AEC_HIST   (1u << 2)
#define ISP_STATS_VALID_AWB_GLOBAL (1u << 3)
#define ISP_STATS_VALID_AWB_ZONES  (1u << 4)
#define ISP_STATS_VALID_AF_GRID    (1u << 5)

#define ISP_AEC_HISTOGRAM_MAX_BINS 64u
#define ISP_STATS_MAX_ZONES (32u * 24u)
#define ISP_AF_GRID_CELLS 16u

/* AEC measures scalar Bayer codes before demosaic. Each accepted R, Gr, Gb or B
 * sample contributes to one aggregate Bayer sum/count for its zone; it does
 * not report three RGB channels. AWB separately reports RGB after Bayer-cell
 * assembly. All values here are normalized linear 8-bit-equivalent intensity
 * (0..255); the backend converts hardware bit depth before accumulation. */
typedef struct {
    uint64_t bayer_sum;
    uint64_t reserved_sum; /* Retains the former second green-plane ABI slot. */
    uint32_t bayer_count;
    uint32_t reserved_count;
    uint32_t sample_count;
    uint32_t underexposed_count;
    uint32_t saturated_count;
} isp_aec_zone_stats_t;

typedef struct {
    uint64_t red_sum;
    uint64_t green_sum;
    uint64_t blue_sum;
    uint32_t red_count;
    uint32_t green_count;
    uint32_t blue_count;
    /* Total observed scalar Bayer samples before qualification. UE/OE count
     * samples S<UE / S>OE in that same population, not qualified RGB counts.
     * Backend must provide real counts; MAS v1.07 AWB CSRs need an extension
     * for these values. Do not copy qualified COUNT into sample_count. */
    uint32_t sample_count;
    uint32_t underexposed_count;
    uint32_t saturated_count;
} isp_awb_zone_stats_t;

/* Canonical decoded statistics passed synchronously to 3A. frame_id/context_id
 * identify the latched hardware result. Statistics storage and all pointers
 * are owned by the backend and remain valid until the 3A callback returns.
 * valid_mask==0 is retained only for legacy aggregate callers; an all-zero
 * legacy record is treated as missing by the reference AEC/AWB algorithms. */
typedef struct {
    uint64_t frame_id;
    /* Latched from AEC/AWB/AF_RESULT_CONTEXT_ID in the hardware reader. */
    uint32_t context_id;
    /* Compatibility aggregate layout is kept first for legacy integrations.
     * With valid_mask==0, mean_luma and RGB fields are 8-bit means (0..255);
     * the historical RGB field names are retained for ABI compatibility. */
    uint8_t mean_luma;
    uint32_t red_sum;
    uint32_t green_sum;
    uint32_t blue_sum;
    uint32_t focus_metric;
    uint32_t valid_mask;
    uint8_t aec_grid_columns;
    uint8_t aec_grid_rows;
    uint8_t awb_grid_columns;
    uint8_t awb_grid_rows;
    uint8_t histogram_bins;
    uint64_t aec_bayer_sum;
    uint64_t aec_reserved_sum; /* Keeps the prior ABI slot; must be zero. */
    uint32_t aec_bayer_count;
    uint32_t aec_sample_count;
    uint32_t aec_underexposed_count;
    uint32_t aec_saturated_count;
    const uint32_t *aec_histogram;
    const isp_aec_zone_stats_t *aec_zones;
    uint32_t aec_zone_count;
    const isp_awb_zone_stats_t *awb_zones;
    uint32_t awb_zone_count;
    uint64_t awb_red_sum;
    uint64_t awb_green_sum;
    uint64_t awb_blue_sum;
    uint32_t awb_red_count;
    uint32_t awb_green_count;
    uint32_t awb_blue_count;
    uint32_t awb_underexposed_count;
    uint32_t awb_saturated_count;
    uint32_t af_grid[ISP_AF_GRID_CELLS];
} isp_stats_t;

typedef struct {
    uint32_t exposure_lines;
    uint32_t analog_gain_q8;
    uint32_t wb_red_q8;
    uint32_t wb_blue_q8;
    uint16_t focus_position;
    uint8_t focus_valid;
} isp_controls_t;

#endif
