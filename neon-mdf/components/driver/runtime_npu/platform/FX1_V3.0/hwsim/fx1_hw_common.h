/* SPDX-License-Identifier: Apache-2.0
 *
 * FX1 hardware block models -- shared primitives.
 *
 * Spec: FX1_Quantized_Operator_Atlas.md, "01 -- The numerical contract"
 *       and "Part 3 -- Block specifications / Interface conventions".
 *
 * Constraints: C99, freestanding. No libc, no float, no allocation.
 */
#ifndef FX1_HW_COMMON_H
#define FX1_HW_COMMON_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Build-time parameters shared by RDU, VPU and VLU (Atlas: build-time
 * parameter tables; V is the same 32 in all three blocks by construction). */
#define FX1_V       32   /* lanes                                          */
#define FX1_ACC_W   32   /* accumulator element width, bits                */

/* The one rounding rule (Atlas 01): round half away from zero.
 * s <= 0 means a left shift, which is exact and does not round.
 * This is VPU's S4/M2 primitive and VLU's Horner shift; there is exactly
 * one implementation of it in the whole model set, on purpose. */
static inline int64_t fx1_round_shift(int64_t x, int32_t s)
{
    if (s <= 0) {
        return (int64_t)((uint64_t)x << (uint32_t)(-s));
    } else {
        const int64_t half = (int64_t)1 << (s - 1);
        return (x >= 0) ? ((x + half) >> s)
                        : -(((-x) + half) >> s);
    }
}

/* Saturating cast to a signed W-bit range (Atlas 01, "Saturation"). */
static inline int32_t fx1_clamp_i32(int64_t v, int32_t lo, int32_t hi)
{
    if (v < (int64_t)lo) return lo;
    if (v > (int64_t)hi) return hi;
    return (int32_t)v;
}

/* RDU's priority encoder over the accumulator (Atlas: RDU y_clz).
 * Written out rather than using __builtin_clz because this IS the hardware
 * being modelled, and because clz(0) must be defined -- the builtin's is not. */
static inline uint32_t fx1_clz32(uint32_t x)
{
    uint32_t n = 0u;
    if (x == 0u) return 32u;
    while ((x & 0x80000000u) == 0u) { x <<= 1; ++n; }
    return n;
}

/* Cross-block extension: dynamic range normalization (Atlas Part 3).
 * RDU -> VLU and RDU -> VPU dedicated point-to-point link. Not a switch port. */
typedef struct {
    uint32_t clz;    /* rdu_clz_tdata,  6 b */
    uint8_t  valid;  /* rdu_clz_tvalid, 1 b -- pulses on RDU tlast */
} fx1_dynnorm_bus_t;

/* Sticky status / performance counters (Atlas: "Status convention"). */
typedef struct {
    uint8_t  err_ovf;       /* sticky INT64 intermediate overflow */
    uint32_t perf_sat_cnt;  /* elements that hit a saturation bound */
} fx1_status_t;

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* FX1_HW_COMMON_H */
