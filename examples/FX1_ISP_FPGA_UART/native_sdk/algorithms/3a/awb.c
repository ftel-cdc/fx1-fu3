#include <string.h>
#include "isp/isp_3a.h"
#include "isp/isp_trigger_interpolation.h"

#define RATIO_MAX (15000u * 65536u)

static int interval_valid(int32_t start, int32_t end)
{
    return start >= -15000 * 65536 && start <= end && end <= 15000 * 65536;
}

isp_status_t isp_awb_distance_validate(const isp_awb_tuning_t *c)
{
    uint32_t i, j, k, active = 0u;
    const isp_awb_reference_point_t *previous = 0;
    if (!c || c->distance_enabled > 1u || c->reference_points_enabled > 1u ||
        c->reference_point_count > ISP_AWB_MAX_REFERENCE_POINTS ||
        c->distance_lux_count > ISP_AWB_MAX_DISTANCE_LUX_REGIONS ||
        c->illuminant_weight_enabled > 1u ||
        c->illuminant_lux_count > ISP_AWB_MAX_ILLUMINANT_LUX_REGIONS) return ISP_EINVAL;
    for (i = 0u; i < c->reference_point_count; ++i) {
        const isp_awb_reference_point_t *p = &c->reference_points[i];
        if (p->enabled > 1u || p->rg_q16_16 > RATIO_MAX || p->bg_q16_16 > RATIO_MAX)
            return ISP_EINVAL;
        if (!p->enabled) continue;
        if (!p->rg_q16_16 || !p->bg_q16_16 || p->cct_kelvin < 1000u || p->cct_kelvin > 20000u ||
            (previous && (p->cct_kelvin >= previous->cct_kelvin ||
             (p->rg_q16_16 == previous->rg_q16_16 && p->bg_q16_16 == previous->bg_q16_16))))
            return ISP_EINVAL;
        previous = p;
        ++active;
    }
    if (c->distance_enabled && (!c->reference_points_enabled || active < 2u || !c->distance_lux_count))
        return ISP_EINVAL;
    if (c->illuminant_weight_enabled &&
        (!c->reference_points_enabled || active < 2u || !c->illuminant_lux_count)) return ISP_EINVAL;
    for (i = 0u; i < c->distance_lux_count; ++i) {
        const isp_awb_distance_lux_region_t *l = &c->distance_lux_regions[i];
        if (!interval_valid(l->start_q16_16, l->end_q16_16) ||
            l->start_q16_16 < -100 * 65536 || !l->cct_count || l->cct_count > ISP_AWB_MAX_DISTANCE_CCT_REGIONS ||
            (i && l->start_q16_16 <= c->distance_lux_regions[i-1u].end_q16_16)) return ISP_EINVAL;
        for (j = 0u; j < l->cct_count; ++j) {
            const isp_awb_distance_cct_region_t *r = &l->cct_regions[j];
            if (!interval_valid(r->start_q16_16, r->end_q16_16) ||
                r->start_q16_16 < -100 * 65536 || !r->band_count || r->band_count > ISP_AWB_MAX_DISTANCE_BANDS ||
                (j && r->start_q16_16 <= l->cct_regions[j-1u].end_q16_16)) return ISP_EINVAL;
            for (k = 0u; k < r->band_count; ++k) {
                const isp_awb_distance_band_t *b = &r->bands[k];
                if (!interval_valid(b->start_q16_16, b->end_q16_16) || b->weight_q16_16 > 65536u ||
                    (k && b->start_q16_16 <= r->bands[k-1u].end_q16_16)) return ISP_EINVAL;
            }
        }
    }
    for (i = 0u; i < c->illuminant_lux_count; ++i) {
        const isp_awb_illuminant_lux_region_t *l = &c->illuminant_lux_regions[i];
        if (!interval_valid(l->start_q16_16, l->end_q16_16) || l->start_q16_16 < -100*65536 ||
            !l->cct_count || l->cct_count > ISP_AWB_MAX_ILLUMINANT_CCT_REGIONS ||
            (i && l->start_q16_16 <= c->illuminant_lux_regions[i-1u].end_q16_16)) return ISP_EINVAL;
        for (j = 0u; j < l->cct_count; ++j) {
            const isp_awb_illuminant_cct_region_t *r = &l->cct_regions[j];
            if (!interval_valid(r->start_q16_16, r->end_q16_16) || r->start_q16_16 < -100*65536 ||
                r->weight_q16_16 > ISP_AWB_ILLUMINANT_WEIGHT_MAX_Q16_16 ||
                (j && r->start_q16_16 <= l->cct_regions[j-1u].end_q16_16)) return ISP_EINVAL;
        }
    }
    return ISP_OK;
}

