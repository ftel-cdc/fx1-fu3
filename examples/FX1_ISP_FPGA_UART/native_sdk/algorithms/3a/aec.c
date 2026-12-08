#include "isp/isp_3a.h"
#include "isp/isp_trigger_interpolation.h"
#include <stddef.h>

#define AEC_LOG_Q24_2 11629080LL
#define AEC_LOG_Q24_1_03 495914LL
#define AEC_Q30_ONE 1073741824ULL

static uint32_t clamp_u32(uint64_t value, uint32_t low, uint32_t high)
{
    if (value < low) return low;
    if (value > high) return high;
    return (uint32_t)value;
}

static const uint16_t *metering_weights(const isp_tuning_t *tuning)
{
    const isp_aec_extended_tuning_t *extended = &tuning->aec_extended;
    if (!extended->valid) return NULL;
    switch (extended->metering_mode) {
    case ISP_AEC_METERING_AVERAGE: return extended->average_weights_q0_15;
    case ISP_AEC_METERING_CENTER_WEIGHTED: return extended->center_weights_q0_15;
    case ISP_AEC_METERING_SPOT: return extended->spot_weights_q0_15;
    default: return NULL;
    }
}

static uint32_t zone_weight_index(const isp_stats_t *stats, uint32_t zone_index)
{
    uint32_t columns = stats->aec_grid_columns;
    uint32_t rows = stats->aec_grid_rows;
    uint32_t column = zone_index % columns;
    uint32_t row = zone_index / columns;
    /* Sample the 16x16 authored table at each stats ROI's center. On the
     * configured 16x16 grid this is an exact row-major 1:1 mapping. */
    uint32_t weight_column = ((2u * column + 1u) * 16u) / (2u * columns);
    uint32_t weight_row = ((2u * row + 1u) * 16u) / (2u * rows);
    if (weight_column > 15u) weight_column = 15u;
    if (weight_row > 15u) weight_row = 15u;
    return weight_row * 16u + weight_column;
}

static uint32_t region_lerp(uint32_t a, uint32_t b, uint32_t distance, uint32_t span)
{
    return isp_trigger_lerp_u32(a, b, isp_trigger_fraction_q16(distance, span));
}

static int bright_dark_region_for_lux(const isp_aec_extended_tuning_t *extended,
                                      int32_t lux, isp_aec_bright_dark_region_t *out)
{
    uint32_t i;
    /* Existing payloads retain their original measurement semantics. */
    if (!extended->valid || extended->revision < 5u ||
        (!extended->bright_regions_enabled && !extended->dark_regions_enabled) ||
        !extended->bright_dark_region_count ||
        extended->bright_dark_region_count > ISP_AEC_MAX_BRIGHT_DARK_REGIONS) return 0;
    *out = extended->bright_dark_regions[0];
    if (lux <= out->lux_index_max_q16_16) return 1;
    for (i = 1u; i < extended->bright_dark_region_count; ++i) {
        const isp_aec_bright_dark_region_t *next = &extended->bright_dark_regions[i];
        if (lux < next->lux_index_min_q16_16) {
            uint32_t distance = (uint32_t)((int64_t)lux - out->lux_index_max_q16_16);
            uint32_t span = (uint32_t)((int64_t)next->lux_index_min_q16_16 - out->lux_index_max_q16_16);
#define REGION_LERP(field) out->field = region_lerp(out->field, next->field, distance, span)
            REGION_LERP(bright_luma_min_q16_16);
            REGION_LERP(bright_luma_max_q16_16);
            REGION_LERP(dark_luma_min_q16_16);
            REGION_LERP(dark_luma_max_q16_16);
            REGION_LERP(bright_weight_scale_q16_16);
            REGION_LERP(dark_weight_scale_q16_16);
#undef REGION_LERP
            return 1;
        }
        *out = *next;
        if (lux <= out->lux_index_max_q16_16) return 1;
    }
    return 1;
}

static uint32_t brightness_factor(uint32_t mean, uint32_t low, uint32_t high,
                                   uint32_t adjustment, int dark)
{
    uint32_t amount;
    /* Collapsed pairs become a strict brightness threshold; equality is neutral. */
    if (low == high)
        return (dark ? mean < low : mean > high) ? adjustment : 65536u;
    if (mean <= low) return dark ? adjustment : 65536u;
    if (mean >= high) return dark ? 65536u : adjustment;
    amount = dark ? high - mean : mean - low;
    return region_lerp(65536u, adjustment, amount, high - low);
}

static int bright_candidate(const isp_aec_extended_tuning_t *config,
                            const isp_aec_bright_dark_region_t *region,
                            uint32_t table_weight, uint32_t mean)
{
    return config->bright_regions_enabled &&
        table_weight >= config->minimum_table_weight_for_bright_q0_15 &&
        mean > region->bright_luma_min_q16_16;
}

static int dark_candidate(const isp_aec_extended_tuning_t *config,
                          const isp_aec_bright_dark_region_t *region,
                          uint32_t table_weight, uint32_t mean)
{
    return config->dark_regions_enabled &&
        table_weight >= config->minimum_table_weight_for_dark_q0_15 &&
        mean < region->dark_luma_max_q16_16;
}

/* Budget is a fraction of the full grid, not of the candidate population.
 * Retain extreme brightness bins first; equal rounded means use row-major order.
 * Two 256-entry count arrays keep scratch memory bounded (~1 KiB at 768 ROIs). */
static void trim_roi_budget(uint16_t counts[256], uint32_t budget, int dark)
{
    uint32_t i;
    for (i = 0u; i < 256u; ++i) {
        uint32_t bin = dark ? i : 255u - i;
        if (counts[bin] > budget) counts[bin] = (uint16_t)budget;
        budget -= counts[bin];
    }
}

