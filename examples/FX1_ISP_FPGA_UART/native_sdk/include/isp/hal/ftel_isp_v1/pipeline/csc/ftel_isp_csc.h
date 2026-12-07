#ifndef ISP_HAL_PIPELINE_CSC_FTEL_ISP_CSC_H
#define ISP_HAL_PIPELINE_CSC_FTEL_ISP_CSC_H

#include "isp/ftel_isp_v1.h"

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_apply_csc(isp_ftel_v1_t *b, const isp_pipeline_block_set_t *set);

#endif