static uint32_t isqrt64(uint64_t value)
{
    uint64_t result = 0u, bit = 1ULL << 62;
    while (bit > value) bit >>= 2;
    while (bit) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1) + bit;
        } else result >>= 1;
        bit >>= 2;
    }
    return (uint32_t)result;
}

/* n/d in [0,1], without overflowing the product n*65536. */
static uint32_t fraction_q16(uint64_t n, uint64_t d)
{
    uint32_t i, q = 0u;
    if (n >= d) return 65536u;
    for (i = 0u; i < 16u; ++i) {
        n <<= 1;
        q <<= 1;
        if (n >= d) { n -= d; q |= 1u; }
    }
    return q;
}

static uint32_t lerp(uint32_t a, uint32_t b, int32_t x, int32_t low, int32_t high)
{
    return isp_trigger_lerp_u32_at(a, b, x, low, high);
}

static uint32_t distance_weight(const isp_awb_distance_cct_region_t *r, int32_t distance)
{
    uint32_t i;
    for (i = 0u; i + 1u < r->band_count; ++i) {
        const isp_awb_distance_band_t *a = &r->bands[i], *b = a + 1;
        if (distance <= a->end_q16_16) break;
        if (distance < b->start_q16_16)
            return lerp(a->weight_q16_16, b->weight_q16_16, distance, a->end_q16_16, b->start_q16_16);
    }
    return r->bands[i].weight_q16_16;
}

static uint32_t cct_weight(const isp_awb_distance_lux_region_t *l, int32_t cct, int32_t distance)
{
    uint32_t i;
    for (i = 0u; i + 1u < l->cct_count; ++i) {
        const isp_awb_distance_cct_region_t *a = &l->cct_regions[i], *b = a + 1;
        if (cct <= a->end_q16_16) break;
        if (cct < b->start_q16_16)
            return lerp(distance_weight(a, distance), distance_weight(b, distance),
                        cct, a->end_q16_16, b->start_q16_16);
    }
    return distance_weight(&l->cct_regions[i], distance);
}

static uint32_t lux_weight(const isp_awb_tuning_t *c, int32_t lux, int32_t cct, int32_t distance)
{
    uint32_t i;
    for (i = 0u; i + 1u < c->distance_lux_count; ++i) {
        const isp_awb_distance_lux_region_t *a = &c->distance_lux_regions[i], *b = a + 1;
        if (lux <= a->end_q16_16) break;
        if (lux < b->start_q16_16)
            return lerp(cct_weight(a, cct, distance), cct_weight(b, cct, distance),
                        lux, a->end_q16_16, b->start_q16_16);
    }
    return cct_weight(&c->distance_lux_regions[i], cct, distance);
}

static uint32_t illuminant_cct_weight(const isp_awb_illuminant_lux_region_t *l, int32_t cct)
{
    uint32_t i;
    for (i = 0u; i + 1u < l->cct_count; ++i) {
        const isp_awb_illuminant_cct_region_t *a = &l->cct_regions[i], *b = a + 1;
        if (cct <= a->end_q16_16) break;
        if (cct < b->start_q16_16)
            return lerp(a->weight_q16_16, b->weight_q16_16, cct, a->end_q16_16, b->start_q16_16);
    }
    return l->cct_regions[i].weight_q16_16;
}

static uint32_t illuminant_weight(const isp_awb_tuning_t *c, int32_t lux, int32_t cct)
{
    uint32_t i;
    if (!c->illuminant_weight_enabled) return 65536u;
    for (i = 0u; i + 1u < c->illuminant_lux_count; ++i) {
        const isp_awb_illuminant_lux_region_t *a = &c->illuminant_lux_regions[i], *b = a + 1;
        if (lux <= a->end_q16_16) break;
        if (lux < b->start_q16_16)
            return lerp(illuminant_cct_weight(a, cct), illuminant_cct_weight(b, cct),
                        lux, a->end_q16_16, b->start_q16_16);
    }
    return illuminant_cct_weight(&c->illuminant_lux_regions[i], cct);
}