static int measured_luma(const isp_stats_t *stats, const isp_tuning_t *tuning,
                         int32_t metering_lux, uint32_t *measured,
                         uint16_t *bright_count, uint16_t *dark_count)
{
    const uint16_t *weights = metering_weights(tuning);
    uint32_t i;
    if (bright_count) *bright_count = 0u;
    if (dark_count) *dark_count = 0u;
    if (!stats->valid_mask) {
        /* Legacy aggregate records have no validity bit. Treat an all-zero
         * legacy record as missing input; represent a measured black frame
         * with explicit AEC validity and non-zero sample counts instead. */
        if (!stats->mean_luma) return 0;
        *measured = stats->mean_luma;
        return 1;
    }
    if (!(stats->valid_mask & (ISP_STATS_VALID_AEC_GLOBAL |
                               ISP_STATS_VALID_AEC_ZONES |
                               ISP_STATS_VALID_AEC_HIST))) return 0;

    if ((stats->valid_mask & ISP_STATS_VALID_AEC_ZONES) && stats->aec_zones) {
        uint32_t count = stats->aec_zone_count;
        if (count > ISP_STATS_MAX_ZONES) count = ISP_STATS_MAX_ZONES;
        if (!stats->aec_grid_columns || !stats->aec_grid_rows ||
            (uint32_t)stats->aec_grid_columns * stats->aec_grid_rows != count)
            return 0;
        {
            const isp_aec_extended_tuning_t *extended = &tuning->aec_extended;
            isp_aec_bright_dark_region_t region;
            uint16_t bright_bins[256] = {0}, dark_bins[256] = {0};
            int dynamic = bright_dark_region_for_lux(extended, metering_lux, &region);
            uint64_t weighted_sum = 0u, total_weight = 0u;
            if (dynamic) {
                for (i = 0u; i < count; ++i) {
                    const isp_aec_zone_stats_t *zone = &stats->aec_zones[i];
                    uint32_t table_weight = weights ? weights[zone_weight_index(stats, i)] : 32768u;
                    uint32_t mean, bin;
                    if (!zone->bayer_count || !table_weight) continue;
                    mean = (uint32_t)((zone->bayer_sum * 65536u) / zone->bayer_count);
                    bin = clamp_u32(((uint64_t)mean + 32768u) >> 16u, 0u, 255u);
                    if (bright_candidate(extended, &region, table_weight, mean)) ++bright_bins[bin];
                    if (dark_candidate(extended, &region, table_weight, mean)) ++dark_bins[bin];
                }
                trim_roi_budget(bright_bins,
                    count * (uint32_t)extended->maximum_stats_fraction_for_bright_q0_15 / 32768u, 0);
                trim_roi_budget(dark_bins,
                    count * (uint32_t)extended->maximum_stats_fraction_for_dark_q0_15 / 32768u, 1);
            }
            for (i = 0; i < count; ++i) {
                const isp_aec_zone_stats_t *zone = &stats->aec_zones[i];
                uint32_t weight = weights ? weights[zone_weight_index(stats, i)] : 32768u;
                uint32_t zone_luma, table_weight = weight;
                if (!zone->bayer_count || !weight)
                    continue;
                zone_luma = (uint32_t)((zone->bayer_sum + zone->bayer_count / 2u) /
                                       zone->bayer_count);
                if (dynamic) {
                    uint32_t mean = (uint32_t)((zone->bayer_sum * 65536u) / zone->bayer_count);
                    uint32_t bin = zone_luma > 255u ? 255u : zone_luma;
                    if (bright_candidate(extended, &region, table_weight, mean) && bright_bins[bin]) {
                        uint32_t factor = brightness_factor(mean, region.bright_luma_min_q16_16,
                            region.bright_luma_max_q16_16, region.bright_weight_scale_q16_16, 0);
                        --bright_bins[bin];
                        weight = (uint32_t)(((uint64_t)weight * factor + 32768u) >> 16u);
                        if (bright_count) ++*bright_count;
                    }
                    if (dark_candidate(extended, &region, table_weight, mean) && dark_bins[bin]) {
                        uint32_t factor = brightness_factor(mean, region.dark_luma_min_q16_16,
                            region.dark_luma_max_q16_16, region.dark_weight_scale_q16_16, 1);
                        --dark_bins[bin];
                        weight = (uint32_t)(((uint64_t)weight * factor + 32768u) >> 16u);
                        if (dark_count) ++*dark_count;
                    }
                }
                weighted_sum += (uint64_t)zone_luma * weight;
                total_weight += weight;
            }
            if (total_weight) {
                *measured = (uint32_t)((weighted_sum + total_weight / 2u) /
                                       total_weight);
                return 1;
            }
        }
        /* Do not reintroduce zero-weight ROIs through global/hist fallback.
         * No usable ROI means hold exposure until a usable measurement arrives. */
        if (tuning->aec_extended.valid && tuning->aec_extended.revision >= 5u &&
            (tuning->aec_extended.bright_regions_enabled || tuning->aec_extended.dark_regions_enabled))
            return 0;
    }

    if ((stats->valid_mask & ISP_STATS_VALID_AEC_GLOBAL) &&
        stats->aec_bayer_count != 0u) {
        *measured = (uint32_t)((stats->aec_bayer_sum +
                                stats->aec_bayer_count / 2u) /
                               stats->aec_bayer_count);
        return 1;
    }

    if ((stats->valid_mask & ISP_STATS_VALID_AEC_HIST) && stats->aec_histogram &&
        stats->histogram_bins != 0u) {
        uint32_t bins = stats->histogram_bins;
        uint64_t total = 0u, samples = 0u;
        if (bins > ISP_AEC_HISTOGRAM_MAX_BINS) bins = ISP_AEC_HISTOGRAM_MAX_BINS;
        for (i = 0; i < bins; ++i) {
            uint32_t bin_count = stats->aec_histogram[i];
            uint32_t center = bins == 64u ? i * 4u + 2u :
                (uint32_t)(((uint64_t)(2u * i + 1u) * 256u) / (2u * bins));
            total += (uint64_t)center * bin_count;
            samples += bin_count;
        }
        if (samples) {
            *measured = (uint32_t)(total / samples);
            return 1;
        }
    }
    if (stats->mean_luma) {
        *measured = stats->mean_luma;
        return 1;
    }
    return 0;
}

