#ifndef ISP_HAL_IO_OUTPUT_FTEL_ISP_OUTPUT_H
#define ISP_HAL_IO_OUTPUT_FTEL_ISP_OUTPUT_H

#include "isp/ftel_isp_v1.h"

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_configure_output(isp_ftel_v1_t *b,
    isp_channel_t channel, const isp_ftel_v1_output_config_t *c);
isp_status_t isp_ftel_hal_set_outputs(isp_ftel_v1_t *b, uint32_t mask);
isp_status_t isp_ftel_hal_apply_output_blocks(isp_ftel_v1_t *b, const isp_pipeline_block_set_t *set);

#endif