/* One coordinate definition for filtering and the final weighted ROI point. */
static isp_status_t roi_ratios_q16(const isp_awb_zone_stats_t *z, uint32_t *rg_out,
                                  uint32_t *bg_out)
{
    uint64_t r, g, b, rg, bg;
    if (!z || !rg_out || !bg_out) return ISP_EINVAL;
    if (!z->red_count || !z->green_count || !z->blue_count ||
        z->red_sum > (uint64_t)z->red_count*255u ||
        z->green_sum > (uint64_t)z->green_count*255u ||
        z->blue_sum > (uint64_t)z->blue_count*255u) return ISP_EINVAL;
    r = z->red_sum*65536u/z->red_count;
    g = z->green_sum*65536u/z->green_count;
    b = z->blue_sum*65536u/z->blue_count;
    if (!g) return ISP_EAGAIN;
    rg = r*65536u/g;
    bg = b*65536u/g;
    if (rg > RATIO_MAX || bg > RATIO_MAX) return ISP_EAGAIN;
    *rg_out = (uint32_t)rg;
    *bg_out = (uint32_t)bg;
    return ISP_OK;
}

/* Shared geometry for individual ROIs and the final weighted frame point.
 * CCT depends on position along the locus, not signed distance from it. */
static isp_status_t project_reference_point(uint32_t rg, uint32_t bg,
    const isp_awb_tuning_t *c, isp_awb_distance_result_t *out)
{
    uint64_t best = UINT64_MAX;
    uint32_t i, previous = ISP_AWB_MAX_REFERENCE_POINTS;
    if (!c || !out || !c->reference_points_enabled) return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    /* Connect enabled anchors in their authored high-CCT -> low-CCT order.
     * Projection clamps to finite segments; no unbounded end-line extension. */
    for (i = 0u; i < c->reference_point_count; ++i) {
        const isp_awb_reference_point_t *a, *p = &c->reference_points[i];
        int64_t vx, vy, wx, wy, dot, qx, qy, dx, dy, cross;
        uint64_t length2, distance2;
        uint32_t t, magnitude;
        if (!p->enabled) continue;
        if (previous == ISP_AWB_MAX_REFERENCE_POINTS) { previous = i; continue; }
        a = &c->reference_points[previous];
        vx = (int64_t)p->rg_q16_16-a->rg_q16_16;
        vy = (int64_t)p->bg_q16_16-a->bg_q16_16;
        wx = (int64_t)rg-a->rg_q16_16;
        wy = (int64_t)bg-a->bg_q16_16;
        length2 = (uint64_t)(vx*vx + vy*vy);
        if (!length2) return ISP_EINVAL;
        dot = wx*vx + wy*vy;
        t = dot <= 0 ? 0u : ((uint64_t)dot >= length2 ? 65536u : fraction_q16((uint64_t)dot, length2));
        qx = a->rg_q16_16 + vx*t/65536;
        qy = a->bg_q16_16 + vy*t/65536;
        dx = (int64_t)rg-qx;
        dy = (int64_t)bg-qy;
        distance2 = (uint64_t)(dx*dx + dy*dy);
        if (distance2 < best) {
            best = distance2;
            magnitude = isqrt64(distance2);
            cross = vx*wy-vy*wx;
            /* For the authored high->low locus, positive cross is the
             * diagram's + side (right/upper side of the descending locus).
             * At a collinear end cap, use residual R/G to choose its side. */
            out->signed_distance_q16_16 = cross > 0 || (!cross && dx >= 0) ?
                (int32_t)magnitude : -(int32_t)magnitude;
            out->cct_q16_16 = (int32_t)((int64_t)a->cct_kelvin*65536 +
                ((int64_t)p->cct_kelvin-a->cct_kelvin)*t);
            out->projection_q16_16 = t;
            out->reference_start_index = (uint16_t)previous;
            out->reference_end_index = (uint16_t)i;
        }
        previous = i;
    }
    if (best == UINT64_MAX) return ISP_EINVAL;
    return ISP_OK;
}