isp_status_t isp_ae_measure_current_luma(const isp_stats_t *stats,
                                         const isp_tuning_t *tuning,
                                         uint32_t *current_luma)
{
    if (!stats || !tuning || !current_luma) return ISP_EINVAL;
    return isp_ae_measure_current_luma_for_lux(stats, tuning,
        tuning->aec_extended.startup_enabled ? tuning->aec_extended.start_exposure_index_q16_16 : 0,
        current_luma);
}

isp_status_t isp_ae_measure_current_luma_for_lux(const isp_stats_t *stats,
                                         const isp_tuning_t *tuning,
                                         int32_t metering_lux_q16_16,
                                         uint32_t *current_luma)
{
    if (!stats || !tuning || !current_luma) return ISP_EINVAL;
    return measured_luma(stats, tuning, metering_lux_q16_16, current_luma, NULL, NULL) ? ISP_OK : ISP_EAGAIN;
}

/* Exposure Index advances by one for each 1.03x exposure change. Calculate it
 * from the controls confirmed for the measured frame, never from the request
 * being prepared for a later frame. */
static int64_t log_u64_q24(uint64_t value)
{
    uint32_t exponent = 0u, denominator;
    uint64_t probe = value, normalized, z, z2, term, sum;
    while (probe > 1u) { probe >>= 1u; ++exponent; }
    normalized = exponent >= 30u ? value >> (exponent - 30u) :
        value << (30u - exponent);
    z = ((normalized - AEC_Q30_ONE) << 30u) /
        (normalized + AEC_Q30_ONE);
    z2 = (z * z + (1ULL << 29u)) >> 30u;
    term = sum = z;
    for (denominator = 3u; denominator <= 19u; denominator += 2u) {
        term = (term * z2 + (1ULL << 29u)) >> 30u;
        sum += (term + denominator / 2u) / denominator;
    }
    return (int64_t)((2u * sum + 32u) >> 6u) +
        (int64_t)exponent * AEC_LOG_Q24_2;
}

static uint64_t knee_exposure_product(const isp_aec_exposure_knee_t *knee)
{
    uint32_t gain_q8 = (knee->gain_q16_16 + 128u) >> 8u;
    if (!knee->exposure_time_ns || !gain_q8 ||
        knee->exposure_time_ns > UINT64_MAX / gain_q8) return 0u;
    return knee->exposure_time_ns * gain_q8;
}

static int current_exposure_index(const isp_sensor_mode_t *mode,
                                  const isp_aec_extended_tuning_t *extended,
                                  const isp_controls_t *controls,
                                  int32_t *index_q16_16)
{
    const isp_aec_exposure_knee_t *knees = extended->exposure_knees;
    uint64_t line_time_ns, first_product, last_product, previous_product;
    uint64_t actual_product;
    int64_t delta_q16, result;
    uint32_t i;
    if (!extended->valid || extended->exposure_knee_count < 2u ||
        extended->exposure_knee_count > ISP_AEC_MAX_EXPOSURE_KNEES ||
        !mode->line_length_pck || !mode->pixel_clock_hz ||
        !controls->exposure_lines || !controls->analog_gain_q8) return 0;
    line_time_ns = ((uint64_t)mode->line_length_pck * 1000000000u +
                    mode->pixel_clock_hz / 2u) / mode->pixel_clock_hz;
    if (!line_time_ns) return 0;
    first_product = knee_exposure_product(&knees[0]);
    if (!first_product) return 0;
    previous_product = first_product;
    for (i = 1u; i < extended->exposure_knee_count; ++i) {
        uint64_t product = knee_exposure_product(&knees[i]);
        if (product <= previous_product ||
            knees[i].exposure_index_q16_16 <= knees[i - 1u].exposure_index_q16_16)
            return 0;
        previous_product = product;
    }
    last_product = previous_product;
    if (line_time_ns > UINT64_MAX / controls->exposure_lines) return 0;
    actual_product = line_time_ns * controls->exposure_lines;
    if (actual_product > UINT64_MAX / controls->analog_gain_q8) return 0;
    actual_product *= controls->analog_gain_q8;
    if (actual_product <= first_product) {
        *index_q16_16 = knees[0].exposure_index_q16_16;
        return *index_q16_16 >= 0;
    }
    if (actual_product >= last_product) {
        *index_q16_16 = knees[extended->exposure_knee_count - 1u].exposure_index_q16_16;
        return *index_q16_16 >= 0;
    }
    previous_product = first_product;
    for (i = 1u; i < extended->exposure_knee_count; ++i) {
        uint64_t product = knee_exposure_product(&knees[i]);
        if (actual_product < product) break;
        previous_product = product;
    }
    delta_q16 = ((log_u64_q24(actual_product) -
                  log_u64_q24(previous_product)) * 65536LL +
                 AEC_LOG_Q24_1_03 / 2) / AEC_LOG_Q24_1_03;
    result = (int64_t)knees[i - 1u].exposure_index_q16_16 + delta_q16;
    if (result > knees[i].exposure_index_q16_16)
        result = knees[i].exposure_index_q16_16;
    if (result < 0 || result > INT32_MAX) return 0;
    *index_q16_16 = (int32_t)result;
    return 1;
}

