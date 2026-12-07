#ifndef ISP_HAL_COMMON_FTEL_ISP_COMMON_H
#define ISP_HAL_COMMON_FTEL_ISP_COMMON_H

#include "isp/ftel_isp_v1.h"

typedef struct {
    uint32_t address, mask, value;
} isp_ftel_reg_setting_t;

/* Ported Neon common controls, using a per-device base and SDK status codes. */
void isp_ftel_hal_barrier(void);
isp_status_t isp_ftel_hal_check_abi(isp_ftel_v1_t *device);
isp_status_t isp_ftel_hal_check_tune_cap(isp_ftel_v1_t *device, uint32_t required);
isp_status_t isp_ftel_hal_require_idle(isp_ftel_v1_t *device);
isp_status_t isp_ftel_hal_prepare_config(isp_ftel_v1_t *device);
isp_status_t isp_ftel_hal_config_status(isp_ftel_v1_t *device);
int isp_ftel_hal_reg_matches(isp_ftel_v1_t *device, uint32_t address,
                            uint32_t mask, uint32_t value);
isp_status_t isp_ftel_hal_write_checked(isp_ftel_v1_t *device, uint32_t address,
                                       uint32_t mask, uint32_t value);
isp_status_t isp_ftel_hal_configure_registers(isp_ftel_v1_t *device,
    const isp_ftel_reg_setting_t *list, size_t count);

/* Block views borrow decoded tuning storage; caller serializes setup/worker access. */
isp_status_t isp_ftel_hal_write_iq(isp_ftel_v1_t *b,
                                     const isp_frame_iq_setting_t *setting,
                                     uint32_t update_mask);

#endif