static isp_status_t isp_awb_distance_evaluate(const isp_awb_zone_stats_t *z,
    const isp_awb_tuning_t *c, int32_t lux, isp_awb_distance_result_t *out)
{
    uint32_t rg, bg;
    isp_status_t status;
    if (!z || !c || !out) return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    if (!c->distance_enabled && !c->illuminant_weight_enabled) {
        out->weight_q16_16 = 65536u;
        return ISP_OK;
    }
    status = roi_ratios_q16(z, &rg, &bg);
    if (status != ISP_OK) return status;
    status = project_reference_point(rg, bg, c, out);
    if (status != ISP_OK) return status;
    out->weight_q16_16 = c->distance_enabled ?
        lux_weight(c, lux, out->cct_q16_16, out->signed_distance_q16_16) : 65536u;
    return ISP_OK;
}

isp_status_t isp_awb_distance_weight(const isp_awb_zone_stats_t *zone,
    const isp_awb_tuning_t *config, int32_t lux, isp_awb_distance_result_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (isp_awb_distance_validate(config) != ISP_OK) return ISP_EINVAL;
    return isp_awb_distance_evaluate(zone, config, lux, out);
}

static isp_status_t isp_awb_roi_weight_evaluate(const isp_awb_zone_stats_t *zone,
    const isp_awb_tuning_t *config, int32_t lux, isp_awb_roi_weight_result_t *out)
{
    isp_status_t status;
    if (!out) return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    status = isp_awb_distance_evaluate(zone, config, lux, &out->distance);
    if (status != ISP_OK) return status;
    out->illuminant_weight_q16_16 = illuminant_weight(config, lux, out->distance.cct_q16_16);
    out->combined_weight_q16_16 = (uint32_t)(((uint64_t)out->distance.weight_q16_16 *
        out->illuminant_weight_q16_16) / 65536u);
    return ISP_OK;
}

isp_status_t isp_awb_roi_weight(const isp_awb_zone_stats_t *zone,
    const isp_awb_tuning_t *config, int32_t lux, isp_awb_roi_weight_result_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    if (isp_awb_distance_validate(config) != ISP_OK) return ISP_EINVAL;
    return isp_awb_roi_weight_evaluate(zone, config, lux, out);
}

static uint32_t clamp_u32(uint64_t value, uint32_t low, uint32_t high)
{
    if (value < low) return low;
    if (value > high) return high;
    return (uint32_t)value;
}

static uint32_t gain_from_means(uint64_t green_sum, uint64_t green_count,
                                uint64_t channel_sum, uint64_t channel_count,
                                uint32_t low, uint32_t high)
{
    uint64_t green_mean, channel_mean, gain;
    if (!green_count || !channel_count || !channel_sum) return 256u;
    /* (G sum / G count) / (C sum / C count), represented as Q8. */
    green_mean = green_sum / green_count;
    channel_mean = channel_sum / channel_count;
    if (!channel_mean) return high;
    gain = (green_mean * 256u + channel_mean / 2u) / channel_mean;
    return clamp_u32(gain, low, high);
}

static uint32_t gain_from_ratio_q16(uint32_t ratio, uint32_t low, uint32_t high)
{
    /* Green is unity: gain_R=1/(R/G), gain_B=1/(B/G), rounded to Q8. */
    return clamp_u32((256ULL*65536u + ratio/2u)/ratio, low, high);
}

