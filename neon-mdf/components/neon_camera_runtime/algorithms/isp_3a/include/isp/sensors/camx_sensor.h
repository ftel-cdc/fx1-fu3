#ifndef ISP_SENSOR_CAMX_H
#define ISP_SENSOR_CAMX_H

#include "../isp_types.h"

typedef struct {
    uint8_t slave_address_7bit;
    uint32_t inck_hz;           /* Actual board INCK for the selected demo. */
} isp_camx_sensor_config_t;

typedef struct {
    void *user;
    isp_status_t (*write8)(void *, uint8_t slave, uint16_t reg, uint8_t value);
    isp_status_t (*wait_us)(void *, uint32_t minimum_us);
    /* Power/reset the sensor and verify board wiring before the plugin runs
     * the XML sequences. Also restores a known state following an I2C fault. */
    isp_status_t (*prepare_board)(void *, const isp_camx_sensor_config_t *);
} isp_camx_sensor_io_t;

/* Use isp_sensor_plugin_get_api() and its reported state size. Keep the
 * sensormodule blob alive while bound. set_linear must be called within
 * the sensor's permitted I2C window. Stop does not drain CSI/ISP/DMA. */

#endif
