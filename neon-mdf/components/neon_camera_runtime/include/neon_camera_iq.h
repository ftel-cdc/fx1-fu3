#ifndef NEON_CAMERA_IQ_H
#define NEON_CAMERA_IQ_H
#include "neon_camera_frame.h"
/* Integration boundary only; no shipped IQ ABI/archive is claimed by this header.
 * Caller owns tuning/workspace/output storage for their whole use. No MMIO/tasks.
 * Output is a complete immutable profile, including table/resident requirements,
 * never a partial WB update. Backend owns packing/confirmation and bank locks. */
typedef struct {
    uint32_t valid; /* Lux/CCT validity belongs to the algorithm, not AE index. */
    int32_t lux_index_q16_16;
    uint32_t cct_kelvin;
    neon_camera_controls_t controls;
} neon_camera_iq_input_t;
/* No resolver ABI is declared here: the required supported IQ distribution
 * header/archive and complete output/table contract have not been handed off.
 * Do not replace this dependency with callback-injected camera algorithms. */
#endif