isp_status_t isp_awb_screening_validate(const isp_awb_tuning_t *config)
{
    uint32_t i;
    if (!config || config->screening_present > 1u || config->screening_enabled > 1u || config->startup_enabled > 1u)
        return ISP_EINVAL;
    if (config->temporal_convergence_present > 1u || config->temporal_convergence_enabled > 1u ||
        config->normal_speed_q16_16 > 65536u || config->camera_start_speed_q16_16 > 65536u ||
        config->camera_start_frame_count > 100u) return ISP_EINVAL;
    if (config->startup_enabled) {
        uint32_t low = config->min_gain_q8 ? config->min_gain_q8 : 128u;
        uint32_t high = config->max_gain_q8 ? config->max_gain_q8 : 1024u;
        if (low < 128u || high > 1024u || low > high || config->startup_gain_q8[1] != 256u ||
            config->startup_gain_q8[0] < low || config->startup_gain_q8[0] > high ||
            config->startup_gain_q8[2] < low || config->startup_gain_q8[2] > high ||
            config->startup_cct_kelvin < 1000u || config->startup_cct_kelvin > 20000u)
            return ISP_EINVAL;
    }
    if (isp_awb_distance_validate(config) != ISP_OK) return ISP_EINVAL;
    if (!config->screening_present) return ISP_OK;
    if (!config->dark_region_count || config->dark_region_count > ISP_AWB_MAX_SCREEN_REGIONS ||
        !config->saturation_region_count || config->saturation_region_count > ISP_AWB_MAX_SCREEN_REGIONS ||
        config->ue_threshold_raw12 >= config->oe_threshold_raw12 || config->oe_threshold_raw12 > 4095u)
        return ISP_EINVAL;
    for (i = 0u; i < config->dark_region_count; ++i) {
        const isp_awb_dark_region_t *r = &config->dark_regions[i];
        if (r->lux_start_q16_16 < -100 * 65536 || r->lux_end_q16_16 > 15000 * 65536 ||
            r->lux_start_q16_16 > r->lux_end_q16_16 || r->percent_q16_16 > 100u * 65536u ||
            (i && r->lux_start_q16_16 <= config->dark_regions[i-1u].lux_end_q16_16))
            return ISP_EINVAL;
    }
    for (i = 0u; i < config->saturation_region_count; ++i) {
        const isp_awb_saturation_region_t *r = &config->saturation_regions[i];
        if (r->lux_start_q16_16 < -100 * 65536 || r->lux_end_q16_16 > 15000 * 65536 ||
            r->lux_start_q16_16 > r->lux_end_q16_16 || r->percent_q16_16 > 100u * 65536u ||
            (i && r->lux_start_q16_16 <= config->saturation_regions[i-1u].lux_end_q16_16))
            return ISP_EINVAL;
    }
    return ISP_OK;
}

static uint32_t percentage_threshold(const isp_awb_percentage_region_t *regions,
                                     uint32_t count, int32_t lux)
{
    uint32_t i;
    for (i = 0u; i + 1u < count; ++i) {
        const isp_awb_percentage_region_t *a = &regions[i], *b = a + 1;
        if (lux <= a->lux_end_q16_16) break;
        if (lux < b->lux_start_q16_16)
            return lerp(a->percent_q16_16, b->percent_q16_16, lux,
                               a->lux_end_q16_16, b->lux_start_q16_16);
    }
    return regions[i].percent_q16_16;
}

static void screening_thresholds(const isp_awb_tuning_t *config, int32_t lux,
                                 uint32_t *dark, uint32_t *sat)
{
    *dark = percentage_threshold(config->dark_regions, config->dark_region_count, lux);
    *sat = percentage_threshold(config->saturation_regions, config->saturation_region_count, lux);
}

static isp_awb_stat_class_t classify(const isp_awb_zone_stats_t *zone,
                         const isp_awb_tuning_t *config,
                         uint32_t dark, uint32_t sat)
{
    uint32_t rg, bg;
    if (!zone->sample_count || zone->saturated_count > zone->sample_count ||
        zone->underexposed_count > zone->sample_count ||
        (uint64_t)zone->underexposed_count + zone->saturated_count > zone->sample_count)
        return ISP_AWB_STAT_INVALID;
    if (config->screening_present && config->screening_enabled) {
        /* Compare exact fractions; 80/100 is retained, 81/100 is SAT.
         * Test populations before RGB validity so fully clipped ROIs are still
         * SAT or DARK. OE wins if lower configured percentage limits overlap. */
        if ((uint64_t)zone->saturated_count * 100u * 65536u >
            (uint64_t)zone->sample_count * sat) return ISP_AWB_STAT_SAT;
        if ((uint64_t)zone->underexposed_count * 100u * 65536u >
            (uint64_t)zone->sample_count * dark) return ISP_AWB_STAT_DARK;
    } else if (!config->screening_present) {
        if (config->reject_saturated && zone->saturated_count >= zone->sample_count)
            return ISP_AWB_STAT_SAT;
        if (config->reject_underexposed && zone->underexposed_count >= zone->sample_count)
            return ISP_AWB_STAT_DARK;
    }
    if (roi_ratios_q16(zone, &rg, &bg) != ISP_OK) return ISP_AWB_STAT_INVALID;
    return ISP_AWB_STAT_VALID;
}

