/* Pure IQ resolution for decoded per-block tuning and legacy gain-point
 * packages. Select/interpolate parameters here; HAL/backend owns hardware
 * programming and frame activation. Shared 3A/ISP arithmetic lives in
 * isp_trigger_interpolation.h and iq_interpolation.c.
 */
#include <stdint.h>
#include <string.h>
#include "isp/isp_iq.h"
#include "isp/isp_iq_setting.h"
#include "isp/isp_trigger_interpolation.h"

#define CCM_V1_HEADER_SIZE 4u
#define CCM_V1_PROFILE_SIZE 30u
#define CCM_V2_HEADER_SIZE 8u
#define CCM_V2_PROFILE_SIZE 28u
#define CCM_V2_REGION_SIZE 12u
#define CCM_V2_CCT_SIZE 12u
#define CCM_BLEND_PROFILE_ID 0xFFFFu

static uint16_t rd16(const uint8_t *p)
{ return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }

static uint32_t rd32(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static int32_t rds32(const uint8_t *p)
{
    uint32_t value = rd32(p);
    return value <= 0x7FFFFFFFu ? (int32_t)value :
           (int32_t)((int64_t)value - 0x100000000LL);
}

static int16_t rds16(const uint8_t *p)
{
    uint16_t v = rd16(p);
    return (int16_t)(v <= 32767u ? (int32_t)v : (int32_t)v - 65536);
}

static const isp_pipeline_block_view_t *find_block(
    const isp_pipeline_block_set_t *blocks, uint16_t id)
{
    uint16_t i;
    if (!blocks || blocks->count > ISP_PIPELINE_BLOCK_MAX) return NULL;
    for (i = 0u; i < blocks->count; ++i)
        if (blocks->blocks[i].block_id == id) return &blocks->blocks[i];
    return NULL;
}

static int valid_gain_records(const uint8_t *p, uint32_t header, uint32_t stride)
{
    uint32_t i;
    int32_t previous_max = 0;
    for (i = 0u; i < 8u; ++i) {
        const uint8_t *r = p + header + i * stride;
        int32_t minimum = rds32(r), maximum = rds32(r + 4u);
        if (minimum < (1 << 16) || maximum < minimum ||
            (i && minimum <= previous_max) || rd16(r + 8u) < 1u ||
            rd16(r + 10u) < rd16(r + 8u) || rd16(r + 10u) > 20000u)
            return 0;
        previous_max = maximum;
    }
    return 1;
}

static void select_gain_records(const uint8_t *p, uint32_t header, uint32_t stride,
                                 uint32_t gain_q8, uint32_t *left,
                                 uint32_t *right, uint32_t *weight)
{
    uint32_t i;
    int32_t gain = gain_q8 <= 0x7FFFFFu ? (int32_t)(gain_q8 << 8) : 0x7FFFFFFF;
    *weight = 0u;
    for (i = 0u; i < 8u; ++i) {
        const uint8_t *r = p + header + i * stride;
        if (gain <= rds32(r + 4u)) {
            *left = *right = i;
            if (i && gain < rds32(r)) {
                *left = i - 1u;
                *weight = isp_iq_interpolation_weight_q16(gain,
                            rds32(r - stride + 4u), rds32(r));
            }
            return;
        }
    }
    *left = *right = 7u;
}

isp_status_t isp_iq_blc_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8,
                               isp_frame_iq_setting_t *out)
{
    const uint8_t *p, *record;
    uint32_t i, j, selected;
    if (!block || block->block_id != ISP_PIPELINE_BLC || !block->payload || !out)
        return ISP_EINVAL;
    p = block->payload;
    if (block->schema_revision == 1u) {
        if (block->size != 66u || p[0] > 1u || p[1] > 1u || p[2] > 3u || p[3] ||
            rd16(p + 4u) < 256u || rd16(p + 6u) <= rd16(p + 4u) ||
            rd16(p + 8u) <= rd16(p + 6u)) return ISP_EINVAL;
        for (i = 0u; i < 4u; ++i) {
            record = p + 10u + i * 14u;
            for (j = 0u; j < 5u; ++j)
                if (rd16(record + j * 2u) > 4095u) return ISP_EINVAL;
            if (rd32(record + 10u) > 262143u) return ISP_EINVAL;
        }
        selected = analog_gain_q8 ? 0u : p[2];
        if (analog_gain_q8)
            for (i = 0u; i < 3u; ++i)
                if (analog_gain_q8 >= rd16(p + 4u + i * 2u)) ++selected;
        record = p + 10u + selected * 14u;
        out->blc_bank = (uint8_t)selected;
        out->blc_enable = p[0];
        out->blc_shared_pedestal = rd16(record);
        for (j = 0u; j < 4u; ++j) {
            out->blc_offset[j] = rd16(record + 2u + j * 2u);
            out->blc_scale_q16[j] = rd32(record + 10u);
        }
    } else if (block->schema_revision == 2u) {
        if (block->size != 228u || p[0] > 1u || p[1] != 8u || p[2] || p[3])
            return ISP_EINVAL;
        for (i = 0u; i < 8u; ++i) {
            record = p + 4u + i * 28u;
            if (rd16(record) != (1u << i)) return ISP_EINVAL;
            for (j = 0u; j < 5u; ++j)
                if (rd16(record + 2u + j * 2u) > 4095u) return ISP_EINVAL;
            for (j = 0u; j < 4u; ++j)
                if (rd32(record + 12u + j * 4u) > 262143u) return ISP_EINVAL;
        }
        selected = 0u;
        if (analog_gain_q8)
            for (i = 1u; i < 8u; ++i)
                if (analog_gain_q8 >= (256u << i)) selected = i;
        record = p + 4u + selected * 28u;
        out->blc_bank = 0u; /* FTEL can stage the selected software profile in G0. */
        out->blc_enable = p[0];
        out->blc_shared_pedestal = rd16(record + 2u);
        for (j = 0u; j < 4u; ++j) {
            out->blc_offset[j] = rd16(record + 4u + j * 2u);
            out->blc_scale_q16[j] = rd32(record + 12u + j * 4u);
        }
    } else if (block->schema_revision == 3u) {
        uint32_t right, weight;
        const uint8_t *other;
        if (block->size != 324u || p[0] > 1u || p[1] != 8u || p[2] || p[3] ||
            !valid_gain_records(p, 4u, 40u)) return ISP_EINVAL;
        for (i = 0u; i < 8u; ++i) {
            record = p + 4u + i * 40u;
            if (rd16(record + 22u)) return ISP_EINVAL;
            for (j = 0u; j < 5u; ++j)
                if (rd16(record + 12u + j * 2u) > 4095u) return ISP_EINVAL;
            for (j = 0u; j < 4u; ++j)
                if (rd32(record + 24u + j * 4u) > 262143u) return ISP_EINVAL;
        }
        select_gain_records(p, 4u, 40u, analog_gain_q8, &selected, &right, &weight);
        record = p + 4u + selected * 40u; other = p + 4u + right * 40u;
        out->blc_bank = 0u;
        out->blc_enable = p[0];
        out->blc_shared_pedestal = (uint16_t)isp_iq_lerp_q16(rd16(record + 12u), rd16(other + 12u), weight);
        for (j = 0u; j < 4u; ++j) {
            out->blc_offset[j] = (uint16_t)isp_iq_lerp_q16(rd16(record + 14u + j * 2u),
                                                        rd16(other + 14u + j * 2u), weight);
            out->blc_scale_q16[j] = (uint32_t)isp_iq_lerp_q16((int32_t)rd32(record + 24u + j * 4u),
                                                           (int32_t)rd32(other + 24u + j * 4u), weight);
        }
    } else return ISP_EINVAL;
    out->blc_schema_revision = (uint8_t)block->schema_revision;
    out->blc_profile_index = (uint8_t)selected;
    out->blc_range_scale_enable = block->schema_revision == 1u ? p[1] : 1u;
    return ISP_OK;
}

