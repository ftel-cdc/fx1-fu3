#ifndef ISP_3A_H
#define ISP_3A_H

#include "isp_types.h"

#define ISP_3A_ABI_VERSION_LEGACY 2u
#define ISP_3A_ABI_VERSION 3u

#define ISP_3A_DEBUG_VALID_EXPOSURE_INDEX (1u << 0)
#define ISP_3A_DEBUG_VALID_LUX_INDEX      (1u << 1)
#define ISP_3A_DEBUG_VALID_CCT            (1u << 2)
#define ISP_3A_DEBUG_VALID_AWB_SCREENING  (1u << 3)
#define ISP_3A_DEBUG_CCT_INITIAL         (1u << 4)

typedef enum {
    ISP_AWB_STAT_INVALID = 0,
    ISP_AWB_STAT_VALID,
    ISP_AWB_STAT_DARK,
    ISP_AWB_STAT_SAT,
    ISP_AWB_STAT_ZERO_WEIGHT
} isp_awb_stat_class_t;

typedef struct {
    uint32_t total_stats_count;
    uint32_t valid_stats_count;
    uint32_t dark_stats_count;
    uint32_t sat_stats_count;
    uint32_t invalid_stats_count;
    uint32_t zero_weight_stats_count;
} isp_awb_screening_result_t;

typedef struct {
    int32_t signed_distance_q16_16;
    int32_t cct_q16_16; /* Local projection estimate, not a frame CCT decision. */
    uint32_t weight_q16_16;
    uint32_t projection_q16_16; /* Clamped segment parameter t in [0,65536]. */
    uint16_t reference_start_index;
    uint16_t reference_end_index;
} isp_awb_distance_result_t;

/* Nearest enabled reference segment in (R/G,B/G); right side of the
 * high-to-low-CCT locus is positive. Endpoint CCT is interpolated in Kelvin.
 * This provides a per-ROI geometric CCT for the distance table, not a calibrated
 * frame illuminant estimate. All math is fixed point, no allocation or libm. */
isp_status_t isp_awb_distance_weight(const isp_awb_zone_stats_t *zone,
                    const isp_awb_tuning_t *tuning, int32_t lux_index_q16_16,
                    isp_awb_distance_result_t *result);
isp_status_t isp_awb_distance_validate(const isp_awb_tuning_t *tuning);

typedef struct {
    isp_awb_distance_result_t distance;
    uint32_t illuminant_weight_q16_16;
    uint32_t combined_weight_q16_16;
} isp_awb_roi_weight_result_t;

/* Shared per-ROI CCT from both R/G and B/G. Final relative multiplier is
 * distance weight * illuminant weight, with unity for each disabled stage.
 * The frame CCT decision is independent of this per-ROI lookup. */
isp_status_t isp_awb_roi_weight(const isp_awb_zone_stats_t *zone,
                    const isp_awb_tuning_t *tuning, int32_t lux_index_q16_16,
                    isp_awb_roi_weight_result_t *result);

/* Optional product AEC/AWB outputs used by frame IQ triggers and debug.
 * exposure_index is the integer Exposure Index corresponding to the controls
 * effective on the measured frame, not an exposure-line count. If Lux is
 * omitted but exposure_index is valid, SDK derives Lux Index
 * from frame luma and the AEC target. CCT comes from an AWB estimator, or
 * startup tuning while ISP_3A_DEBUG_CCT_INITIAL is set. A startup seed is
 * not a measured CCT. A value is meaningful only when its valid bit is set. */
typedef struct {
    uint32_t valid_mask;
    uint32_t exposure_index;
    int32_t lux_index_q16_16;
    uint32_t cct_kelvin;
    isp_awb_screening_result_t awb_screening;
} isp_3a_debug_result_t;

typedef isp_status_t (*isp_3a_process_debug_fn)(
    void *user, const isp_stats_t *stats, const isp_sensor_limits_t *limits,
    const isp_tuning_t *tuning, isp_controls_t *controls,
    isp_3a_debug_result_t *debug_result);

/* A product 3A static library can replace the reference AE/AWB implementation.
 * Called from worker context, once per stats frame, never from IRQ. ABI v2's
 * original process-only layout is accepted for existing linked integrations. */
typedef struct {
    uint32_t abi_version;
    void *user;
    isp_status_t (*process)(void *user, const isp_stats_t *stats,
                             const isp_sensor_limits_t *limits,
                             const isp_tuning_t *tuning,
                             isp_controls_t *controls);
    /* ABI v3 optional replacement for process. It returns the same controls
     * and may additionally report algorithm-owned exposure/Lux/CCT values. */
    isp_3a_process_debug_fn process_with_debug;
} isp_3a_ops_t;

/* Reference AEC history, owned by one stream/worker. Zero-initialize at stream
 * start and reset when tuning or the statistics source/mode changes. */