static isp_awb_stat_class_t classify_weighted(const isp_awb_zone_stats_t *zone,
    const isp_awb_tuning_t *config, int32_t lux, uint32_t dark, uint32_t sat,
    uint32_t *weight)
{
    isp_awb_stat_class_t value = classify(zone, config, dark, sat);
    isp_awb_roi_weight_result_t weights;
    *weight = 65536u;
    if (value != ISP_AWB_STAT_VALID ||
        (!config->distance_enabled && !config->illuminant_weight_enabled)) return value;
    if (isp_awb_roi_weight_evaluate(zone, config, lux, &weights) != ISP_OK)
        return ISP_AWB_STAT_INVALID;
    *weight = weights.combined_weight_q16_16;
    return *weight ? ISP_AWB_STAT_VALID : ISP_AWB_STAT_ZERO_WEIGHT;
}

static void count_class(isp_awb_screening_result_t *result, isp_awb_stat_class_t value)
{
    if (!result) return;
    ++result->total_stats_count;
    switch (value) {
    case ISP_AWB_STAT_VALID: ++result->valid_stats_count; break;
    case ISP_AWB_STAT_DARK: ++result->dark_stats_count; break;
    case ISP_AWB_STAT_SAT: ++result->sat_stats_count; break;
    case ISP_AWB_STAT_ZERO_WEIGHT: ++result->zero_weight_stats_count; break;
    default: ++result->invalid_stats_count; break;
    }
}

isp_status_t isp_awb_screen_stats(const isp_stats_t *stats,
                    const isp_awb_tuning_t *config, int32_t lux,
                    isp_awb_screening_result_t *result,
                    uint8_t *classes, uint32_t capacity)
{
    uint32_t i, dark = 0u, sat = 0u;
    if (result) memset(result, 0, sizeof(*result));
    if (!stats || !config || isp_awb_screening_validate(config) != ISP_OK) return ISP_EINVAL;
    if (!(stats->valid_mask & ISP_STATS_VALID_AWB_ZONES)) return ISP_EAGAIN;
    if (!stats->awb_zones || !stats->awb_grid_columns || stats->awb_grid_columns > 32u ||
        !stats->awb_grid_rows || stats->awb_grid_rows > 24u ||
        stats->awb_zone_count != (uint32_t)stats->awb_grid_columns * stats->awb_grid_rows ||
        stats->awb_zone_count > ISP_STATS_MAX_ZONES ||
        (classes && capacity < stats->awb_zone_count)) return ISP_EINVAL;
    if (config->screening_present && config->screening_enabled)
        screening_thresholds(config, lux, &dark, &sat);
    for (i = 0u; i < stats->awb_zone_count; ++i) {
        uint32_t weight;
        isp_awb_stat_class_t value = classify_weighted(&stats->awb_zones[i], config, lux, dark, sat, &weight);
        count_class(result, value);
        if (classes) classes[i] = (uint8_t)value;
    }
    return ISP_OK;
}

static int add_weighted(uint64_t *total, uint64_t value, uint32_t weight)
{
    uint64_t product;
    if (weight && value > UINT64_MAX/weight) return 0;
    product = value*weight;
    if (*total > UINT64_MAX-product) return 0;
    *total += product;
    return 1;
}

static int zone_ratio_point(const isp_stats_t *stats, const isp_awb_tuning_t *config,
                      uint32_t *rg_point, uint32_t *bg_point,
                      int32_t lux, isp_awb_screening_result_t *result)
{
    uint64_t rg_sum = 0u, bg_sum = 0u, weight_sum = 0u;
    uint32_t i, count = stats->awb_zone_count;
    uint32_t dark = 0u, sat = 0u;
    if (config->screening_present && config->screening_enabled)
        screening_thresholds(config, lux, &dark, &sat);
    if (count > ISP_STATS_MAX_ZONES) count = ISP_STATS_MAX_ZONES;
    if (!(stats->valid_mask & ISP_STATS_VALID_AWB_ZONES) || !stats->awb_zones)
        return 0;
    for (i = 0u; i < count; ++i) {
        const isp_awb_zone_stats_t *zone = &stats->awb_zones[i];
        uint32_t weight, rg, bg;
        isp_awb_stat_class_t value = classify_weighted(zone, config, lux, dark, sat, &weight);
        count_class(result, value);
        if (value != ISP_AWB_STAT_VALID) continue;
        if (roi_ratios_q16(zone, &rg, &bg) != ISP_OK) return 0;
        /* Average locations in the R/G,B/G plane. The only ROI multiplier is
         * distance*illuminant weight, independent of brightness/sample count. */
        if (!add_weighted(&rg_sum, rg, weight) || !add_weighted(&bg_sum, bg, weight) ||
            !add_weighted(&weight_sum, 1u, weight)) return 0;
    }
    if (!weight_sum) return 0;
    /* Round only after aggregation, without sum+denominator/2 overflow. */
    *rg_point = (uint32_t)(rg_sum/weight_sum + (rg_sum%weight_sum >= (weight_sum+1u)/2u));
    *bg_point = (uint32_t)(bg_sum/weight_sum + (bg_sum%weight_sum >= (weight_sum+1u)/2u));
    return *rg_point && *bg_point;
}