isp_status_t isp_ae_exposure_index_for_controls(
    const isp_sensor_mode_t *mode, const isp_tuning_t *tuning,
    const isp_controls_t *controls, int32_t *index_q16_16)
{
    if (!mode || !tuning || !controls || !index_q16_16) return ISP_EINVAL;
    return current_exposure_index(mode, &tuning->aec_extended, controls,
                                  index_q16_16) ? ISP_OK : ISP_EAGAIN;
}

static uint8_t target_for_lux(const isp_aec_extended_tuning_t *extended,
                              int32_t lux_q16_16)
{
    const isp_aec_lux_target_region_t *regions = extended->lux_target_regions;
    uint32_t i;
    if (!extended->lux_target_region_count ||
        extended->lux_target_region_count > ISP_AEC_MAX_LUX_TARGET_REGIONS)
        return 0u;
    if (lux_q16_16 <= regions[0].lux_index_max_q16_16)
        return regions[0].luma_target;
    for (i = 1u; i < extended->lux_target_region_count; ++i) {
        const isp_aec_lux_target_region_t *before = &regions[i - 1u];
        const isp_aec_lux_target_region_t *after = &regions[i];
        if (lux_q16_16 < after->lux_index_min_q16_16) {
            return (uint8_t)isp_trigger_lerp_u32_at(before->luma_target,
                after->luma_target, lux_q16_16, before->lux_index_max_q16_16,
                after->lux_index_min_q16_16);
        }
        if (lux_q16_16 <= after->lux_index_max_q16_16)
            return after->luma_target;
    }
    return regions[extended->lux_target_region_count - 1u].luma_target;
}

static void histogram_region_for_lux(const isp_aec_extended_tuning_t *extended,
                                     int32_t lux, isp_aec_histogram_region_t *out)
{
    uint32_t i;
    *out = extended->histogram_regions[0];
    if (lux <= out->lux_index_max_q16_16) return;
    for (i = 1u; i < extended->histogram_region_count; ++i) {
        const isp_aec_histogram_region_t *next = &extended->histogram_regions[i];
        if (lux < next->lux_index_min_q16_16) {
            uint32_t distance = (uint32_t)((int64_t)lux - out->lux_index_max_q16_16);
            uint32_t span = (uint32_t)((int64_t)next->lux_index_min_q16_16 - out->lux_index_max_q16_16);
#define HIST_LERP(field) out->field = region_lerp(out->field, next->field, distance, span)
            HIST_LERP(min_target_adjust_ratio_q16_16);
            HIST_LERP(max_target_adjust_ratio_q16_16);
            HIST_LERP(hist_sat_low_ref_q16_16);
            HIST_LERP(hist_sat_high_ref_q16_16);
#undef HIST_LERP
            out->pushup_start_q0_15 = (uint16_t)region_lerp(out->pushup_start_q0_15, next->pushup_start_q0_15, distance, span);
            out->pushup_end_q0_15 = (uint16_t)region_lerp(out->pushup_end_q0_15, next->pushup_end_q0_15, distance, span);
            out->pushdown_start_q0_15 = (uint16_t)region_lerp(out->pushdown_start_q0_15, next->pushdown_start_q0_15, distance, span);
            out->pushdown_end_q0_15 = (uint16_t)region_lerp(out->pushdown_end_q0_15, next->pushdown_end_q0_15, distance, span);
            return;
        }
        *out = *next;
        if (lux <= out->lux_index_max_q16_16) return;
    }
}

/* Rank bands are measured from the bright end. Q15 rank units retain partial
 * bin populations, rather than selecting whole bins at percentile boundaries. */
static int histogram_tail_position(const uint32_t *histogram, uint64_t total,
                                   uint16_t start, uint16_t end, uint32_t *position)
{
    uint64_t first = total * start, last = total * end;
    uint64_t cursor = 0u, mass = 0u, weighted = 0u;
    uint32_t i = 64u;
    if (start >= end || end > 32768u) return 0;
    while (i) {
        uint64_t next, lo, hi;
        --i;
        next = cursor + (uint64_t)histogram[i] * 32768u;
        lo = cursor > first ? cursor : first;
        hi = next < last ? next : last;
        if (hi > lo) {
            mass += hi - lo;
            weighted += (hi - lo) * (i * 4u + 2u);
        }
        cursor = next;
        if (cursor >= last) break;
    }
    if (!mass) return 0;
    /* total <= UINT32_MAX bounds mass below 2^47 and avoids overflow in
     * fractional Q16 division even for malformed oversized input frames. */
    *position = (uint32_t)((weighted / mass) * 65536u +
                           ((weighted % mass) * 65536u) / mass);
    return 1;
}