isp_status_t isp_iq_lsc_validate(const isp_pipeline_block_view_t *block)
{
    const uint8_t *p;
    uint32_t nx, ny, count, stride, offset, i, j, size, header;
    int32_t previous_lux_max = 0;
    if (!block || block->block_id != ISP_PIPELINE_LSC || !block->payload || block->size < 8u)
        return ISP_EINVAL;
    p = block->payload; size = block->size; nx = p[1]; ny = p[2];
    if (p[0] > 1u || nx < 2u || nx > 32u || ny < 2u || ny > 32u)
        return ISP_EINVAL;
    stride = 1u + nx * ny * 16u;
    if (block->schema_revision == 1u) {
        if (p[3] > 2u || rd32(p + 4u) > 65536u || size != 8u + 3u * stride)
            return ISP_EINVAL;
        header = 8u; count = 3u;
    } else if (block->schema_revision == 2u) {
        if (size < 12u || !p[3] || p[3] > 32u || !rd16(p + 4u) ||
            rd16(p + 4u) > 255u || rd16(p + 6u) || rd32(p + 8u) > 65536u)
            return ISP_EINVAL;
        header = 12u; count = rd16(p + 4u);
        if (header + count * stride > size) return ISP_EINVAL;
    } else return ISP_EINVAL;
    for (i = 0u; i < count; ++i) {
        const uint8_t *mesh = p + header + i * stride;
        if (mesh[0] != i) return ISP_EINVAL;
        for (j = 0u; j < nx * ny * 4u; ++j)
            if (rd32(mesh + 1u + j * 4u) >
                (block->schema_revision == 2u ? 1048576u : 2097151u)) return ISP_EINVAL;
    }
    if (block->schema_revision == 1u) return ISP_OK;
    offset = header + count * stride;
    for (i = 0u; i < p[3]; ++i) {
        int32_t low, high, previous_cct_max = 0;
        uint32_t leaves;
        if (size - offset < 12u) return ISP_EINVAL;
        low = rds32(p + offset); high = rds32(p + offset + 4u);
        leaves = rd16(p + offset + 8u);
        if (low > high || !leaves || leaves > 32u || rd16(p + offset + 10u) ||
            (i && low <= previous_lux_max)) return ISP_EINVAL;
        previous_lux_max = high; offset += 12u;
        for (j = 0u; j < leaves; ++j) {
            if (size - offset < 12u) return ISP_EINVAL;
            low = rds32(p + offset); high = rds32(p + offset + 4u);
            if (low < (1 << 16) || high > (20000 << 16) || low > high ||
                (j && low <= previous_cct_max) || rd16(p + offset + 8u) >= count ||
                rd16(p + offset + 10u)) return ISP_EINVAL;
            previous_cct_max = high; offset += 12u;
        }
    }
    return offset == size ? ISP_OK : ISP_EINVAL;
}

static void lsc_select_cct(const uint8_t *region, int32_t cct,
                           uint16_t ids[2], uint32_t *weight)
{
    const uint8_t *leaf = region + 12u, *previous = NULL;
    uint32_t i, count = rd16(region + 8u);
    *weight = 0u;
    for (i = 0u; i < count; ++i, previous = leaf, leaf += 12u) {
        if (cct <= rds32(leaf + 4u)) {
            ids[0] = ids[1] = rd16(leaf + 8u);
            if (previous && cct < rds32(leaf)) {
                ids[0] = rd16(previous + 8u);
                *weight = isp_iq_interpolation_weight_q16(cct,
                    rds32(previous + 4u), rds32(leaf));
            }
            return;
        }
    }
    ids[0] = ids[1] = rd16(previous + 8u);
}

isp_status_t isp_iq_lsc_setting(const isp_pipeline_block_view_t *block,
    const isp_iq_trigger_context_t *triggers, isp_lsc_setting_t *out)
{
    const uint8_t *p, *region, *previous = NULL;
    isp_lsc_setting_t result = {0};
    uint32_t i, stride;
    int32_t cct, lux;
    const uint32_t known = ISP_IQ_TRIGGER_VALID_GAIN |
        ISP_IQ_TRIGGER_VALID_LUX | ISP_IQ_TRIGGER_VALID_CCT;
    if (!out || isp_iq_lsc_validate(block) != ISP_OK ||
        (triggers && (triggers->valid_mask & ~known))) return ISP_EINVAL;
    p = block->payload;
    result.enabled = p[0]; result.nx = p[1]; result.ny = p[2];
    result.strength_q16 = rd32(p + (block->schema_revision == 2u ? 8u : 4u));
    if (block->schema_revision == 1u) {
        for (i = 0u; i < 4u; ++i) result.mesh_id[i] = p[3];
    } else if (triggers && (triggers->valid_mask & ISP_IQ_TRIGGER_VALID_CCT)) {
        if (triggers->cct_kelvin < 1000u || triggers->cct_kelvin > 20000u)
            return ISP_EINVAL;
        cct = (int32_t)(triggers->cct_kelvin << 16);
        stride = 1u + (uint32_t)p[1] * p[2] * 16u;
        region = p + 12u + rd16(p + 4u) * stride;
        /* Without measured Lux, the first region remains the startup region. */
        lux = triggers->valid_mask & ISP_IQ_TRIGGER_VALID_LUX ?
            triggers->lux_index_q16_16 : rds32(region);
        for (i = 0u; i < p[3]; ++i) {
            if (lux <= rds32(region + 4u)) {
                lsc_select_cct(region, cct, result.mesh_id + 2u, result.cct_weight_q16 + 1u);
                if (previous && lux < rds32(region)) {
                    lsc_select_cct(previous, cct, result.mesh_id, result.cct_weight_q16);
                    result.lux_weight_q16 = isp_iq_interpolation_weight_q16(lux,
                        rds32(previous + 4u), rds32(region));
                } else {
                    result.mesh_id[0] = result.mesh_id[2];
                    result.mesh_id[1] = result.mesh_id[3];
                    result.cct_weight_q16[0] = result.cct_weight_q16[1];
                }
                break;
            }
            previous = region;
            region += 12u + (uint32_t)rd16(region + 8u) * 12u;
        }
        if (i == p[3]) {
            lsc_select_cct(previous, cct, result.mesh_id, result.cct_weight_q16);
            result.mesh_id[2] = result.mesh_id[0];
            result.mesh_id[3] = result.mesh_id[1];
            result.cct_weight_q16[1] = result.cct_weight_q16[0];
        }
    }
    *out = result;
    return ISP_OK;
}

