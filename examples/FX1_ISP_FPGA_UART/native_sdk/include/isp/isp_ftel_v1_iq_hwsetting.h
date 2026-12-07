#ifndef ISP_FTEL_V1_IQ_HWSETTING_H
#define ISP_FTEL_V1_IQ_HWSETTING_H

#include <stddef.h>
#include <stdint.h>
#include "isp_iq_module.h"

#define ISP_FTEL_V1_IQ_CMD_MAX 26u

typedef struct {
    uint32_t offset;
    uint32_t value;
} isp_ftel_v1_iq_cmd_t;

/* Translate normalized IQ settings into FTEL v1 CSR writes. This layer is
 * target-specific but performs no MMIO; the backend submits the returned list.
 * Revision-2/3 BLC stages a software setting in G0 while stopped. FTEL v1.07 has
 * one scale per bank: unequal channel scales return ISP_EINVAL before output. */
isp_status_t isp_ftel_v1_iq_hwsetting_pack(
    const isp_frame_iq_setting_t *setting,
    uint32_t update_mask,
    isp_ftel_v1_iq_cmd_t *commands,
    size_t capacity,
    size_t *command_count);

#endif