static uint32_t histogram_target(const isp_stats_t *stats, const isp_tuning_t *tuning,
                                 uint32_t measured, uint32_t base_target,
                                 uint8_t have_lux, int32_t lux,
                                 isp_aec_state_t *state)
{
    const isp_aec_extended_tuning_t *extended = &tuning->aec_extended;
    isp_aec_histogram_region_t region;
    uint32_t base = base_target * 65536u, desired, final, low, high;
    uint32_t pushup, pushdown, i;
    uint64_t total = 0u, increase, highlight_limit, candidate;
    if (state) {
        state->current_luma = measured;
        state->base_luma_target_q16_16 = base;
        state->histogram_desired_target_q16_16 = base;
        state->final_luma_target_q16_16 = base;
        state->histogram_used = state->histogram_target_limited = 0u;
        state->sat_position_pushup_q16_16 = state->sat_position_pushdown_q16_16 = 0u;
    }
    if (!have_lux || !measured || !extended->valid || !extended->histogram_enabled ||
        !extended->histogram_region_count ||
        extended->histogram_region_count > ISP_AEC_MAX_LUX_TARGET_REGIONS ||
        extended->histogram_target_filter_factor_q16_16 >= 65536u ||
        !(stats->valid_mask & ISP_STATS_VALID_AEC_HIST) ||
        !stats->aec_histogram || stats->histogram_bins != 64u) goto base_only;
    for (i = 0u; i < 64u; ++i) total += stats->aec_histogram[i];
    if (!total || total > UINT32_MAX) goto base_only;
    histogram_region_for_lux(extended, lux, &region);
    if (!histogram_tail_position(stats->aec_histogram, total,
            region.pushup_start_q0_15, region.pushup_end_q0_15, &pushup) ||
        !histogram_tail_position(stats->aec_histogram, total,
            region.pushdown_start_q0_15, region.pushdown_end_q0_15, &pushdown) ||
        !pushup || !pushdown) goto base_only;
    increase = ((uint64_t)measured * region.hist_sat_low_ref_q16_16 * 65536u) / pushup;
    highlight_limit = ((uint64_t)measured * region.hist_sat_high_ref_q16_16 * 65536u) / pushdown;
    candidate = base;
    if (highlight_limit < base) candidate = highlight_limit;
    else if (increase > base) candidate = increase < highlight_limit ? increase : highlight_limit;
    low = clamp_u32((uint64_t)base_target * region.min_target_adjust_ratio_q16_16,
                     65536u, 255u * 65536u);
    high = clamp_u32((uint64_t)base_target * region.max_target_adjust_ratio_q16_16,
                      low, 255u * 65536u);
    desired = clamp_u32(candidate, low, high);
    final = desired;
    if (state) {
        uint32_t alpha = extended->histogram_target_filter_factor_q16_16;
        uint32_t previous = state->target_filter_initialized ? state->filtered_target_q16_16 : base;
        final = (uint32_t)(((uint64_t)alpha * previous +
                    (uint64_t)(65536u - alpha) * desired + 32768u) >> 16u);
        final = clamp_u32(final, low, high);
        state->target_filter_initialized = 1u;
        state->filtered_target_q16_16 = final;
        state->histogram_desired_target_q16_16 = desired;
        state->final_luma_target_q16_16 = final;
        state->sat_position_pushup_q16_16 = pushup;
        state->sat_position_pushdown_q16_16 = pushdown;
        state->histogram_used = 1u;
        state->histogram_target_limited = desired != candidate;
    }
    return final;
base_only:
    if (state) {
        state->target_filter_initialized = 0u;
        state->filtered_target_q16_16 = base;
    }
    return base;
}

static int lux_from_exposure_and_luma(int32_t exposure_index_q16_16,
                                      uint32_t current_luma, uint32_t target_luma,
                                      int32_t *lux_q16_16)
{
    int32_t integer_lux;
    uint32_t integer_index = (uint32_t)exposure_index_q16_16 >> 16u;
    int64_t result;
    if (isp_3a_compute_lux_index_q16_16(integer_index,
            current_luma ? current_luma : 1u, target_luma,
            &integer_lux) != ISP_OK) return 0;
    result = (int64_t)integer_lux +
        (exposure_index_q16_16 & 0xffff);
    if (result < INT32_MIN || result > INT32_MAX) return 0;
    *lux_q16_16 = (int32_t)result;
    return 1;
}

static uint32_t flicker_step_lines(const isp_sensor_mode_t *mode,
                                   uint8_t anti_flicker_hz)
{
    uint64_t period_ns, numerator, denominator, rounded;
    if (!mode || !mode->line_length_pck || !mode->pixel_clock_hz ||
        (anti_flicker_hz != 50u && anti_flicker_hz != 60u)) return 0u;
    /* 50 Hz exposure period is 10 ms; 60 Hz is approximately 8.333 ms. */
    period_ns = anti_flicker_hz == 50u ? 10000000u : 8333333u;
    numerator = period_ns * mode->pixel_clock_hz;
    denominator = (uint64_t)mode->line_length_pck * 1000000000u;
    rounded = (numerator + denominator / 2u) / denominator;
    return rounded > UINT32_MAX ? UINT32_MAX : (uint32_t)rounded;
}

static uint32_t quantize_exposure(uint32_t lines, uint32_t step,
                                  const isp_sensor_limits_t *limits)
{
    uint64_t quantized;
    if (!step || lines < step) return lines;
    quantized = (((uint64_t)lines + step / 2u) / step) * step;
    if (quantized < limits->min_exposure_lines) quantized = limits->min_exposure_lines;
    if (quantized > limits->max_exposure_lines) quantized = limits->max_exposure_lines;
    return (uint32_t)quantized;
}

/* Walk the continuous exposure-product curve between anchors. Priority belongs
 * to the lower knee: vary that axis first, up to the upper knee's value, then
 * vary the other axis. Evaluating the same curve in either direction also
 * makes exposure reduction retrace the exposure-increase path. */