isp_status_t isp_iq_lsc_coefficient(const isp_pipeline_block_view_t *block,
    const isp_lsc_setting_t *setting, uint32_t index, uint32_t *coefficient_q18)
{
    uint32_t count, values, stride, header, i;
    int32_t coefficients[4], left, right;
    if (!block || !block->payload || !setting || !coefficient_q18 ||
        block->block_id != ISP_PIPELINE_LSC || block->size < 8u ||
        (block->schema_revision != 1u && block->schema_revision != 2u)) return ISP_EINVAL;
    values = (uint32_t)block->payload[1] * block->payload[2] * 4u;
    header = block->schema_revision == 2u ? 12u : 8u;
    if (block->size < header || block->payload[1] < 2u || block->payload[1] > 32u ||
        block->payload[2] < 2u || block->payload[2] > 32u || index >= values ||
        setting->nx != block->payload[1] || setting->ny != block->payload[2] ||
        setting->lux_weight_q16 > 65536u || setting->cct_weight_q16[0] > 65536u ||
        setting->cct_weight_q16[1] > 65536u) return ISP_EINVAL;
    count = block->schema_revision == 2u ? rd16(block->payload + 4u) : 3u;
    stride = 1u + values * 4u;
    if (!count || count > 255u || header + count * stride > block->size) return ISP_EINVAL;
    for (i = 0u; i < 4u; ++i) {
        if (setting->mesh_id[i] >= count) return ISP_EINVAL;
        coefficients[i] = (int32_t)rd32(block->payload + header +
            (uint32_t)setting->mesh_id[i] * stride + 1u + index * 4u);
        if (coefficients[i] < 0 || coefficients[i] >
            (block->schema_revision == 2u ? 1048576 : 2097151)) return ISP_EINVAL;
    }
    left = isp_iq_lerp_q16(coefficients[0], coefficients[1], setting->cct_weight_q16[0]);
    right = isp_iq_lerp_q16(coefficients[2], coefficients[3], setting->cct_weight_q16[1]);
    *coefficient_q18 = (uint32_t)isp_iq_lerp_q16(left, right, setting->lux_weight_q16);
    return ISP_OK;
}

isp_status_t isp_iq_bpc_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8,
                               uint32_t width, uint32_t height,
                               isp_bpc_setting_t *out)
{
    const uint8_t *p, *record, *other;
    isp_bpc_setting_t result;
    uint32_t i, j, selected = 0u, right, weight = 0u, count;
    uint32_t base, stride, values_offset, previous_x = 0u, previous_y = 0u;
    if (!block || block->block_id != ISP_PIPELINE_BPC ||
        (block->schema_revision != 3u && block->schema_revision != 4u) ||
        !block->payload || !out || !width || width > 65536u || !height || height > 65536u)
        return ISP_EINVAL;
    base = block->schema_revision == 4u ? 200u : 120u;
    stride = block->schema_revision == 4u ? 24u : 14u;
    values_offset = block->schema_revision == 4u ? 12u : 2u;
    if (block->size < base) return ISP_EINVAL;
    p = block->payload;
    count = rd16(p + 4u);
    if (p[0] > 1u || p[1] > 1u || p[2] > 1u || p[3] != 8u ||
        count > 1024u || rd16(p + 6u) || block->size != base + count * 4u ||
        (block->schema_revision == 4u && !valid_gain_records(p, 8u, stride)))
        return ISP_EINVAL;
    for (i = 0u; i < 8u; ++i) {
        record = p + 8u + i * stride;
        if (block->schema_revision == 3u && rd16(record) != (1u << i)) return ISP_EINVAL;
        for (j = 2u; j < 6u; ++j)
            if (rd16(record + values_offset + j * 2u) > 4095u) return ISP_EINVAL;
        if (block->schema_revision == 3u && analog_gain_q8 >= (256u << i)) selected = i;
    }
    right = selected;
    if (block->schema_revision == 4u)
        select_gain_records(p, 8u, stride, analog_gain_q8, &selected, &right, &weight);
    for (i = 0u; i < count; ++i) {
        uint32_t x = rd16(p + base + i * 4u);
        uint32_t y = rd16(p + base + 2u + i * 4u);
        if (x >= width || y >= height ||
            (i && (y < previous_y || (y == previous_y && x <= previous_x))))
            return ISP_EINVAL;
        previous_x = x; previous_y = y;
    }
    memset(&result, 0, sizeof(result));
    result.enabled = p[0]; result.color_threshold_enable = p[1];
    result.factory_enable = p[2]; result.profile_index = (uint8_t)selected;
    result.factory_count = (uint16_t)count;
    result.factory_coordinates = p + base;
    record = p + 8u + selected * stride; other = p + 8u + right * stride;
    for (i = 0u; i < 6u; ++i)
        result.threshold[i] = (uint16_t)isp_iq_lerp_q16(rd16(record + values_offset + i * 2u),
                                                      rd16(other + values_offset + i * 2u), weight);
    *out = result;
    return ISP_OK;
}

isp_status_t isp_iq_cnf_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8, isp_cnf_setting_t *out)
{
    const uint8_t *p, *left, *right;
    isp_cnf_setting_t result;
    uint32_t i, lower, upper, weight;
    if (!block || block->block_id != ISP_PIPELINE_CNF || !block->payload || !out)
        return ISP_EINVAL;
    p = block->payload;
    memset(&result, 0, sizeof(result));
    if (block->schema_revision == 1u) {
        if (block->size != 6u || p[0] > 1u || p[1] ||
            rd16(p + 2u) > 510u || rd16(p + 4u) > 255u) return ISP_EINVAL;
        result.chroma_threshold = rd16(p + 2u);
        result.luma_threshold = rd16(p + 4u);
        result.chroma_blend_q8 = 256u;
    } else if (block->schema_revision == 2u || block->schema_revision == 3u) {
        if (block->size != 164u || p[0] > 1u || p[1] != 8u || p[2] || p[3] ||
            !valid_gain_records(p, 4u, 20u)) return ISP_EINVAL;
        for (i = 0u; i < 8u; ++i) {
            const uint8_t *r = p + 4u + i * 20u;
            if ((block->schema_revision == 2u && rd16(r + 12u) > 510u) ||
                rd16(r + 14u) > (block->schema_revision == 3u ? 7u : 255u) ||
                rd16(r + 16u) > 256u || rd16(r + 18u)) return ISP_EINVAL;
        }
        select_gain_records(p, 4u, 20u, analog_gain_q8, &lower, &upper, &weight);
        left = p + 4u + lower * 20u; right = p + 4u + upper * 20u;
        result.profile_index = (uint8_t)lower;
        result.chroma_threshold = (uint16_t)isp_iq_lerp_q16(rd16(left + 12u), rd16(right + 12u), weight);
        result.luma_threshold = (uint16_t)isp_iq_lerp_q16(rd16(left + 14u), rd16(right + 14u), weight);
        result.chroma_blend_q8 = (uint16_t)isp_iq_lerp_q16(rd16(left + 16u), rd16(right + 16u), weight);
    } else return ISP_EINVAL;
    if (block->schema_revision == 3u) {
        result.mas_valid = 1u;
        result.epsilon = result.chroma_threshold;
        result.radius = (uint8_t)rd16((weight < 32768u ? left : right) + 14u);
        result.blend_weight_q8 = result.chroma_blend_q8;
        result.chroma_threshold = result.luma_threshold = result.chroma_blend_q8 = 0u;
    }
    result.enabled = p[0];
    *out = result;
    return ISP_OK;
}

