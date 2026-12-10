#ifndef ISP_TRIGGER_INTERPOLATION_H
#define ISP_TRIGGER_INTERPOLATION_H

#include <stdint.h>

/* Shared arithmetic for 3A and ISP tuning. Region selection keeps values
 * throughout each closed [start,end] interval. Blend only across the gap from
 * the previous end to the next start; clamp outside the authored table.
 * Trigger endpoints retain their fractional bits (normally signed Q16.16).
 * Parameter codes retain their own integer/Q format. Blend weights must be
 * in [0,65536]. No floating point.
 * Numeric deltas round to nearest; an exact half step rounds toward the next
 * region. Enable/enum/mode fields require an explicit discrete policy. */
static inline uint32_t isp_trigger_fraction_q16(uint32_t distance, uint32_t span)
{
    if (!span) return 0u; /* Region validators reject collapsed/reversed gaps. */
    if (distance >= span) return 65536u;
    return (uint32_t)(((uint64_t)distance * 65536u + span / 2u) / span);
}

static inline uint32_t isp_trigger_weight_q16(int32_t x, int32_t left, int32_t right)
{
    if (right <= left || x <= left) return 0u;
    if (x >= right) return 65536u;
    return isp_trigger_fraction_q16((uint32_t)((int64_t)x - left),
                                   (uint32_t)((int64_t)right - left));
}

static inline int32_t isp_trigger_lerp_s32(int32_t a, int32_t b, uint32_t weight)
{
    int64_t numerator = ((int64_t)b - a) * weight;
    int64_t rounded = numerator >= 0 ? numerator + 32768 : numerator - 32768;
    return (int32_t)((int64_t)a + rounded / 65536);
}

static inline uint32_t isp_trigger_lerp_u32(uint32_t a, uint32_t b, uint32_t weight)
{
    int64_t numerator = ((int64_t)b - a) * weight;
    int64_t rounded = numerator >= 0 ? numerator + 32768 : numerator - 32768;
    return (uint32_t)((int64_t)a + rounded / 65536);
}

static inline uint32_t isp_trigger_lerp_u32_at(uint32_t a, uint32_t b,
                                              int32_t x, int32_t left, int32_t right)
{
    return isp_trigger_lerp_u32(a, b, isp_trigger_weight_q16(x, left, right));
}

#endif
