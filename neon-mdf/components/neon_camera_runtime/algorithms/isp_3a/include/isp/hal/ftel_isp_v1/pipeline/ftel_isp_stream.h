#ifndef ISP_HAL_PIPELINE_FTEL_ISP_STREAM_H
#define ISP_HAL_PIPELINE_FTEL_ISP_STREAM_H

#include "isp/ftel_isp_v1.h"

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_start(void *user);
isp_status_t isp_ftel_hal_stop(void *user);
isp_status_t isp_ftel_hal_stage(void *user, const isp_frame_request_t *request);
isp_status_t isp_ftel_hal_set_manual_iq(isp_ftel_v1_t *b,
    const isp_frame_request_t *request);

#endif