isp_status_t isp_iq_noise_setting(const isp_pipeline_block_view_t *block,
                                 uint32_t analog_gain_q8, isp_noise_setting_t *out)
{
    isp_noise_setting_t result;
    const uint8_t *p, *left, *right;
    uint16_t values[27];
    uint32_t i, lower, upper, weight, stride;
    if (!block || block->block_id != ISP_PIPELINE_NOISE_2D || !block->payload || !out)
        return ISP_EINVAL;
    p = block->payload;
    memset(&result, 0, sizeof(result));
    result.levels = 3u;
    for (i = 0u; i < 4u; ++i) {
        result.subband_l2_scale_q8[i] = 256u;
        result.subband_l3_scale_q8[i] = 256u;
    }
    if (block->schema_revision == 1u) {
        if (block->size != 1u || p[0] > 1u) return ISP_EINVAL;
        result.median_prefilter_enabled = 1u;
        result.variance_scale_q8 = result.blend_q8 = 256u;
        result.variance_max = 65535u;
        for (i = 0u; i < 4u; ++i) result.subband_scale_q8[i] = 256u;
    } else if (block->schema_revision == 2u || block->schema_revision == 3u) {
        stride = block->schema_revision == 3u ? 84u : 68u;
        if (block->size != 4u + 8u * stride || p[0] > 1u || p[1] > 2u || p[2] != 8u || p[3] ||
            !valid_gain_records(p, 4u, stride)) return ISP_EINVAL;
        for (i = 0u; i < 8u; ++i) {
            const uint8_t *r = p + 4u + i * stride;
            if (r[12] > 1u || (block->schema_revision == 3u ? (r[13] < 1u || r[13] > 3u) : r[13] != 0u) || rd16(r + 18u) > rd16(r + 20u) ||
                rd16(r + 30u) > 256u) return ISP_EINVAL;
        }
        select_gain_records(p, 4u, stride, analog_gain_q8, &lower, &upper, &weight);
        left = p + 4u + lower * stride; right = p + 4u + upper * stride;
        for (i = 0u; i < 27u; ++i)
            values[i] = (uint16_t)isp_iq_lerp_q16(rd16(left + 14u + i * 2u),
                                                 rd16(right + 14u + i * 2u), weight);
        if (block->schema_revision == 3u) {
            result.levels = weight < 32768u ? left[13] : right[13];
            for (i = 0u; i < 4u; ++i) {
                result.subband_l2_scale_q8[i] = (uint16_t)isp_iq_lerp_q16(rd16(left + 68u + i * 2u), rd16(right + 68u + i * 2u), weight);
                result.subband_l3_scale_q8[i] = (uint16_t)isp_iq_lerp_q16(rd16(left + 76u + i * 2u), rd16(right + 76u + i * 2u), weight);
            }
        }
        result.profile_index = (uint8_t)lower;
        result.mode = p[1];
        result.median_prefilter_enabled = weight < 32768u ? left[12] : right[12];
        result.manual_variance = values[0]; result.variance_scale_q8 = values[1];
        result.variance_min = values[2]; result.variance_max = values[3];
        for (i = 0u; i < 4u; ++i) result.subband_scale_q8[i] = values[4u + i];
        result.blend_q8 = values[8]; result.seed_variance = values[9];
        for (i = 0u; i < 17u; ++i) result.variance_curve[i] = values[10u + i];
    } else return ISP_EINVAL;
    result.enabled = p[0];
    *out = result;
    return ISP_OK;
}

static uint16_t sharp_lerp16(const uint8_t *left, const uint8_t *right,
                               uint32_t offset, uint32_t weight)
{
    return (uint16_t)isp_iq_lerp_q16(rd16(left + offset), rd16(right + offset), weight);
}

isp_status_t isp_iq_sharpness_setting(const isp_pipeline_block_view_t *block,
                                     uint32_t analog_gain_q8,
                                     uint32_t width, uint32_t height,
                                     isp_sharpness_setting_t *out)
{
    isp_sharpness_setting_t result;
    const uint8_t *p, *left, *right, *flags;
    uint32_t count, header, stride, prefix, i, j, lower, upper, weight = 0u;
    if (!block || block->block_id != ISP_PIPELINE_EE || !block->payload || !out ||
        !width || !height || width > 65536u || height > 65536u) return ISP_EINVAL;
    p = block->payload;
    if (block->schema_revision == 1u) {
        if (block->size != 1258u || p[0] > 1u || p[1] > 2u || p[2] != 3u || p[3])
            return ISP_EINVAL;
        count = 3u; header = 4u; stride = 418u; prefix = 0u;
        lower = upper = p[1];
    } else if (block->schema_revision == 2u) {
        if (block->size != 3444u || p[0] > 1u || p[1] != 8u || p[2] || p[3] ||
            !valid_gain_records(p, 4u, 430u)) return ISP_EINVAL;
        count = 8u; header = 4u; stride = 430u; prefix = 12u;
        select_gain_records(p, header, stride, analog_gain_q8, &lower, &upper, &weight);
    } else return ISP_EINVAL;
    for (i = 0u; i < count; ++i) {
        const uint8_t *r = p + header + i * stride + prefix;
        if (r[0] != i || r[1] > 1u || r[2] > 1u || r[3] > 1u ||
            rd16(r + 4u) > 32768u || rd16(r + 6u) > 32768u ||
            rd16(r + 10u) > 8191u || rd16(r + 12u) > 8191u ||
            (r[3] && (rd16(r + 10u) > 2u * (width - 1u) ||
                       rd16(r + 12u) > 2u * (height - 1u)))) return ISP_EINVAL;
        for (j = 0u; j < 3u; ++j) {
            uint32_t value = rd32(r + 14u + j * 4u);
            if (value > 0x7ffffffu ||
                (j && value < rd32(r + 10u + j * 4u)) ||
                (block->schema_revision == 1u && j && value == rd32(r + 10u + j * 4u)))
                return ISP_EINVAL;
        }
        for (j = 0u; j < 4u; ++j)
            if (rd16(r + 26u + j * 2u) > 49152u) return ISP_EINVAL;
        for (j = 0u; j < 192u; ++j)
            if (rd16(r + 34u + j * 2u) > 32768u) return ISP_EINVAL;
    }
    left = p + header + lower * stride + prefix;
    right = p + header + upper * stride + prefix;
    flags = weight < 32768u ? left : right;
    memset(&result, 0, sizeof(result));
    result.enabled = p[0]; result.profile_index = (uint8_t)lower;
    result.resident_profile = block->schema_revision == 1u ? p[1] : 0u;
    result.activity_enable = flags[1]; result.contrast_enable = flags[2]; result.radial_enable = flags[3];
    result.alpha_q15 = sharp_lerp16(left, right, 4u, weight);
    result.beta_q15 = sharp_lerp16(left, right, 6u, weight);
    result.clamp_pos = (uint8_t)isp_iq_lerp_q16(left[8], right[8], weight);
    result.clamp_neg = (uint8_t)isp_iq_lerp_q16(left[9], right[9], weight);
    for (i = 0u; i < 2u; ++i)
        result.radial_center_x2[i] = sharp_lerp16(left, right, 10u + i * 2u, weight);
    /* Radial-disabled profiles may carry centers outside a smaller frame.
     * Interpolation must not make such a center active via a neighboring flag. */
    if (result.radial_enable &&
        (result.radial_center_x2[0] > 2u * (width - 1u) ||
         result.radial_center_x2[1] > 2u * (height - 1u))) return ISP_EINVAL;
    for (i = 0u; i < 3u; ++i)
        result.radial_r2_thresholds[i] = (uint32_t)isp_iq_lerp_q16(
            (int32_t)rd32(left + 14u + i * 4u), (int32_t)rd32(right + 14u + i * 4u), weight);
    for (i = 0u; i < 4u; ++i)
        result.radial_gain_q15[i] = sharp_lerp16(left, right, 26u + i * 2u, weight);
    for (i = 0u; i < 64u; ++i) {
        result.activity_lut_q15[i] = sharp_lerp16(left, right, 34u + i * 2u, weight);
        result.luma_lut_q15[i] = sharp_lerp16(left, right, 162u + i * 2u, weight);
    }
    for (i = 0u; i < 32u; ++i) {
        result.contrast_pos_lut_q15[i] = sharp_lerp16(left, right, 290u + i * 2u, weight);
        result.contrast_neg_lut_q15[i] = sharp_lerp16(left, right, 354u + i * 2u, weight);
    }
    *out = result;
    return ISP_OK;
}