static int allocate_product(const isp_sensor_mode_t *mode,
                                const isp_aec_extended_tuning_t *extended,
                                uint64_t product, uint32_t flicker_step,
                                isp_controls_t *controls)
{
    const isp_aec_exposure_knee_t *lower, *upper, *last_knee;
    const isp_sensor_limits_t *limits = &mode->limits;
    uint64_t line_ns, first, last, time_ns;
    uint32_t i, min_lines, max_lines, min_gain, max_gain, lines, gain;
    line_ns = ((uint64_t)mode->line_length_pck * 1000000000u +
               mode->pixel_clock_hz / 2u) / mode->pixel_clock_hz;
    if (!line_ns) return 0;
    first = knee_exposure_product(&extended->exposure_knees[0]);
    last_knee = &extended->exposure_knees[extended->exposure_knee_count - 1u];
    last = knee_exposure_product(last_knee);
    if (product < first) product = first;
    if (product > last) product = last;
    for (i = 1u; i < extended->exposure_knee_count; ++i) {
        if (product <= knee_exposure_product(&extended->exposure_knees[i])) break;
    }
    if (i == extended->exposure_knee_count) --i;
    lower = &extended->exposure_knees[i - 1u];
    upper = &extended->exposure_knees[i];
    if (upper->exposure_time_ns < lower->exposure_time_ns ||
        upper->gain_q16_16 < lower->gain_q16_16) return 0;

    /* Anchors are ideal values; sensor shutter is integer lines and gain Q8.
     * Bound both ends by sensor limits before allocating either axis. */
    min_lines = clamp_u32(lower->exposure_time_ns / line_ns,
                         limits->min_exposure_lines, limits->max_exposure_lines);
    max_lines = clamp_u32(upper->exposure_time_ns / line_ns,
                         limits->min_exposure_lines, limits->max_exposure_lines);
    if (line_ns > UINT64_MAX / max_lines) return 0;
    min_gain = clamp_u32((lower->gain_q16_16 + 128u) >> 8u,
                        limits->min_analog_gain_q8, limits->max_analog_gain_q8);
    max_gain = clamp_u32((upper->gain_q16_16 + 128u) >> 8u,
                        limits->min_analog_gain_q8, limits->max_analog_gain_q8);
    if (lower->increment_priority == ISP_AEC_GAIN_THEN_EXPOSURE_TIME) {
        time_ns = (uint64_t)min_lines * line_ns;
        gain = clamp_u32((product + time_ns / 2u) / time_ns, min_gain, max_gain);
        time_ns = (product + gain / 2u) / gain;
        lines = clamp_u32((time_ns + line_ns / 2u) / line_ns, min_lines, max_lines);
    } else {
        /* Floor the ideal shutter, then let gain represent the fractional
         * line. Rounding up could require gain below the segment minimum.
         * For example, product=1.5 line*1x must be 1 line at 1.5x, not
         * 2 lines at a clamped 1x (which would overshoot the target). */
        time_ns = product / min_gain;
        lines = clamp_u32(time_ns / line_ns, min_lines, max_lines);
    }

    /* The knee path chooses the desired exposure product and nominal shutter.
     * Flicker compensation may cross the segment's shutter/gain anchors:
     * 13 ms at 1x becomes 10 ms at 1.3x for 50 Hz, even when the segment's
     * upper gain anchor is 1x. The final knee caps the exposure product, not
     * compensating gain: 33.333333 ms at 64x may become 30 ms at about 71.11x.
     * Sensor limits still constrain this redistribution.
     * Keep sub-period shutters unchanged; no positive period fits below them. */
    if (flicker_step && lines >= flicker_step) {
        uint32_t quantized_lines = lines / flicker_step * flicker_step;
        if (quantized_lines >= limits->min_exposure_lines) {
            lines = quantized_lines;
            min_gain = limits->min_analog_gain_q8;
            max_gain = limits->max_analog_gain_q8;
        }
    }
    time_ns = (uint64_t)lines * line_ns;
    gain = clamp_u32((product + time_ns / 2u) / time_ns, min_gain, max_gain);
    /* Q8 rounding must not push the applied product past the final knee.
     * This cap is feasible when sensor minimum controls fit below that knee. */
    if (gain > last / time_ns && last / time_ns >= limits->min_analog_gain_q8)
        gain = (uint32_t)(last / time_ns);
    controls->exposure_lines = lines;
    controls->analog_gain_q8 = gain;
    return 1;
}

static int controls_for_product(const isp_sensor_mode_t *mode,
                                const isp_aec_extended_tuning_t *extended,
                                uint32_t factor_q8, uint32_t flicker_step,
                                isp_controls_t *controls)
{
    uint64_t line_ns, product;
    line_ns = ((uint64_t)mode->line_length_pck * 1000000000u +
               mode->pixel_clock_hz / 2u) / mode->pixel_clock_hz;
    if (!line_ns || !controls->exposure_lines || !controls->analog_gain_q8 ||
        line_ns > UINT64_MAX / controls->exposure_lines) return 0;
    product = line_ns * controls->exposure_lines;
    if (product > UINT64_MAX / controls->analog_gain_q8) return 0;
    product *= controls->analog_gain_q8;
    if (product / 256u > (UINT64_MAX - 512u) / factor_q8)
        product = UINT64_MAX;
    else
        product = (product / 256u) * factor_q8 +
            ((product % 256u) * factor_q8 + 128u) / 256u;
    return allocate_product(mode, extended, product, flicker_step, controls);
}