typedef struct {
    uint8_t target_filter_initialized;
    uint32_t filtered_target_q16_16;
    uint8_t base_target_initialized;
    uint8_t previous_base_target;
    uint8_t lux_reference_target; /* Target actually used for the latest Lux. */
    uint8_t have_previous_lux;
    int32_t previous_lux_q16_16;
    int32_t metering_lux_q16_16;
    uint16_t bright_adjusted_roi_count;
    uint16_t dark_adjusted_roi_count;
    /* Latest valid measurement and target stages for diagnostics. */
    uint32_t current_luma;
    uint32_t base_luma_target_q16_16;
    uint32_t histogram_desired_target_q16_16;
    uint32_t final_luma_target_q16_16;
    uint32_t sat_position_pushup_q16_16;
    uint32_t sat_position_pushdown_q16_16;
    uint8_t histogram_used;
    uint8_t histogram_target_limited;
} isp_aec_state_t;

void isp_ae_update_for_mode_stateful(const isp_stats_t *stats,
                                     const isp_sensor_mode_t *mode,
                                     const isp_tuning_t *tuning,
                                     isp_controls_t *controls,
                                     isp_aec_state_t *state,
                                     isp_3a_debug_result_t *debug_result);

/* Apply revision-5 startup EI through the exposure table and anti-banding.
 * Older payloads leave controls unchanged. WB/focus fields are preserved. */
isp_status_t isp_ae_startup_controls(const isp_sensor_mode_t *mode,
                                     const isp_tuning_t *tuning,
                                     isp_controls_t *controls);

void isp_ae_update(const isp_stats_t *stats, const isp_sensor_limits_t *limits,
                   const isp_tuning_t *tuning, isp_controls_t *controls);
/* Return AEC current luma after average/center/spot and bright/dark weighting.
 * UE/OE counters are diagnostic only; no payload enables ROI screening. The
 * result is normalized 8-bit-equivalent Bayer luma; ISP_EAGAIN means no usable
 * AEC statistics were supplied. */
isp_status_t isp_ae_measure_current_luma(const isp_stats_t *stats,
                                         const isp_tuning_t *tuning,
                                         uint32_t *current_luma);
/* Same measurement with an explicit Lux trigger for bright/dark ROI tuning.
 * The stream uses previous-frame Lux, or actual startup EI on its first frame,
 * so metering does not introduce a second Lux solve within the same frame. */
isp_status_t isp_ae_measure_current_luma_for_lux(const isp_stats_t *stats,
                                         const isp_tuning_t *tuning,
                                         int32_t metering_lux_q16_16,
                                         uint32_t *current_luma);
/* Map shutter lines and analog gain to the authored Exposure Index axis.
 * This works at startup from initial controls; Lux Index additionally needs
 * measured frame luma. The result is signed Q16.16, or ISP_EAGAIN when the
 * schema-5 knee table/timing cannot define an index. */
isp_status_t isp_ae_exposure_index_for_controls(
    const isp_sensor_mode_t *mode, const isp_tuning_t *tuning,
    const isp_controls_t *controls, int32_t *index_q16_16);
/* Reference AEC derives normalized Bayer means per ROI, applies the configured
 * spatial metering table and bright/dark factors to obtain current luma, then updates sensor exposure
 * and gain. With schema-5 knees, the desired time*gain product selects a knee
 * segment; that segment's lower-knee priority varies time or gain first up to
 * the upper anchor, subject to sensor limits and shutter quantization.
 * Exposure output is integration lines and analog gain is Q8 (256=1x).
 * Missing AEC data or invalid tuning/limits leaves controls unchanged. */
void isp_ae_update_for_mode(const isp_stats_t *stats,
                            const isp_sensor_mode_t *mode,
                            const isp_tuning_t *tuning,
                            isp_controls_t *controls);
/* Like isp_ae_update_for_mode, with the Exposure Index and Lux Index of the
 * measured source frame. `controls` must be the controls effective on that
 * frame on entry; on return it contains the next requested controls.
 * This stateless entry applies histogram adjustment without temporal history;
 * use isp_ae_update_for_mode_stateful for target filtering and previous-base
 * target history. With revision 5 this stateless API seeds every call with
 * lumaTargetStart, so it cannot implement the stream's multi-frame flow. */
void isp_ae_update_for_mode_debug(const isp_stats_t *stats,
                                  const isp_sensor_mode_t *mode,
                                  const isp_tuning_t *tuning,
                                  isp_controls_t *controls,
                                  isp_3a_debug_result_t *debug_result);
/* Reference AWB uses 8-bit linear RGB stats before WB. It outputs red/blue
 * gains in Q8 (256=1x), clamped by tuning to 128..1024; missing usable stats
 * leaves the current WB controls unchanged. For ROI stats, compute the
 * distance*illuminant weighted mean (R/G,B/G), then take its reciprocals for
 * target R/B gains with G=1. Limits precede temporal convergence; no scene
 * analyzer confidence or decision aggregator is applied. */
void isp_awb_update(const isp_stats_t *stats, const isp_tuning_t *tuning,
                    isp_controls_t *controls);
/* Apply startup WB before the first captured frame. Disabled startup leaves
 * controls unchanged. Preserves exposure/gain/focus; green stays at unity. */
isp_status_t isp_awb_startup_controls(const isp_tuning_t *tuning,
                                     isp_controls_t *controls);