static const uint8_t *ccm_profile_v2(const uint8_t *payload, uint8_t count,
                                     uint8_t profile_id)
{
    uint32_t i;
    for (i = 0u; i < count; ++i) {
        const uint8_t *record = payload + CCM_V2_HEADER_SIZE +
                                i * CCM_V2_PROFILE_SIZE;
        if (record[0] == profile_id) return record;
    }
    return NULL;
}

static int gamma_valid_curve(const uint8_t *p)
{
    uint32_t i;
    uint16_t previous = 0u;
    for (i = 0u; i < 256u; ++i) {
        uint16_t value = rd16(p + i * 2u);
        if (value > 4095u || value < previous) return 0;
        previous = value;
    }
    return 1;
}

static int gamma_valid_v2(const uint8_t *p, uint32_t size, uint32_t *tree_offset)
{
    uint32_t count, regions, offset, i, j;
    int32_t previous_lux_max = 0;
    if (size < 8u || p[0] > 1u || !p[1] || p[1] > 32u ||
        !rd16(p + 2u) || rd16(p + 2u) > 255u ||
        rd16(p + 4u) != 256u || rd16(p + 6u)) return 0;
    regions = p[1]; count = rd16(p + 2u);
    offset = 8u + count * 512u;
    if (offset > size) return 0;
    for (i = 0u; i < count; ++i)
        if (!gamma_valid_curve(p + 8u + i * 512u)) return 0;
    *tree_offset = offset;
    for (i = 0u; i < regions; ++i) {
        int32_t low, high, previous_cct_max = 0;
        uint16_t leaves;
        if (size - offset < 12u) return 0;
        low = rds32(p + offset); high = rds32(p + offset + 4u);
        leaves = rd16(p + offset + 8u);
        if (low > high || !leaves || leaves > 32u || rd16(p + offset + 10u) ||
            (i && low <= previous_lux_max)) return 0;
        previous_lux_max = high; offset += 12u;
        for (j = 0u; j < leaves; ++j) {
            if (size - offset < 12u) return 0;
            low = rds32(p + offset); high = rds32(p + offset + 4u);
            if (low < (1 << 16) || high > (20000 << 16) || low > high ||
                (j && low <= previous_cct_max) || rd16(p + offset + 8u) >= count ||
                rd16(p + offset + 10u)) return 0;
            previous_cct_max = high; offset += 12u;
        }
    }
    return offset == size;
}

static void gamma_copy_curve(const uint8_t *p, uint16_t id, uint16_t out[256])
{
    uint32_t i;
    const uint8_t *curve = p + 8u + (uint32_t)id * 512u;
    for (i = 0u; i < 256u; ++i) out[i] = rd16(curve + i * 2u);
}

static void gamma_eval_cct(const uint8_t *p, const uint8_t *region,
                      int32_t cct, uint16_t out[256])
{
    const uint8_t *leaf = region + 12u, *previous = NULL;
    uint32_t i, j, count = rd16(region + 8u);
    for (i = 0u; i < count; ++i, previous = leaf, leaf += 12u) {
        if (cct <= rds32(leaf + 4u)) {
            if (!previous || cct >= rds32(leaf))
                gamma_copy_curve(p, rd16(leaf + 8u), out);
            else {
                const uint8_t *a = p + 8u + (uint32_t)rd16(previous + 8u) * 512u;
                const uint8_t *b = p + 8u + (uint32_t)rd16(leaf + 8u) * 512u;
                uint32_t weight = isp_iq_interpolation_weight_q16(cct,
                                     rds32(previous + 4u), rds32(leaf));
                for (j = 0u; j < 256u; ++j)
                    out[j] = (uint16_t)isp_iq_lerp_q16(rd16(a + j * 2u),
                                                      rd16(b + j * 2u), weight);
            }
            return;
        }
    }
    gamma_copy_curve(p, rd16(previous + 8u), out);
}

isp_status_t isp_iq_gamma_setting(const isp_pipeline_block_view_t *block,
                                 const isp_iq_trigger_context_t *triggers,
                                 isp_gamma_setting_t *out)
{
    const uint8_t *p, *region, *previous = NULL;
    isp_gamma_setting_t result;
    uint32_t offset, i, j;
    const uint32_t required = ISP_IQ_TRIGGER_VALID_LUX | ISP_IQ_TRIGGER_VALID_CCT;
    const uint32_t known = required | ISP_IQ_TRIGGER_VALID_GAIN;
    if (!block || block->block_id != ISP_PIPELINE_GAMMA || !block->payload || !out)
        return ISP_EINVAL;
    p = block->payload;
    memset(&result, 0, sizeof(result));
    if (block->schema_revision == 1u) {
        if (block->size != 515u || p[0] > 1u || rd16(p + 1u) != 256u ||
            !gamma_valid_curve(p + 3u)) return ISP_EINVAL;
        for (i = 0u; i < 256u; ++i) result.curve[i] = rd16(p + 3u + i * 2u);
    } else if (block->schema_revision == 2u) {
        if (!gamma_valid_v2(p, block->size, &offset) ||
            (triggers && (triggers->valid_mask & ~known))) return ISP_EINVAL;
        if (!triggers || !(triggers->valid_mask & ISP_IQ_TRIGGER_VALID_CCT))
            gamma_copy_curve(p, 0u, result.curve);
        else {
            int32_t lux = triggers->lux_index_q16_16, cct;
            if (triggers->cct_kelvin < 1000u || triggers->cct_kelvin > 20000u)
                return ISP_EINVAL;
            cct = (int32_t)(triggers->cct_kelvin << 16);
            region = p + offset;
            if (!(triggers->valid_mask & ISP_IQ_TRIGGER_VALID_LUX)) {
                /* Before the first AEC measurement use the first Lux region,
                 * while still honoring the AWB startup CCT within that region. */
                gamma_eval_cct(p, region, cct, result.curve);
                result.enabled = p[0];
                *out = result;
                return ISP_OK;
            }
            for (i = 0u; i < p[1]; ++i) {
                if (lux <= rds32(region + 4u)) {
                    if (!previous || lux >= rds32(region))
                        gamma_eval_cct(p, region, cct, result.curve);
                    else {
                        uint16_t left[256], right[256];
                        uint32_t weight = isp_iq_interpolation_weight_q16(lux,
                                             rds32(previous + 4u), rds32(region));
                        gamma_eval_cct(p, previous, cct, left);
                        gamma_eval_cct(p, region, cct, right);
                        for (j = 0u; j < 256u; ++j)
                            result.curve[j] = (uint16_t)isp_iq_lerp_q16(left[j], right[j], weight);
                    }
                    break;
                }
                previous = region;
                region += 12u + (uint32_t)rd16(region + 8u) * 12u;
            }
            if (i == p[1]) gamma_eval_cct(p, previous, cct, result.curve);
        }
    } else return ISP_EINVAL;
    result.enabled = p[0];
    *out = result;
    return ISP_OK;
}

