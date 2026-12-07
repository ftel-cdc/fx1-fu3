#ifndef ISP_HAL_IO_DMA_FTEL_ISP_DMA_H
#define ISP_HAL_IO_DMA_FTEL_ISP_DMA_H

#include "isp/ftel_isp_v1.h"

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_queue_input(isp_ftel_v1_t *b, uint32_t slot,
    const isp_frame_buffer_t *buffer);
isp_status_t isp_ftel_hal_queue_input_at(isp_ftel_v1_t *b, uint32_t slot,
    const isp_frame_buffer_t *buffer, uint32_t capture_ticks);
isp_status_t isp_ftel_hal_queue_output_channel(isp_ftel_v1_t *b,
    isp_channel_t channel, uint32_t slot, uint64_t token,
    const isp_frame_buffer_t *buffer);
isp_status_t isp_ftel_hal_queue_output(isp_ftel_v1_t *b, uint32_t slot,
    uint64_t token, const isp_frame_buffer_t *buffer);
isp_status_t isp_ftel_hal_take_dma_status(isp_ftel_v1_t *b,
    isp_ftel_v1_dma_status_t *status);
isp_status_t isp_ftel_hal_read_recovery(isp_ftel_v1_t *b,
    isp_ftel_v1_recovery_report_t *report);

#endif
