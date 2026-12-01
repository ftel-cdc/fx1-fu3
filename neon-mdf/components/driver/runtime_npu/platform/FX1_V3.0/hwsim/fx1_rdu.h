/* SPDX-License-Identifier: Apache-2.0
 *
 * RDU -- Reduce and compare unit.
 * Spec: FX1_Quantized_Operator_Atlas.md, "Part 3 -- RDU".
 *   V = 32 lanes, lane-wise and cross-lane modes, CLZ export.
 *   LANE: acc[l] <= op(acc[l], x[l])
 *   TREE: acc    <= op(acc, reduce_l x[l])
 */
#ifndef FX1_RDU_H
#define FX1_RDU_H

#include "fx1_hw_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build-time parameters (Atlas: RDU build-time parameter table). */
#define FX1_RDU_HAS_SUMSQ 1
#define FX1_RDU_HAS_CLZ   1

/* cfg_op, 3 b */
typedef enum {
    FX1_RDU_OP_MAX    = 0,
    FX1_RDU_OP_MIN    = 1,
    FX1_RDU_OP_SUM    = 2,
    FX1_RDU_OP_ARGMAX = 3,
    FX1_RDU_OP_SUMSQ  = 4
} fx1_rdu_op_t;

/* cfg_axis, 1 b */
typedef enum {
    FX1_RDU_AXIS_LANE = 0,  /* per-channel: pooling, ReduceMean over channels */
    FX1_RDU_AXIS_TREE = 1   /* cross-lane:  softmax, LayerNorm, last-axis mean */
} fx1_rdu_axis_t;

/* Configuration registers -- one field per Atlas table row. */
typedef struct {
    fx1_rdu_op_t   cfg_op;            /* 3 b  */
    fx1_rdu_axis_t cfg_axis;          /* 1 b  */
    int32_t        cfg_init;          /* 32 b signed: accumulator seed      */
    uint8_t        cfg_active_lanes;  /* 6 b: 1..FX1_V, TREE masking        */
    uint8_t        cfg_bcast;         /* 1 b: broadcast TREE result to all  */
} fx1_rdu_cfg_t;

typedef struct {
    fx1_rdu_cfg_t cfg;
    int32_t       acc_lane[FX1_V];  /* LANE mode accumulators */
    int32_t       acc_tree;         /* TREE mode accumulator  */
    uint16_t      argmax_idx;       /* y_idx */
    uint32_t      elem_counter;     /* feeds y_idx; reset on tfirst */
    fx1_status_t  status;
} fx1_rdu_t;

void fx1_rdu_configure(fx1_rdu_t *rdu, const fx1_rdu_cfg_t *cfg);

/* Mid-stream write of cfg_active_lanes ONLY -- does not touch the
 * accumulators. This is what SEQ does on the final beat of an axis whose
 * length is not a multiple of V (77 = 2*32 + 13). Reconfiguring the whole
 * block there would reseed the accumulator and lose the reduction. */
void fx1_rdu_set_active_lanes(fx1_rdu_t *rdu, uint8_t lanes);

/* One beat of the stream interface.
 *   x        : V lanes, INT32 (INT8 sign-extended by the caller, per the spec)
 *   tfirst   : loads cfg_init
 *   tlast    : emits the result; y_tvalid is set and clz_bus pulses
 *   y        : V lanes out. TREE: lane 0, or all lanes when cfg_bcast.
 *   y_idx    : ARGMAX index, may be NULL
 *   clz_bus  : dynnorm link, may be NULL. Written only when tlast.
 * Returns y_tvalid. */
uint8_t fx1_rdu_beat(fx1_rdu_t *rdu,
                     const int32_t x[FX1_V],
                     uint8_t tfirst,
                     uint8_t tlast,
                     int32_t y[FX1_V],
                     uint16_t *y_idx,
                     fx1_dynnorm_bus_t *clz_bus);

#ifdef __cplusplus
}
#endif
#endif /* FX1_RDU_H */