/* Lux-selected screening: dark is UE_count/total_observed_count and saturation
 * is OE_count/total_observed_count, not RGB means or qualified denominators.
 * Exact threshold equality is retained. Legacy revision-2 behavior is kept
 * only when screening_present is zero. The wrapper above uses Lux Index 0. */
void isp_awb_update_for_lux_debug(const isp_stats_t *stats,
                    const isp_tuning_t *tuning, isp_controls_t *controls,
                    int32_t lux_index_q16_16, isp_awb_screening_result_t *result);
typedef struct {
    uint64_t first_frame_id;
    uint8_t have_first_frame;
} isp_awb_state_t;

/* Temporal convergence: disabled applies a valid target directly; enabled
 * blends target/previous R/B gains with startup speed, then normal speed.
 * Missing a usable AWB target holds the previous gains in either mode.
 * Zero at each stream start. Startup lasts camera_start_frame_count measured
 * frame IDs from the first accepted stats frame, including rejected AWB ROIs.
 * The SDK commits this state only after queue_frame succeeds. A NULL state
 * uses normal speed without startup history, as do the wrappers above. */
void isp_awb_update_for_lux_stateful(const isp_stats_t *stats,
                    const isp_tuning_t *tuning, isp_controls_t *controls,
                    int32_t lux_index_q16_16, isp_awb_state_t *state,
                    isp_awb_screening_result_t *result);
/* Also reports frame CCT by projecting the final weighted ROI R/G,B/G point
 * onto the reference locus. This is the current target CCT before WB gain
 * clipping/temporal convergence, not an average of individual ROI CCTs.
 * No usable ROI target or reference segment leaves CCT fields unchanged, so
 * the SDK can retain its last CCT (startup seed until the first estimate).
 * Preserves AEC debug fields. The SDK queues CCT and WB for the same frame. */
void isp_awb_update_for_lux_stateful_debug(const isp_stats_t *stats,
                    const isp_tuning_t *tuning, isp_controls_t *controls,
                    int32_t lux_index_q16_16, isp_awb_state_t *state,
                    isp_3a_debug_result_t *debug);
/* Dark/Sat filtering followed by distance * illuminant weight, in raster order.
 * Zero-weight ROIs have their own class/counter. No allocation. A NULL
 * classes pointer requests counts only. Returns EAGAIN without zone data. */
isp_status_t isp_awb_screen_stats(const isp_stats_t *stats,
                    const isp_awb_tuning_t *tuning, int32_t lux_index_q16_16,
                    isp_awb_screening_result_t *result,
                    uint8_t *classes, uint32_t capacity);
isp_status_t isp_awb_screening_validate(const isp_awb_tuning_t *tuning);

/* Convert an integer Exposure Index (0..32767) and measured/target luma
 * (1..255, same 8-bit domain) to the signed Q16.16 Lux Index used by IQ
 * triggers. Returns EINVAL for zero/out-of-range input or a null output. */
isp_status_t isp_3a_compute_lux_index_q16_16(uint32_t exposure_index,
                                             uint32_t frame_luma,
                                             uint32_t luma_target,
                                             int32_t *lux_index_q16_16);

/* Backend stats reader maps one latched CSR/DMA result into these decoded
 * accumulators. This is not the raw hardware packet/CSR format. The generic
 * normalizer below validates this structure and exposes the canonical
 * isp_stats_t contract to 3A; register/packet decoding belongs in the backend.
 *
 * Units/count contract:
 * - AEC accumulates all accepted scalar Bayer samples (R/Gr/Gb/B) into one
 *   normalized linear 8-bit-equivalent sum/count per frame and zone. It does
 *   not return RGB channels; AWB owns RGB statistics. The backend converts
 *   hardware bit depth before accumulation. Each count is its sum's denominator.
 * - Every sum must be <= count*255 (zero count requires zero sum). AEC/AWB
 *   zone clipping counters use zone.sample_count and cannot exceed it.
 * - AEC Bayer histogram has exactly ISP_AEC_HISTOGRAM_MAX_BINS count bins.
 * - Grid dimensions are columns/rows; valid zone count must equal their product.
 * - AF grid contains 16 implementation-defined non-negative contrast metrics.
 *
 * `valid_mask` bits are independent. A valid black frame uses the relevant bit
 * and non-zero sample counts with zero sums. No valid engines and no luma
 * samples is rejected. */
typedef struct {
    uint64_t frame_id;
    uint32_t context_id;
    uint32_t sample_count;
    uint64_t luma_sum;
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
    uint64_t aec_reserved_sum;
    uint32_t aec_bayer_count;
    uint32_t aec_reserved_count;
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
} isp_3a_stats_accum_t;

/* Validate and normalize decoded accumulator values; does not read MMIO or
 * parse raw DMA bytes. Returns EINVAL for malformed or wholly absent input.
 * On success, mean_luma is floor(luma_sum/sample_count), or zero when no luma
 * samples are supplied. The output keeps input-owned zone/histogram pointers. */
isp_status_t isp_3a_stats_normalize(const isp_3a_stats_accum_t *input,
                                    isp_stats_t *out);

#endif
