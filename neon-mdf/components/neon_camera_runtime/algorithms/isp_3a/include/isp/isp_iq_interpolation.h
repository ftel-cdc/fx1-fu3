#ifndef ISP_IQ_INTERPOLATION_H
#define ISP_IQ_INTERPOLATION_H

#include <stdint.h>
#include "isp_types.h"

#define ISP_IQ_MAX_TRIGGER_REGIONS 32u
#define ISP_IQ_MAX_INTERP_PARAMS 64u

#define ISP_IQ_TRIGGER_VALID_GAIN (1u << 0)
#define ISP_IQ_TRIGGER_VALID_LUX  (1u << 1)
#define ISP_IQ_TRIGGER_VALID_CCT  (1u << 2)

typedef enum {
    ISP_IQ_LAYER1_GAIN = 0,
    ISP_IQ_LAYER1_LUX_INDEX = 1
} isp_iq_layer1_axis_t;

/* All region endpoints use signed Q16.16. Parameter values remain in their
 * declared integer/Q format; interpolation preserves that representation.
 * Each leaf's values array must contain plan.parameter_count elements; the
 * compiler/authoring layer is responsible for validating that range/shape. */
typedef struct {
    int32_t min_q16_16;
    int32_t max_q16_16;
    const int32_t *values;
} isp_iq_cct_region_t;

typedef struct {
    int32_t min_q16_16;
    int32_t max_q16_16;
    const isp_iq_cct_region_t *cct_regions;
    uint16_t cct_region_count;
} isp_iq_layer1_region_t;

typedef struct {
    isp_iq_layer1_axis_t layer1_axis;
    const isp_iq_layer1_region_t *layer1_regions;
    uint16_t layer1_region_count;
    uint16_t parameter_count;
} isp_iq_interpolation_plan_t;

typedef struct {
    uint32_t valid_mask;
    /* Gain axis: sensor analog gain in Q8 (256 = 1x); accepted values are
     * representable as signed Q16.16 after conversion, up to 0x7fffff Q8.
     * Frame requests use the normalized gain requested for the target frame. */
    uint32_t analog_gain_q8;
    /* Lux axis: signed Q16.16. */
    int32_t lux_index_q16_16;
    /* Color temperature in Kelvin; selector accepts 1000..20000 inclusive. */
    uint32_t cct_kelvin;
    /* Provenance of the stats/3A result used for the IQ update. */
    uint64_t source_frame_id;
    uint32_t source_context_id;
} isp_iq_trigger_context_t;

/* Shared signed fixed-point helpers. weight_q16 is in [0, 65536]. */
int32_t isp_iq_lerp_q16(int32_t left, int32_t right, uint32_t weight_q16);
uint32_t isp_iq_interpolation_weight_q16(int32_t value,
                                         int32_t left, int32_t right);

/* Two-layer selector: Gain OR Lux Index, then CCT. Required triggers are the
 * chosen layer-1 axis and CCT; absent bits, unknown bits, invalid CCT, malformed
 * regions, or insufficient output capacity return ISP_EINVAL. Numeric
 * parameter leaves must already be range-validated; enums/enable flags need
 * discrete policies. Regions must be sorted and non-overlapping. In a gap it
 * blends nearest boundary values by distance; outside authored ranges it clamps
 * to the nearest endpoint. No allocation, floating point, hidden state, or
 * hardware access. */
isp_status_t isp_iq_interpolate_two_layer(
    const isp_iq_interpolation_plan_t *plan,
    const isp_iq_trigger_context_t *triggers,
    int32_t *output,
    uint16_t output_capacity);

#endif