static int valid_ccm_v2(const uint8_t *p, uint32_t size,
                        uint32_t *regions_offset)
{
    uint8_t seen[32] = {0};
    uint32_t offset, i, j;
    uint8_t count, axis, default_id;
    uint16_t region_count;
    int32_t previous_layer_max = 0;
    if (size < CCM_V2_HEADER_SIZE) return 0;
    axis = p[1]; default_id = p[2]; count = p[3];
    region_count = rd16(p + 4u);
    if (p[0] > 1u || axis > ISP_IQ_LAYER1_LUX_INDEX || count == 0u ||
        region_count == 0u || region_count > ISP_IQ_MAX_TRIGGER_REGIONS ||
        rd16(p + 6u) != 0u || size < CCM_V2_HEADER_SIZE +
        (uint32_t)count * CCM_V2_PROFILE_SIZE)
        return 0;
    for (i = 0u; i < count; ++i) {
        const uint8_t *record = p + CCM_V2_HEADER_SIZE + i * CCM_V2_PROFILE_SIZE;
        if (record[1] || record[2] || record[3] || seen[record[0] >> 3] &
            (uint8_t)(1u << (record[0] & 7u))) return 0;
        seen[record[0] >> 3] |= (uint8_t)(1u << (record[0] & 7u));
        for (j = 0u; j < 12u; ++j) {
            int16_t value = rds16(record + 4u + j * 2u);
            if (value < -2048 || value > 2047) return 0;
        }
    }
    if (!(seen[default_id >> 3] & (uint8_t)(1u << (default_id & 7u)))) return 0;
    offset = CCM_V2_HEADER_SIZE + (uint32_t)count * CCM_V2_PROFILE_SIZE;
    *regions_offset = offset;
    for (i = 0u; i < region_count; ++i) {
        int32_t minimum, maximum;
        uint8_t cct_count;
        int32_t previous_cct_max = 0;
        if (offset > size || size - offset < CCM_V2_REGION_SIZE) return 0;
        minimum = rds32(p + offset);
        maximum = rds32(p + offset + 4u);
        cct_count = p[offset + 8u];
        if (minimum > maximum || (axis == ISP_IQ_LAYER1_GAIN &&
            minimum < (1 << 16)) || cct_count == 0u ||
            cct_count > ISP_IQ_MAX_TRIGGER_REGIONS || p[offset + 9u] ||
            p[offset + 10u] || p[offset + 11u] ||
            (i && minimum <= previous_layer_max)) return 0;
        previous_layer_max = maximum;
        offset += CCM_V2_REGION_SIZE;
        for (j = 0u; j < cct_count; ++j) {
            int32_t cct_min, cct_max;
            uint8_t profile_id;
            if (offset > size || size - offset < CCM_V2_CCT_SIZE) return 0;
            cct_min = rds32(p + offset);
            cct_max = rds32(p + offset + 4u);
            profile_id = p[offset + 8u];
            if (cct_min > cct_max || cct_min < (1 << 16) ||
                cct_max > (20000 << 16) || p[offset + 9u] ||
                p[offset + 10u] || p[offset + 11u] ||
                (j && cct_min <= previous_cct_max) ||
                !(seen[profile_id >> 3] & (uint8_t)(1u << (profile_id & 7u))))
                return 0;
            previous_cct_max = cct_max;
            offset += CCM_V2_CCT_SIZE;
        }
    }
    return offset == size;
}

static void profile_values(const uint8_t *profile, int32_t values[12])
{
    uint32_t i;
    for (i = 0u; i < 12u; ++i) values[i] = rds16(profile + 4u + i * 2u);
}

static void blend_profiles(const uint8_t *left, const uint8_t *right,
                           uint32_t weight, int32_t out[12])
{
    uint32_t i;
    for (i = 0u; i < 12u; ++i)
        out[i] = isp_iq_lerp_q16(rds16(left + 4u + i * 2u),
                                 rds16(right + 4u + i * 2u), weight);
}

static void eval_cct_v2(const uint8_t *p, const uint8_t *region,
                        uint32_t cct, int32_t out[12], uint8_t *blended,
                        uint16_t *profile_result)
{
    const uint8_t *leaf;
    int32_t minimum, previous_max = 0;
    uint8_t count = region[8u], i;
    leaf = region + CCM_V2_REGION_SIZE;
    minimum = rds32(leaf);
    if ((int32_t)cct <= minimum) {
        profile_values(ccm_profile_v2(p, p[3], leaf[8u]), out);
        *profile_result = leaf[8u];
        return;
    }
    for (i = 0u; i < count; ++i) {
        int32_t low = rds32(leaf), high = rds32(leaf + 4u);
        const uint8_t *profile = ccm_profile_v2(p, p[3], leaf[8u]);
        if ((int32_t)cct <= high) {
            if ((int32_t)cct >= low || i == 0u) {
                profile_values(profile, out);
                *profile_result = leaf[8u];
            }
            else {
                const uint8_t *previous = leaf - CCM_V2_CCT_SIZE;
                const uint8_t *left_profile = ccm_profile_v2(p, p[3], previous[8u]);
                uint32_t weight = isp_iq_interpolation_weight_q16(
                    (int32_t)cct, previous_max, low);
                blend_profiles(left_profile, profile, weight, out);
                *blended = 1u;
                *profile_result = CCM_BLEND_PROFILE_ID;
            }
            return;
        }
        previous_max = high;
        leaf += CCM_V2_CCT_SIZE;
    }
    /* The loop leaves leaf one record past the final CCT region. */
    leaf -= CCM_V2_CCT_SIZE;
    profile_values(ccm_profile_v2(p, p[3], leaf[8u]), out);
    *profile_result = leaf[8u];
}

static const uint8_t *layer_region_at(const uint8_t *p, uint32_t regions_offset,
                                      uint32_t index)
{
    uint32_t i, offset = regions_offset;
    for (i = 0u; i < index; ++i)
        offset += CCM_V2_REGION_SIZE +
                  (uint32_t)p[offset + 8u] * CCM_V2_CCT_SIZE;
    return p + offset;
}

static void eval_layer1_v2(const uint8_t *p, uint32_t regions_offset,
                           uint16_t region_count, int32_t value, uint32_t cct,
                           int32_t out[12], uint8_t *blended,
                           uint16_t *profile_result)
{
    uint16_t i;
    const uint8_t *region = layer_region_at(p, regions_offset, 0u);
    if (value <= rds32(region)) {
        eval_cct_v2(p, region, cct, out, blended, profile_result);
        return;
    }
    for (i = 0u; i < region_count; ++i) {
        int32_t low = rds32(region), high = rds32(region + 4u);
        if (value <= high) {
            if (value >= low || i == 0u)
                eval_cct_v2(p, region, cct, out, blended, profile_result);
            else {
                const uint8_t *previous = layer_region_at(p, regions_offset, i - 1u);
                int32_t left[12], right[12];
                uint16_t left_profile, right_profile;
                uint32_t weight = isp_iq_interpolation_weight_q16(
                    value, rds32(previous + 4u), low);
                eval_cct_v2(p, previous, cct, left, blended, &left_profile);
                eval_cct_v2(p, region, cct, right, blended, &right_profile);
                for (uint32_t k = 0u; k < 12u; ++k)
                    out[k] = isp_iq_lerp_q16(left[k], right[k], weight);
                *blended = 1u;
                *profile_result = CCM_BLEND_PROFILE_ID;
            }
            return;
        }
        region = layer_region_at(p, regions_offset, i + 1u);
    }
    region = layer_region_at(p, regions_offset, region_count - 1u);
    eval_cct_v2(p, region, cct, out, blended, profile_result);
}

