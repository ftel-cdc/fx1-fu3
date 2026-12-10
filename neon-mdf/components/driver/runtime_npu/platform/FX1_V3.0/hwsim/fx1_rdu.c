/* SPDX-License-Identifier: Apache-2.0 */
#include "fx1_rdu.h"

/* One set of dual-function combine cells serves both geometries -- the Atlas's
 * point that a comparator and an adder are comparable in area, so the topology
 * is shared and the cell is muxed. Modelled as one function. */
static int32_t rdu_combine(fx1_rdu_op_t op, int32_t a, int32_t b)
{
    switch (op) {
    case FX1_RDU_OP_MAX:
    case FX1_RDU_OP_ARGMAX: return (a > b) ? a : b;
    case FX1_RDU_OP_MIN:    return (a < b) ? a : b;
    case FX1_RDU_OP_SUM:
    case FX1_RDU_OP_SUMSQ:  return (int32_t)((int64_t)a + (int64_t)b);
    default:                return a;
    }
}

/* HAS_SUMSQ: the squarer sits in FRONT of the adder tree, so it applies to the
 * lane inputs, never to the accumulator. */
static int32_t rdu_preprocess(fx1_rdu_op_t op, int32_t x)
{
    if (op == FX1_RDU_OP_SUMSQ) {
        int64_t s = (int64_t)x * (int64_t)x;
        return (int32_t)s;
    }
    return x;
}

void fx1_rdu_configure(fx1_rdu_t *rdu, const fx1_rdu_cfg_t *cfg)
{
    uint32_t l;
    rdu->cfg = *cfg;
    if (rdu->cfg.cfg_active_lanes == 0u || rdu->cfg.cfg_active_lanes > FX1_V) {
        rdu->cfg.cfg_active_lanes = FX1_V;
    }
    for (l = 0u; l < FX1_V; ++l) rdu->acc_lane[l] = cfg->cfg_init;
    rdu->acc_tree     = cfg->cfg_init;
    rdu->argmax_idx   = 0u;
    rdu->elem_counter = 0u;
    rdu->status.err_ovf      = 0u;
    rdu->status.perf_sat_cnt = 0u;
}

void fx1_rdu_set_active_lanes(fx1_rdu_t *rdu, uint8_t lanes)
{
    rdu->cfg.cfg_active_lanes =
        (lanes == 0u || lanes > FX1_V) ? (uint8_t)FX1_V : lanes;
}

uint8_t fx1_rdu_beat(fx1_rdu_t *rdu,
                     const int32_t x[FX1_V],
                     uint8_t tfirst,
                     uint8_t tlast,
                     int32_t y[FX1_V],
                     uint16_t *y_idx,
                     fx1_dynnorm_bus_t *clz_bus)
{
    const fx1_rdu_cfg_t *c = &rdu->cfg;
    uint32_t l;

    if (tfirst) {
        for (l = 0u; l < FX1_V; ++l) rdu->acc_lane[l] = c->cfg_init;
        rdu->acc_tree     = c->cfg_init;
        rdu->argmax_idx   = 0u;
        rdu->elem_counter = 0u;
    }

    if (c->cfg_axis == FX1_RDU_AXIS_LANE) {
        /* LANE: V parallel combines, no tree is used. */
        for (l = 0u; l < FX1_V; ++l) {
            rdu->acc_lane[l] = rdu_combine(c->cfg_op, rdu->acc_lane[l],
                                           rdu_preprocess(c->cfg_op, x[l]));
        }
    } else {
        /* TREE: log2(V) combine levels over the active lanes, then one
         * combine into the running accumulator. Lanes beyond
         * cfg_active_lanes are excluded, for an axis that is not a
         * multiple of V. */
        int32_t s = rdu_preprocess(c->cfg_op, x[0]);
        for (l = 1u; l < (uint32_t)c->cfg_active_lanes; ++l) {
            int32_t v = rdu_preprocess(c->cfg_op, x[l]);
            if (c->cfg_op == FX1_RDU_OP_ARGMAX && v > s) {
                rdu->argmax_idx = (uint16_t)(rdu->elem_counter + l);
            }
            s = rdu_combine(c->cfg_op, s, v);
        }
        rdu->acc_tree = rdu_combine(c->cfg_op, rdu->acc_tree, s);
        rdu->elem_counter += (uint32_t)c->cfg_active_lanes;
    }

    if (!tlast) return 0u;

    if (c->cfg_axis == FX1_RDU_AXIS_LANE) {
        for (l = 0u; l < FX1_V; ++l) y[l] = rdu->acc_lane[l];
    } else {
        for (l = 0u; l < FX1_V; ++l) {
            y[l] = (c->cfg_bcast || l == 0u) ? rdu->acc_tree : 0;
        }
    }
    if (y_idx) *y_idx = rdu->argmax_idx;

#if FX1_RDU_HAS_CLZ
    /* y_clz is exported on EVERY emit, for whichever accumulator RDU just
     * completed -- including a MAX pass, whose clz is meaningless to a
     * reciprocal. Consumers latch on the pulse; correctness comes from pass
     * ordering, not from filtering here. See plan section 2.3. */
    if (clz_bus) {
        int32_t acc = (c->cfg_axis == FX1_RDU_AXIS_TREE) ? rdu->acc_tree
                                                         : rdu->acc_lane[0];
        clz_bus->clz   = fx1_clz32((uint32_t)acc);
        clz_bus->valid = 1u;
    }
#else
    (void)clz_bus;
#endif
    return 1u;
}
