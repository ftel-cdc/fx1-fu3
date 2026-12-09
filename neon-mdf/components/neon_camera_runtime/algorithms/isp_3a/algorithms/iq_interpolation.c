#include <string.h>
#include <limits.h>
#include "isp/isp_iq_interpolation.h"
#include "isp/isp_trigger_interpolation.h"

static isp_status_t validate_regions(const isp_iq_cct_region_t *regions,
                                     uint16_t count)
{
    uint16_t i;
    if (!regions || count == 0u || count > ISP_IQ_MAX_TRIGGER_REGIONS)
        return ISP_EINVAL;
    for (i = 0u; i < count; ++i) {
        if (regions[i].min_q16_16 > regions[i].max_q16_16 || !regions[i].values)
            return ISP_EINVAL;
        if (i != 0u && regions[i].min_q16_16 <= regions[i - 1u].max_q16_16)
            return ISP_EINVAL;
    }
    return ISP_OK;
}

static isp_status_t validate_plan(const isp_iq_interpolation_plan_t *plan)
{
    uint16_t i;
    if (!plan || (plan->layer1_axis != ISP_IQ_LAYER1_GAIN &&
                  plan->layer1_axis != ISP_IQ_LAYER1_LUX_INDEX) ||
        !plan->layer1_regions || plan->layer1_region_count == 0u ||
        plan->layer1_region_count > ISP_IQ_MAX_TRIGGER_REGIONS ||
        plan->parameter_count == 0u ||
        plan->parameter_count > ISP_IQ_MAX_INTERP_PARAMS)
        return ISP_EINVAL;
    for (i = 0u; i < plan->layer1_region_count; ++i) {
        const isp_iq_layer1_region_t *region = &plan->layer1_regions[i];
        if (region->min_q16_16 > region->max_q16_16 ||
            validate_regions(region->cct_regions, region->cct_region_count) != ISP_OK)
            return ISP_EINVAL;
        if (i != 0u && region->min_q16_16 <=
                       plan->layer1_regions[i - 1u].max_q16_16)
            return ISP_EINVAL;
    }
    return ISP_OK;
}

int32_t isp_iq_lerp_q16(int32_t a, int32_t b, uint32_t weight)
{
    return isp_trigger_lerp_s32(a, b, weight);
}

uint32_t isp_iq_interpolation_weight_q16(int32_t value, int32_t left,
                                         int32_t right)
{
    return isp_trigger_weight_q16(value, left, right);
}

static void copy_values(const int32_t *source, int32_t *destination,
                        uint16_t count)
{
    memcpy(destination, source, (size_t)count * sizeof(*destination));
}

static void blend_values(const int32_t *left, const int32_t *right,
                         uint32_t weight, int32_t *out, uint16_t count)
{
    uint16_t i;
    for (i = 0u; i < count; ++i)
        out[i] = isp_iq_lerp_q16(left[i], right[i], weight);
}

static void eval_cct(const isp_iq_layer1_region_t *region, int32_t cct,
                     int32_t *out, uint16_t count)
{
    const isp_iq_cct_region_t *regions = region->cct_regions;
    uint16_t i;
    if (cct <= regions[0].min_q16_16) {
        copy_values(regions[0].values, out, count);
        return;
    }
    for (i = 0u; i < region->cct_region_count; ++i) {
        if (cct <= regions[i].max_q16_16) {
            if (cct >= regions[i].min_q16_16 || i == 0u) {
                copy_values(regions[i].values, out, count);
            } else {
                uint32_t weight = isp_iq_interpolation_weight_q16(cct,
                    regions[i - 1u].max_q16_16, regions[i].min_q16_16);
                blend_values(regions[i - 1u].values, regions[i].values,
                             weight, out, count);
            }
            return;
        }
    }
    copy_values(regions[region->cct_region_count - 1u].values, out, count);
}

isp_status_t isp_iq_interpolate_two_layer(
    const isp_iq_interpolation_plan_t *plan,
    const isp_iq_trigger_context_t *triggers,
    int32_t *output,
    uint16_t output_capacity)
{
    int32_t layer1_value, cct_value, result[ISP_IQ_MAX_INTERP_PARAMS];
    uint16_t i;
    uint32_t required_valid;
    const uint32_t known_valid = ISP_IQ_TRIGGER_VALID_GAIN |
        ISP_IQ_TRIGGER_VALID_LUX | ISP_IQ_TRIGGER_VALID_CCT;
    if (!triggers || !output || validate_plan(plan) != ISP_OK ||
        output_capacity < plan->parameter_count ||
        (triggers->valid_mask & ~known_valid))
        return ISP_EINVAL;
    required_valid = ISP_IQ_TRIGGER_VALID_CCT |
        (plan->layer1_axis == ISP_IQ_LAYER1_GAIN ?
            ISP_IQ_TRIGGER_VALID_GAIN : ISP_IQ_TRIGGER_VALID_LUX);
    if ((triggers->valid_mask & required_valid) != required_valid)
        return ISP_EINVAL;
    if (triggers->cct_kelvin < 1000u || triggers->cct_kelvin > 20000u)
        return ISP_EINVAL;
    cct_value = (int32_t)(triggers->cct_kelvin << 16);
    if (plan->layer1_axis == ISP_IQ_LAYER1_GAIN) {
        if (triggers->analog_gain_q8 > ((uint32_t)INT32_MAX >> 8))
            return ISP_EINVAL;
        layer1_value = (int32_t)(triggers->analog_gain_q8 << 8);
    } else {
        layer1_value = triggers->lux_index_q16_16;
    }

    if (layer1_value <= plan->layer1_regions[0].min_q16_16) {
        eval_cct(&plan->layer1_regions[0], cct_value, result, plan->parameter_count);
    } else {
        for (i = 0u; i < plan->layer1_region_count; ++i) {
            const isp_iq_layer1_region_t *region = &plan->layer1_regions[i];
            if (layer1_value <= region->max_q16_16) {
                if (layer1_value >= region->min_q16_16 || i == 0u) {
                    eval_cct(region, cct_value, result, plan->parameter_count);
                } else {
                    int32_t left[ISP_IQ_MAX_INTERP_PARAMS];
                    int32_t right[ISP_IQ_MAX_INTERP_PARAMS];
                    uint32_t weight = isp_iq_interpolation_weight_q16(layer1_value,
                        plan->layer1_regions[i - 1u].max_q16_16,
                        region->min_q16_16);
                    eval_cct(&plan->layer1_regions[i - 1u], cct_value,
                             left, plan->parameter_count);
                    eval_cct(region, cct_value, right, plan->parameter_count);
                    blend_values(left, right, weight, result, plan->parameter_count);
                }
                memcpy(output, result,
                       (size_t)plan->parameter_count * sizeof(*output));
                return ISP_OK;
            }
        }
        eval_cct(&plan->layer1_regions[plan->layer1_region_count - 1u],
                 cct_value, result, plan->parameter_count);
    }
    memcpy(output, result, (size_t)plan->parameter_count * sizeof(*output));
    return ISP_OK;
}