static void awb_update_for_lux_stateful(const isp_stats_t *stats, const isp_tuning_t *tuning,
                    isp_controls_t *controls, int32_t lux, isp_awb_state_t *state,
                    isp_awb_screening_result_t *result, uint32_t *cct_kelvin)
{
    uint64_t red_sum = 0u, green_sum = 0u, blue_sum = 0u;
    uint64_t red_count = 0u, green_count = 0u, blue_count = 0u;
    uint32_t speed, low, high, target_red, target_blue;
    uint32_t target_cct = 0u;
    uint32_t alpha = 65536u;
    if (result) memset(result, 0, sizeof(*result));
    if (cct_kelvin) *cct_kelvin = 0u;
    if (!stats || !tuning || !controls || tuning->awb_speed_percent > 100u ||
        isp_awb_screening_validate(&tuning->awb) != ISP_OK) return;
    speed = tuning->awb_speed_percent;
    if (state) {
        if (!state->have_first_frame) {
            state->first_frame_id = stats->frame_id;
            state->have_first_frame = 1u;
        }
        if (stats->frame_id < state->first_frame_id) return;
    }
    /* Disabled temporal convergence keeps alpha=1: use the current target.
     * Startup is selected by measured frame IDs, then normal speed takes over. */
    if (tuning->awb.temporal_convergence_present && tuning->awb.temporal_convergence_enabled) {
        alpha = tuning->awb.normal_speed_q16_16;
        if (state && stats->frame_id - state->first_frame_id < tuning->awb.camera_start_frame_count)
            alpha = tuning->awb.camera_start_speed_q16_16;
    }
    low = tuning->awb.min_gain_q8 ? tuning->awb.min_gain_q8 : 128u;
    high = tuning->awb.max_gain_q8 ? tuning->awb.max_gain_q8 : 1024u;
    if (low < 128u) low = 128u;
    if (high > 1024u) high = 1024u;
    if (low > high) return;

    if (stats->valid_mask & ISP_STATS_VALID_AWB_ZONES) {
        uint32_t rg_point, bg_point;
        isp_awb_distance_result_t projection;
        if (!zone_ratio_point(stats, &tuning->awb, &rg_point, &bg_point, lux, result)) return;
        target_red = gain_from_ratio_q16(rg_point, low, high);
        target_blue = gain_from_ratio_q16(bg_point, low, high);
        /* Project the final weighted point, rather than averaging ROI CCTs or
         * reconstructing a point from clipped/temporally filtered WB gains.
         * Reference geometry is usable even when both weight filters are off. */
        if (cct_kelvin && project_reference_point(rg_point, bg_point, &tuning->awb,
                                                 &projection) == ISP_OK)
            target_cct = ((uint32_t)projection.cct_q16_16 + 32768u) / 65536u;
    } else {
        /* Per-ROI screening cannot be reconstructed from global statistics. */
        if ((tuning->awb.screening_present && tuning->awb.screening_enabled) ||
            tuning->awb.distance_enabled || tuning->awb.illuminant_weight_enabled) return;
        if ((stats->valid_mask & ISP_STATS_VALID_AWB_GLOBAL) &&
            stats->awb_red_count && stats->awb_green_count && stats->awb_blue_count) {
            if (!tuning->awb.screening_present &&
                ((tuning->awb.reject_underexposed && stats->awb_underexposed_count) ||
                 (tuning->awb.reject_saturated && stats->awb_saturated_count)))
                return;
            red_sum = stats->awb_red_sum; green_sum = stats->awb_green_sum;
            blue_sum = stats->awb_blue_sum;
            red_count = stats->awb_red_count; green_count = stats->awb_green_count;
            blue_count = stats->awb_blue_count;
        } else if (!stats->valid_mask) {
            /* Compatibility with the original frame aggregate representation. */
            red_sum = stats->red_sum; green_sum = stats->green_sum;
            blue_sum = stats->blue_sum;
            red_count = green_count = blue_count = 1u;
        } else {
            return;
        }
        /* Older integrations may supply only a global RGB aggregate. */
        if (!red_sum || !green_sum || !blue_sum) return;
        target_red = gain_from_means(green_sum, green_count, red_sum, red_count, low, high);
        target_blue = gain_from_means(green_sum, green_count, blue_sum, blue_count, low, high);
    }
    if (tuning->awb.temporal_convergence_present ? !alpha : !speed) return;
    if (tuning->awb.temporal_convergence_present) {
        /* Apply independently to R/B: output = alpha*target + (1-alpha)*previous.
         * Confidence belongs to the decision aggregator, not this filter. */
        controls->wb_red_q8 = (uint16_t)((controls->wb_red_q8 * (65536u - alpha) +
                                          target_red * alpha + 32768u) / 65536u);
        controls->wb_blue_q8 = (uint16_t)((controls->wb_blue_q8 * (65536u - alpha) +
                                           target_blue * alpha + 32768u) / 65536u);
    } else {
        controls->wb_red_q8 = (uint16_t)((controls->wb_red_q8 * (100u - speed) +
                                          target_red * speed + 50u) / 100u);
        controls->wb_blue_q8 = (uint16_t)((controls->wb_blue_q8 * (100u - speed) +
                                           target_blue * speed + 50u) / 100u);
    }
    if (cct_kelvin) *cct_kelvin = target_cct;
}

