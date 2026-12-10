#include <string.h>
#include "isp/isp_3a.h"

#define LOG_Q24_2_Q24 11629080LL
#define LOG_Q24_1_03 495914LL
#define Q30_ONE 1073741824LL

static int32_t log_u32_q24(uint32_t value)
{
    uint32_t exponent = 0u;
    uint64_t normalized, z, z2, term, sum;
    int64_t ln_mantissa;
    while ((value >> (exponent + 1u)) != 0u) ++exponent;
    normalized = ((uint64_t)value << 30) >> exponent;
    z = ((normalized - Q30_ONE) << 30) / (normalized + Q30_ONE);
    z2 = (z * z + (1ULL << 29)) >> 30;
    term = z;
    sum = term;
    for (uint32_t denominator = 3u; denominator <= 19u; denominator += 2u) {
        term = (term * z2 + (1ULL << 29)) >> 30;
        sum += (term + denominator / 2u) / denominator;
    }
    ln_mantissa = (int64_t)((2u * sum + 32u) >> 6);
    return (int32_t)(ln_mantissa + (int64_t)exponent * LOG_Q24_2_Q24);
}

isp_status_t isp_3a_compute_lux_index_q16_16(uint32_t exposure_index,
                                             uint32_t frame_luma,
                                             uint32_t luma_target,
                                             int32_t *lux_index_q16_16)
{
    int64_t log_ratio, numerator, result;
    if (!lux_index_q16_16 || !frame_luma || frame_luma > 255u ||
        !luma_target || luma_target > 255u || exposure_index > 32767u)
        return ISP_EINVAL;
    log_ratio = (int64_t)log_u32_q24(luma_target) - log_u32_q24(frame_luma);
    numerator = log_ratio * 65536LL;
    result = (int64_t)exposure_index * 65536LL;
    if (numerator >= 0) result += (numerator + LOG_Q24_1_03 / 2) / LOG_Q24_1_03;
    else result += (numerator - LOG_Q24_1_03 / 2) / LOG_Q24_1_03;
    if (result < INT32_MIN || result > INT32_MAX) return ISP_EINVAL;
    *lux_index_q16_16 = (int32_t)result;
    return ISP_OK;
}
/* Format-independent adapter for already-decoded statistics. The backend
 * still owns CSR/DMA reading and hardware-format parsing. */
static isp_status_t validate_grid(uint8_t columns, uint8_t rows,
                                  uint32_t count, const void *data)
{
    uint32_t expected;
    if (!columns || !rows || columns > 32u || rows > 24u) return ISP_EINVAL;
    expected = (uint32_t)columns * rows;
    return count == expected && data ? ISP_OK : ISP_EINVAL;
}

static int sum_fits_u8_domain(uint64_t sum, uint32_t count)
{
    return count ? sum <= (uint64_t)count * 255u : sum == 0u;
}

static int aec_zones_valid(const isp_aec_zone_stats_t *zones, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i) {
        if (!sum_fits_u8_domain(zones[i].bayer_sum, zones[i].bayer_count) ||
            zones[i].reserved_sum || zones[i].reserved_count ||
            zones[i].bayer_count > zones[i].sample_count ||
            zones[i].underexposed_count > zones[i].sample_count ||
            zones[i].saturated_count > zones[i].sample_count)
            return 0;
    }
    return 1;
}

static int awb_zones_valid(const isp_awb_zone_stats_t *zones, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i) {
        if (!sum_fits_u8_domain(zones[i].red_sum, zones[i].red_count) ||
            !sum_fits_u8_domain(zones[i].green_sum, zones[i].green_count) ||
            !sum_fits_u8_domain(zones[i].blue_sum, zones[i].blue_count) ||
            zones[i].underexposed_count > zones[i].sample_count ||
            zones[i].saturated_count > zones[i].sample_count)
            return 0;
    }
    return 1;
}

