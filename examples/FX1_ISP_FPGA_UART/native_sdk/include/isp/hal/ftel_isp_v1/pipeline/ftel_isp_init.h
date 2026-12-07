#ifndef ISP_HAL_PIPELINE_FTEL_ISP_INIT_H
#define ISP_HAL_PIPELINE_FTEL_ISP_INIT_H

#include "isp/ftel_isp_v1.h"

/* Store 3A controls/triggers before initial pipeline programming. When already
 * loaded, reapply the full tuning only while stopped and all buffers are drained.
 * Request automatic profile-mode IQ at start, after statistics/output setup. */
isp_status_t isp_ftel_hal_configure_baseline(void *user, const isp_frame_request_t *baseline);

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_configure(void *user, const isp_sensor_mode_t *mode,
                                     const isp_static_cfg_t *initial_iq);
isp_status_t isp_ftel_hal_configure_pipeline(void *user,
                                              const isp_pipeline_block_set_t *blocks);
isp_status_t isp_ftel_hal_init(isp_ftel_v1_t *b, const isp_hal_ops_t *hal,
                              uintptr_t csr_base, uint32_t dma_alignment_bytes,
                              uint32_t timeout_us);
isp_status_t isp_ftel_hal_apply_pipeline(isp_ftel_v1_t *b, const isp_pipeline_block_set_t *set);

#endif