isp_status_t isp_ae_startup_controls(const isp_sensor_mode_t *mode,
                                     const isp_tuning_t *tuning,
                                     isp_controls_t *controls)
{
    const isp_aec_extended_tuning_t *extended;
    const isp_aec_exposure_knee_t *lower, *upper;
    uint64_t lo, hi;
    int64_t log_lower, target_delta;
    uint32_t i;
    int32_t index;
    if (!mode || !tuning || !controls) return ISP_EINVAL;
    extended = &tuning->aec_extended;
    if (!extended->valid || !extended->startup_enabled) return ISP_OK;
    if (extended->exposure_knee_count < 2u ||
        extended->exposure_knee_count > ISP_AEC_MAX_EXPOSURE_KNEES ||
        !mode->line_length_pck || !mode->pixel_clock_hz ||
        !mode->limits.min_exposure_lines ||
        mode->limits.min_exposure_lines > mode->limits.max_exposure_lines ||
        !mode->limits.min_analog_gain_q8 ||
        mode->limits.min_analog_gain_q8 > mode->limits.max_analog_gain_q8)
        return ISP_EINVAL;
    index = extended->start_exposure_index_q16_16;
    if (index < extended->exposure_knees[0].exposure_index_q16_16 ||
        index > extended->exposure_knees[extended->exposure_knee_count - 1u].exposure_index_q16_16)
        return ISP_EINVAL;
    for (i = 1u; i < extended->exposure_knee_count - 1u; ++i)
        if (index <= extended->exposure_knees[i].exposure_index_q16_16) break;
    lower = &extended->exposure_knees[i - 1u];
    upper = &extended->exposure_knees[i];
    lo = knee_exposure_product(lower);
    hi = knee_exposure_product(upper);
    if (!lo || hi <= lo) return ISP_EINVAL;
    if (index == upper->exposure_index_q16_16) lo = hi;
    else {
        /* Invert the existing EI logarithm once at startup. Binary search
         * avoids floating point and retains fractional-index precision. */
        log_lower = log_u64_q24(lo);
        target_delta = ((int64_t)index - lower->exposure_index_q16_16) * AEC_LOG_Q24_1_03;
        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2u;
            if ((log_u64_q24(mid) - log_lower) * 65536LL < target_delta)
                lo = mid + 1u;
            else hi = mid;
        }
    }
    return allocate_product(mode, extended, lo,
             flicker_step_lines(mode, tuning->aec.anti_flicker_hz), controls) ? ISP_OK : ISP_EINVAL;
}