static isp_status_t calculate_ccm_v1(const uint8_t *c, uint32_t size,
                                     uint32_t profile_id,
                                     isp_frame_iq_setting_t *result)
{
    const uint8_t *selected = NULL;
    uint8_t seen[8] = {0};
    uint32_t i;
    if (size < CCM_V1_HEADER_SIZE || c[0] > 1u || c[1] == 0u || c[1] > 8u ||
        c[2] > 7u || c[3] || size != CCM_V1_HEADER_SIZE +
                                      (uint32_t)c[1] * CCM_V1_PROFILE_SIZE)
        return ISP_EINVAL;
    for (i = 0u; i < c[1]; ++i) {
        const uint8_t *record = c + CCM_V1_HEADER_SIZE + i * CCM_V1_PROFILE_SIZE;
        if (record[0] > 7u || record[1] || seen[record[0]] ||
            rd16(record + 2u) < 1000u || rd16(record + 2u) > 20000u)
            return ISP_EINVAL;
        seen[record[0]] = 1u;
        if (record[0] == profile_id) {
            if (selected) return ISP_EINVAL;
            selected = record;
        }
    }
    if (!selected || !seen[c[2]]) return ISP_EINVAL;
    result->ccm_enable = c[0];
    result->ccm_profile_id = (uint16_t)profile_id;
    for (i = 0u; i < 9u; ++i)
        result->ccm_matrix_q3_9[i] = rds16(selected + 6u + i * 2u);
    for (i = 0u; i < 3u; ++i)
        result->ccm_offset_q3_9[i] = rds16(selected + 24u + i * 2u);
    return ISP_OK;
}

isp_status_t isp_iq_frame_setting_with_triggers(
    const isp_pipeline_block_set_t *blocks, const isp_controls_t *controls,
    uint32_t fallback_profile_id, const isp_iq_trigger_context_t *triggers,
    isp_frame_iq_setting_t *out)
{
    const isp_pipeline_block_view_t *blc, *ccm;
    const uint8_t *c;
    isp_frame_iq_setting_t result;
    uint32_t i;
    if (!blocks || !controls || !out || !controls->analog_gain_q8 ||
        controls->wb_red_q8 < 128u || controls->wb_red_q8 > 1024u ||
        controls->wb_blue_q8 < 128u || controls->wb_blue_q8 > 1024u)
        return ISP_EINVAL;
    blc = find_block(blocks, ISP_PIPELINE_BLC);
    ccm = find_block(blocks, ISP_PIPELINE_CCM);
    if (!blc || !ccm ||
        (ccm->schema_revision != 1u && ccm->schema_revision != 2u) ||
        !blc->payload || !ccm->payload)
        return ISP_EINVAL;
    c = ccm->payload;
    memset(&result, 0, sizeof(result));
    if (isp_iq_blc_setting(blc, controls->analog_gain_q8, &result) != ISP_OK)
        return ISP_EINVAL;
    result.wb_gain_q8[0] = (uint16_t)controls->wb_red_q8;
    result.wb_gain_q8[1] = 256u;
    result.wb_gain_q8[2] = (uint16_t)controls->wb_blue_q8;

    if (ccm->schema_revision == 1u) {
        isp_status_t status = calculate_ccm_v1(c, ccm->size,
                                               fallback_profile_id, &result);
        if (status != ISP_OK) return status;
    } else {
        uint32_t regions_offset;
        uint32_t required;
        const uint32_t known_triggers = ISP_IQ_TRIGGER_VALID_GAIN |
            ISP_IQ_TRIGGER_VALID_LUX | ISP_IQ_TRIGGER_VALID_CCT;
        uint8_t blended = 0u;
        uint16_t region_count;
        int32_t axis_value, values[12];
        uint16_t selected_profile;
        uint32_t cct;
        if (!valid_ccm_v2(c, ccm->size, &regions_offset)) return ISP_EINVAL;
        if (triggers && (triggers->valid_mask & ~known_triggers))
            return ISP_EINVAL;
        region_count = rd16(c + 4u);
        required = ISP_IQ_TRIGGER_VALID_CCT |
            (c[1] == ISP_IQ_LAYER1_GAIN ? ISP_IQ_TRIGGER_VALID_GAIN :
                                          ISP_IQ_TRIGGER_VALID_LUX);
        if (!triggers || (triggers->valid_mask & required) != required) {
            const uint8_t *profile = ccm_profile_v2(c, c[3], c[2]);
            if (!profile) return ISP_EINVAL;
            profile_values(profile, values);
            result.ccm_profile_id = c[2];
        } else {
            if (triggers->cct_kelvin < 1000u || triggers->cct_kelvin > 20000u)
                return ISP_EINVAL;
            cct = triggers->cct_kelvin << 16;
            if (c[1] == ISP_IQ_LAYER1_GAIN) {
                if (triggers->analog_gain_q8 > 0x7FFFFFu) return ISP_EINVAL;
                axis_value = (int32_t)(triggers->analog_gain_q8 << 8);
            } else axis_value = triggers->lux_index_q16_16;
            eval_layer1_v2(c, regions_offset, region_count, axis_value, cct,
                           values, &blended, &selected_profile);
            result.ccm_profile_id = selected_profile;
        }
        result.ccm_enable = c[0];
        for (i = 0u; i < 9u; ++i) result.ccm_matrix_q3_9[i] = (int16_t)values[i];
        for (i = 0u; i < 3u; ++i) result.ccm_offset_q3_9[i] = (int16_t)values[i + 9u];
    }
    *out = result;
    return ISP_OK;
}

isp_status_t isp_iq_frame_setting(const isp_pipeline_block_set_t *blocks,
                                  const isp_controls_t *controls,
                                  uint32_t profile_id,
                                  isp_frame_iq_setting_t *out)
{
    return isp_iq_frame_setting_with_triggers(blocks, controls, profile_id,
                                               NULL, out);
}

/* Compatibility path for packages that predate typed pipeline blocks. */
static int32_t lerp(int32_t a, int32_t b, uint32_t pos, uint32_t span)
{
    return isp_trigger_lerp_s32(a, b, isp_trigger_fraction_q16(pos, span));
}