void isp_awb_update_for_lux_stateful(const isp_stats_t *stats, const isp_tuning_t *tuning,
                    isp_controls_t *controls, int32_t lux, isp_awb_state_t *state,
                    isp_awb_screening_result_t *result)
{
    awb_update_for_lux_stateful(stats, tuning, controls, lux, state, result, NULL);
}

void isp_awb_update_for_lux_stateful_debug(const isp_stats_t *stats,
                    const isp_tuning_t *tuning, isp_controls_t *controls,
                    int32_t lux, isp_awb_state_t *state, isp_3a_debug_result_t *debug)
{
    uint32_t cct = 0u;
    awb_update_for_lux_stateful(stats, tuning, controls, lux, state,
                              debug ? &debug->awb_screening : NULL, &cct);
    if (!debug) return;
    if (stats && (stats->valid_mask & ISP_STATS_VALID_AWB_ZONES))
        debug->valid_mask |= ISP_3A_DEBUG_VALID_AWB_SCREENING;
    if (cct) {
        debug->cct_kelvin = cct;
        debug->valid_mask |= ISP_3A_DEBUG_VALID_CCT;
        debug->valid_mask &= ~ISP_3A_DEBUG_CCT_INITIAL;
    }
}

void isp_awb_update_for_lux_debug(const isp_stats_t *stats, const isp_tuning_t *tuning,
                    isp_controls_t *controls, int32_t lux,
                    isp_awb_screening_result_t *result)
{
    isp_awb_update_for_lux_stateful(stats, tuning, controls, lux, NULL, result);
}

void isp_awb_update(const isp_stats_t *stats, const isp_tuning_t *tuning,
                    isp_controls_t *controls)
{
    isp_awb_update_for_lux_debug(stats, tuning, controls, 0, 0);
}

isp_status_t isp_awb_startup_controls(const isp_tuning_t *tuning, isp_controls_t *controls)
{
    if (!tuning || !controls || isp_awb_screening_validate(&tuning->awb) != ISP_OK)
        return ISP_EINVAL;
    if (tuning->awb.startup_enabled) {
        controls->wb_red_q8 = tuning->awb.startup_gain_q8[0];
        controls->wb_blue_q8 = tuning->awb.startup_gain_q8[2];
    }
    return ISP_OK;
}
