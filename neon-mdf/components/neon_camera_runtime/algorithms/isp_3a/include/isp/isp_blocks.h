#ifndef ISP_BLOCKS_H
#define ISP_BLOCKS_H

#include "isp_pipeline.h"

/* The fixed ISP target exposes one callback per implemented image block.
 * The SoC backend owns CSR field packing, shadow registers and safe updates.
 * frame_id=0 is the initial configuration before streaming starts. */
typedef struct {
    void *user;
    isp_status_t (*configure)(void *user, const isp_sensor_mode_t *mode);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
    isp_status_t (*stage_blc)(void *user, const uint16_t offsets[4],
                              uint64_t frame_id);
    isp_status_t (*stage_wb)(void *user, uint32_t red_q8, uint32_t blue_q8,
                             uint64_t frame_id);
    isp_status_t (*stage_ccm)(void *user, const int16_t matrix_q10[9],
                              uint64_t frame_id);
    isp_status_t (*stage_noise)(void *user, uint16_t strength,
                                uint64_t frame_id);
    isp_status_t (*stage_sharpness)(void *user, uint16_t strength,
                                    uint64_t frame_id);
    /* Receives schema-validated, zero-copy block views; translate to this IP's
     * CSR/LUT programming only after the final register contract is available. */
    isp_status_t (*configure_pipeline)(void *user,
                                       const isp_pipeline_block_set_t *blocks);
} isp_block_hw_ops_t;

typedef struct {
    isp_block_hw_ops_t hw;
} isp_block_adapter_t;

/* Bind block callbacks to the existing pipeline engine interface. */
isp_status_t isp_block_adapter_bind(isp_block_adapter_t *adapter,
                                    const isp_block_hw_ops_t *hw,
                                    isp_engine_hw_ops_t *engine);

#endif