isp_status_t isp_iq_select(const isp_iq_table_t *table, isp_mode_t mode,
                           uint32_t profile_id, uint32_t gain_q8,
                           isp_static_cfg_t *out)
{
    const isp_iq_profile_t *previous = 0;
    uint32_t i, j;
    if (!table || !out || table->count > ISP_MAX_IQ_PROFILES ||
        mode < ISP_MODE_LINEAR || mode > ISP_MODE_IR || profile_id > 7u)
        return ISP_EINVAL;
    for (i = 0; i < table->count; ++i) {
        const isp_iq_profile_t *current = &table->profiles[i];
        uint32_t pos, span;
        if (current->mode != mode || current->profile_id != profile_id) continue;
        if (!previous) {
            if (gain_q8 <= current->gain_q8) {
                *out = current->cfg;
                return ISP_OK;
            }
            previous = current;
            continue;
        }
        if (gain_q8 <= current->gain_q8) {
            span = current->gain_q8 - previous->gain_q8;
            if (span == 0u) return ISP_EINVAL;
            pos = gain_q8 - previous->gain_q8;
            for (j = 0; j < 4; ++j)
                out->black_level[j] = (uint16_t)lerp(previous->cfg.black_level[j],
                                                       current->cfg.black_level[j], pos, span);
            for (j = 0; j < 9; ++j)
                out->ccm_q10[j] = (int16_t)lerp(previous->cfg.ccm_q10[j],
                                                 current->cfg.ccm_q10[j], pos, span);
            out->denoise = (uint16_t)lerp(previous->cfg.denoise,
                                          current->cfg.denoise, pos, span);
            out->sharpen = (uint16_t)lerp(previous->cfg.sharpen,
                                          current->cfg.sharpen, pos, span);
            return ISP_OK;
        }
        previous = current;
    }
    if (!previous) return ISP_EINVAL;
    *out = previous->cfg;
    return ISP_OK;
}

/* Constant-leaf wire decoders. Keep binary knowledge in the IQ component. */
static int fixed_block(const isp_pipeline_block_view_t *b, uint16_t id,
                       uint16_t revision, uint32_t size, const void *out)
{
    return b && out && b->payload && b->block_id == id &&
           b->schema_revision == revision && b->size == size;
}

isp_status_t isp_iq_gtm_setting(const isp_pipeline_block_view_t *b, isp_gtm_setting_t *out)
{
    isp_gtm_setting_t s = {0};
    if (!fixed_block(b, ISP_PIPELINE_GTM, 2u, 137u, out)) return ISP_EINVAL;
    const uint8_t *p = b->payload;
    if (p[0] > 1u || p[1] > 1u || rd16(p+2u) > 255u || !rd16(p+4u) || p[6] > 31u)
        return ISP_EINVAL;
    s.enabled=p[0]; s.manual=p[1]; s.key_q8=rd16(p+2u);
    /* GTM_LWHITE takes UQ8.8 Lwhite. RTL forms lw2_recip itself. */
    s.lwhite_q8=rd16(p+4u); s.roi_log2=p[6];
    for (uint32_t i=0; i<65u; ++i) s.ratio_q8[i]=rd16(p+7u+2u*i);
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_dg_setting(const isp_pipeline_block_view_t *b, isp_dg_setting_t *out)
{
    if (!fixed_block(b, ISP_PIPELINE_DG, 1u, 4u, out)) return ISP_EINVAL;
    const uint8_t *p=b->payload;
    if (p[0]>1u || p[1] || rd16(p+2u)>4095u) return ISP_EINVAL;
    isp_dg_setting_t s={.enabled=p[0],.gain_q8=rd16(p+2u)};
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_csc_setting(const isp_pipeline_block_view_t *b, isp_csc_setting_t *out)
{
    isp_csc_setting_t s={0};
    if (!fixed_block(b, ISP_PIPELINE_CSC, 2u, 24u, out)) return ISP_EINVAL;
    const uint8_t *p=b->payload;
    if (p[0]>1u || p[1]>1u || p[2]>1u || p[3] || rd16(p+4u)>4095u ||
        rds16(p+6u)<-512 || rds16(p+6u)>511) return ISP_EINVAL;
    s.standard=p[0]; s.full_range=p[1]; s.look_enabled=p[2];
    s.contrast_q8=rd16(p+4u); s.brightness=rds16(p+6u);
    for (uint32_t i=0;i<4u;++i) {
        s.chroma_matrix_q14[i]=rds32(p+8u+4u*i);
        if (s.chroma_matrix_q14[i]<-131072 || s.chroma_matrix_q14[i]>131071) return ISP_EINVAL;
    }
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_demosaic_setting(const isp_pipeline_block_view_t *b, isp_demosaic_setting_t *out)
{
    if (!fixed_block(b, ISP_PIPELINE_DEMOSAIC, 2u, 8u, out)) return ISP_EINVAL;
    const uint8_t *p=b->payload;
    isp_demosaic_setting_t s={rd16(p),rd16(p+2u),rd16(p+4u),rd16(p+6u)};
    if (!s.width || s.width>3840u || !s.height || s.height>2160u) return ISP_EINVAL;
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_input_setting(const isp_pipeline_block_view_t *b, isp_input_setting_t *out)
{
    isp_input_setting_t s={0};
    if (!fixed_block(b, ISP_PIPELINE_INPUT_FORMATTER, 2u, 24u, out)) return ISP_EINVAL;
    const uint8_t *p=b->payload;
    if (p[0]!=1u || (p[1]!=10u && p[1]!=12u) || p[2]>3u || p[3] ||
        p[12]>1u || p[13]>3u || p[14]>3u || p[15]) return ISP_EINVAL;
    s.bpp=p[1]; s.bayer_pattern=p[2]; s.width=rd16(p+4u); s.height=rd16(p+6u);
    s.stride_bytes=rd32(p+8u); s.packing=p[12]; s.rotation=p[13]; s.flip=p[14];
    if (s.width<32u || s.width>3840u || s.height<32u || s.height>2160u ||
        (s.width&1u) || (s.height&1u)) return ISP_EINVAL;
    uint32_t group=s.bpp==10u?4u:2u;
    uint32_t minimum=s.packing?(uint32_t)s.width/group*(s.bpp==10u?5u:3u):2u*s.width;
    if ((s.packing && s.width%group) || (s.stride_bytes &&
        (s.stride_bytes<minimum || (!s.packing && (s.stride_bytes&1u))))) return ISP_EINVAL;
    for (uint32_t i=0;i<4u;++i) s.crop[i]=rd16(p+16u+2u*i);
    if ((uint32_t)s.crop[0]+s.crop[1]>(uint32_t)s.width-32u ||
        (uint32_t)s.crop[2]+s.crop[3]>(uint32_t)s.height-32u) return ISP_EINVAL;
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_wb_setting(const isp_pipeline_block_view_t *b, isp_wb_setting_t *out)
{
    isp_wb_setting_t s={0};
    if (!fixed_block(b, ISP_PIPELINE_WB, 1u, 8u, out)) return ISP_EINVAL;
    const uint8_t *p=b->payload;
    if (p[0]>1u || p[1]) return ISP_EINVAL;
    s.enabled=p[0];
    for (uint32_t i=0;i<3u;++i) {
        s.gain_q8[i]=rd16(p+2u+2u*i);
        if (s.gain_q8[i]>4095u) return ISP_EINVAL;
    }
    *out=s; return ISP_OK;
}

isp_status_t isp_iq_bpc_coordinate(const isp_bpc_setting_t *s, uint32_t index,
                                  uint16_t *x, uint16_t *y)
{
    if (!s || !x || !y || !s->factory_coordinates || index>=s->factory_count)
        return ISP_EINVAL;
    *x=rd16(s->factory_coordinates+4u*index);
    *y=rd16(s->factory_coordinates+4u*index+2u);
    return ISP_OK;
}
