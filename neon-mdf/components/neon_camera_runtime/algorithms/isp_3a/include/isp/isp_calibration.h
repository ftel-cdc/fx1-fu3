#ifndef ISP_CALIBRATION_H
#define ISP_CALIBRATION_H

#include <stddef.h>
#include <stdint.h>
#include "isp_types.h"

/* Per-module factory data. LSC layout is owned by the hardware backend. */
typedef struct {
    uint32_t module_id;
    uint32_t sensor_id;
    uint16_t awb_r_over_g_q10;
    uint16_t awb_b_over_g_q10;
    const uint8_t *lsc_payload;
    size_t lsc_size;
} isp_module_calibration_t;

/* Storage/OTP format is defined with the module vendor and verified at boot. */
typedef struct {
    void *user;
    isp_status_t (*read_and_verify)(void *user, uint32_t expected_sensor_id,
                                     isp_module_calibration_t *out);
} isp_calibration_ops_t;

#endif