isp_status_t isp_3a_stats_normalize(const isp_3a_stats_accum_t *input,
                                    isp_stats_t *out)
{
    uint32_t allowed = ISP_STATS_VALID_AEC_GLOBAL | ISP_STATS_VALID_AEC_ZONES |
        ISP_STATS_VALID_AEC_HIST | ISP_STATS_VALID_AWB_GLOBAL |
        ISP_STATS_VALID_AWB_ZONES | ISP_STATS_VALID_AF_GRID;
    if (!input || !out ||
        !sum_fits_u8_domain(input->luma_sum, input->sample_count))
        return ISP_EINVAL;
    if (input->valid_mask & ~allowed) return ISP_EINVAL;
    if (!input->sample_count && !input->valid_mask) return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AEC_GLOBAL) &&
        (!input->aec_bayer_count || input->aec_reserved_sum ||
         input->aec_reserved_count ||
         !sum_fits_u8_domain(input->aec_bayer_sum, input->aec_bayer_count) ||
         input->aec_bayer_count > input->sample_count ||
         input->aec_underexposed_count > input->sample_count ||
         input->aec_saturated_count > input->sample_count))
        return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AWB_GLOBAL) &&
        (!input->awb_red_count || !input->awb_green_count || !input->awb_blue_count ||
         !sum_fits_u8_domain(input->awb_red_sum, input->awb_red_count) ||
         !sum_fits_u8_domain(input->awb_green_sum, input->awb_green_count) ||
         !sum_fits_u8_domain(input->awb_blue_sum, input->awb_blue_count)))
        return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AEC_ZONES) &&
        validate_grid(input->aec_grid_columns, input->aec_grid_rows,
                      input->aec_zone_count, input->aec_zones) != ISP_OK)
        return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AEC_ZONES) &&
        !aec_zones_valid(input->aec_zones, input->aec_zone_count))
        return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AWB_ZONES) &&
        validate_grid(input->awb_grid_columns, input->awb_grid_rows,
                      input->awb_zone_count, input->awb_zones) != ISP_OK)
        return ISP_EINVAL;
    if ((input->valid_mask & ISP_STATS_VALID_AWB_ZONES) &&
        !awb_zones_valid(input->awb_zones, input->awb_zone_count))
        return ISP_EINVAL;
    if (input->valid_mask & ISP_STATS_VALID_AEC_HIST) {
        if (!input->aec_histogram ||
            input->histogram_bins != ISP_AEC_HISTOGRAM_MAX_BINS)
            return ISP_EINVAL;
    }
    if (!input->valid_mask && input->sample_count &&
        (!sum_fits_u8_domain(input->red_sum, input->sample_count) ||
         !sum_fits_u8_domain(input->green_sum, input->sample_count) ||
         !sum_fits_u8_domain(input->blue_sum, input->sample_count)))
        return ISP_EINVAL;
    out->frame_id = input->frame_id;
    out->context_id = input->context_id;
    out->valid_mask = input->valid_mask;
    out->aec_grid_columns = input->aec_grid_columns;
    out->aec_grid_rows = input->aec_grid_rows;
    out->awb_grid_columns = input->awb_grid_columns;
    out->awb_grid_rows = input->awb_grid_rows;
    out->histogram_bins = input->histogram_bins;
    out->mean_luma = input->sample_count ?
        (uint8_t)(input->luma_sum / input->sample_count) : 0u;
    out->aec_bayer_sum = input->aec_bayer_sum;
    out->aec_reserved_sum = input->aec_reserved_sum;
    out->aec_bayer_count = input->aec_bayer_count;
    out->aec_sample_count = input->sample_count;
    out->aec_underexposed_count = input->aec_underexposed_count;
    out->aec_saturated_count = input->aec_saturated_count;
    out->aec_histogram = input->aec_histogram;
    out->aec_zones = input->aec_zones;
    out->aec_zone_count = input->aec_zone_count;
    out->awb_zones = input->awb_zones;
    out->awb_zone_count = input->awb_zone_count;
    out->awb_red_sum = input->awb_red_sum;
    out->awb_green_sum = input->awb_green_sum;
    out->awb_blue_sum = input->awb_blue_sum;
    out->awb_red_count = input->awb_red_count;
    out->awb_green_count = input->awb_green_count;
    out->awb_blue_count = input->awb_blue_count;
    out->awb_underexposed_count = input->awb_underexposed_count;
    out->awb_saturated_count = input->awb_saturated_count;
    out->red_sum = input->red_sum;
    out->green_sum = input->green_sum;
    out->blue_sum = input->blue_sum;
    out->focus_metric = input->focus_metric;
    memcpy(out->af_grid, input->af_grid, sizeof(out->af_grid));
    /* The original accumulator shape only carried global luma/RGB aggregates.
     * Keep that source usable by marking its aggregates as valid by convention. */
    if (input->valid_mask == 0u) {
        out->valid_mask = ISP_STATS_VALID_AEC_GLOBAL | ISP_STATS_VALID_AWB_GLOBAL;
        out->aec_bayer_sum = input->luma_sum;
        out->aec_bayer_count = input->sample_count;
        out->aec_sample_count = input->sample_count;
        out->awb_red_sum = input->red_sum;
        out->awb_green_sum = input->green_sum;
        out->awb_blue_sum = input->blue_sum;
        out->awb_red_count = out->awb_green_count = out->awb_blue_count = input->sample_count;
    }
    return ISP_OK;
}