void isp_ae_update_for_mode_stateful(const isp_stats_t *stats,
                                  const isp_sensor_mode_t *mode,
                                  const isp_tuning_t *tuning,
                                  isp_controls_t *controls,
                                  isp_aec_state_t *state,
                                  isp_3a_debug_result_t *debug_result)
{
    const isp_sensor_limits_t *limits;
    uint32_t measured, target_luma, ratio_q8, speed, blended_q8, desired_lines;
    uint32_t old_lines, old_gain;
    uint32_t final_target_q16;
    uint32_t exposure_factor_q8, residual_q8, step;
    uint8_t exposure_priority, have_index = 0u;
    uint16_t bright_count = 0u, dark_count = 0u;
    int have_exposure;
    int32_t metering_lux;
    int32_t exposure_index_q16_16 = 0, lux_q16_16 = 0;
    uint64_t target;
    uint32_t i;
    if (debug_result) {
        debug_result->valid_mask &= ~(ISP_3A_DEBUG_VALID_EXPOSURE_INDEX |
                                      ISP_3A_DEBUG_VALID_LUX_INDEX);
        debug_result->exposure_index = 0u;
        debug_result->lux_index_q16_16 = 0;
    }
    if (!stats || !mode || !tuning || !controls) return;
    limits = &mode->limits;
    if (!limits->min_exposure_lines ||
        limits->min_exposure_lines > limits->max_exposure_lines ||
        !limits->min_analog_gain_q8 ||
        limits->min_analog_gain_q8 > limits->max_analog_gain_q8 ||
        tuning->ae_target_luma == 0u || tuning->ae_speed_percent > 100u)
        return;

    have_exposure = isp_ae_exposure_index_for_controls(mode, tuning, controls,
                                         &exposure_index_q16_16) == ISP_OK;
    metering_lux = state && state->have_previous_lux ? state->previous_lux_q16_16 :
        (have_exposure ? exposure_index_q16_16 :
         tuning->aec_extended.start_exposure_index_q16_16);
    if (!measured_luma(stats, tuning, metering_lux, &measured, &bright_count, &dark_count)) return;
    if (state) {
        state->metering_lux_q16_16 = metering_lux;
        state->bright_adjusted_roi_count = bright_count;
        state->dark_adjusted_roi_count = dark_count;
    }
    target_luma = tuning->ae_target_luma;
    exposure_priority = tuning->aec.exposure_priority;
    if (have_exposure) {
        if (tuning->aec_extended.startup_enabled) {
            uint32_t reference_target = state && state->base_target_initialized ?
                state->previous_base_target : tuning->aec_extended.startup_luma_target;
            if (lux_from_exposure_and_luma(exposure_index_q16_16, measured,
                                            reference_target, &lux_q16_16)) {
                uint8_t selected = target_for_lux(&tuning->aec_extended, lux_q16_16);
                target_luma = selected ? selected : reference_target;
                have_index = 1u;
                if (state) {
                    state->lux_reference_target = (uint8_t)reference_target;
                    state->previous_base_target = (uint8_t)target_luma;
                    state->base_target_initialized = 1u;
                }
            }
        } else {
            /* Older payloads retain their same-frame iterative target/Lux lookup.
             * The authored target curve is indexed by Lux, but Lux itself needs a
             * target. Seed it with the scalar startup target, then resolve the
             * target/Lux pair using this frame's measured luma. */
            for (i = 0u; i < 4u; ++i) {
                uint8_t selected;
                if (!lux_from_exposure_and_luma(exposure_index_q16_16, measured,
                                                target_luma, &lux_q16_16)) break;
                selected = target_for_lux(&tuning->aec_extended, lux_q16_16);
                if (!selected || selected == target_luma) {
                    have_index = 1u;
                    break;
                }
                target_luma = selected;
            }
            if (!have_index && lux_from_exposure_and_luma(exposure_index_q16_16,
                    measured, target_luma, &lux_q16_16)) have_index = 1u;
        }
        if (have_index) {
            const isp_aec_extended_tuning_t *extended = &tuning->aec_extended;
            if (state) {
                state->previous_lux_q16_16 = lux_q16_16;
                state->have_previous_lux = 1u;
            }
            if (debug_result) {
                debug_result->valid_mask |= ISP_3A_DEBUG_VALID_EXPOSURE_INDEX |
                                            ISP_3A_DEBUG_VALID_LUX_INDEX;
                debug_result->exposure_index =
                    (uint32_t)(exposure_index_q16_16 + 32768) >> 16u;
                debug_result->lux_index_q16_16 = lux_q16_16;
            }
            for (i = 0u; i < extended->exposure_knee_count; ++i) {
                if (exposure_index_q16_16 <
                    extended->exposure_knees[i].exposure_index_q16_16) break;
                exposure_priority = extended->exposure_knees[i].increment_priority;
            }
        }
    }
    /* Lux selects the base target. Histogram refines it; only this final target
     * controls convergence. Do not feed histogram-adjusted target back into Lux. */
    final_target_q16 = histogram_target(stats, tuning, measured, target_luma,
                                       have_index, lux_q16_16, state);
    if (measured == 0u) measured = 1u;
    if (have_index) {
        int64_t error = ((log_u64_q24(final_target_q16) -
            log_u64_q24((uint64_t)measured * 65536u)) * 65536LL) / AEC_LOG_Q24_1_03;
        int64_t tolerance = tuning->aec_extended.convergence_tolerance_q16_16;
        if (error >= -tolerance && error <= tolerance) return;
    }
    ratio_q8 = (uint32_t)(((uint64_t)final_target_q16 * 256u) /
                          ((uint64_t)measured * 65536u));
    /* A single noisy frame cannot move exposure by more than 2x. */
    ratio_q8 = clamp_u32(ratio_q8, 128u, 512u);
    speed = tuning->ae_speed_percent;
    if (have_index)
        /* The legacy section already carries aggressiveness as percent.
         * Schema 5 uses its Q16 value directly, rather than multiplying the
         * two encodings of the same setting (0.8 * 0.8). */
        speed = (uint32_t)(((uint64_t)100u *
            tuning->aec_extended.convergence_aggressiveness_q16_16 + 32768u) >> 16u);
    blended_q8 = (256u * (100u - speed) + ratio_q8 * speed + 50u) / 100u;
    if (!speed || !controls->exposure_lines || !controls->analog_gain_q8) return;
    old_lines = controls->exposure_lines;
    old_gain = controls->analog_gain_q8;

    if (have_index && controls_for_product(mode, &tuning->aec_extended,
            blended_q8, flicker_step_lines(mode, tuning->aec.anti_flicker_hz),
            controls)) return;

    /* Schema-4/no-timing fallback retains the legacy allocation. */
    if (exposure_priority == ISP_AEC_GAIN_THEN_EXPOSURE_TIME) {
        target = ((uint64_t)old_gain * blended_q8 + 128u) / 256u;
        controls->analog_gain_q8 = clamp_u32(target, limits->min_analog_gain_q8,
                                             limits->max_analog_gain_q8);
        exposure_factor_q8 = (uint32_t)(((uint64_t)controls->analog_gain_q8 * 256u +
                                           old_gain / 2u) / old_gain);
        /* Gain is used first; any clipped residual is assigned to shutter time. */
        residual_q8 = (uint32_t)(((uint64_t)blended_q8 * 256u +
                                  exposure_factor_q8 / 2u) / exposure_factor_q8);
        target = ((uint64_t)old_lines * residual_q8 + 128u) / 256u;
    } else {
        target = ((uint64_t)old_lines * blended_q8 + 128u) / 256u;
    }
    desired_lines = clamp_u32(target, limits->min_exposure_lines,
                              limits->max_exposure_lines);
    step = flicker_step_lines(mode, tuning->aec.anti_flicker_hz);
    desired_lines = quantize_exposure(desired_lines, step, limits);
    exposure_factor_q8 = (uint32_t)(((uint64_t)desired_lines * 256u +
                                      old_lines / 2u) / old_lines);
    controls->exposure_lines = desired_lines;

    if (exposure_priority != ISP_AEC_GAIN_THEN_EXPOSURE_TIME &&
        exposure_factor_q8 != 0u) {
        residual_q8 = (uint32_t)(((uint64_t)blended_q8 * 256u +
                                  exposure_factor_q8 / 2u) / exposure_factor_q8);
        target = ((uint64_t)controls->analog_gain_q8 * residual_q8 + 128u) / 256u;
        controls->analog_gain_q8 = clamp_u32(target, limits->min_analog_gain_q8,
                                             limits->max_analog_gain_q8);
    }
}

void isp_ae_update_for_mode_debug(const isp_stats_t *stats, const isp_sensor_mode_t *mode,
                                  const isp_tuning_t *tuning, isp_controls_t *controls,
                                  isp_3a_debug_result_t *debug_result)
{
    isp_ae_update_for_mode_stateful(stats, mode, tuning, controls, NULL, debug_result);
}

void isp_ae_update_for_mode(const isp_stats_t *stats, const isp_sensor_mode_t *mode,
                            const isp_tuning_t *tuning, isp_controls_t *controls)
{
    isp_ae_update_for_mode_debug(stats, mode, tuning, controls, NULL);
}

void isp_ae_update(const isp_stats_t *stats, const isp_sensor_limits_t *limits,
                   const isp_tuning_t *tuning, isp_controls_t *controls)
{
    isp_sensor_mode_t mode = {0};
    if (!limits) return;
    mode.limits = *limits;
    /* Legacy entry point has no timing and therefore cannot apply flicker steps. */
    isp_ae_update_for_mode(stats, &mode, tuning, controls);
}
