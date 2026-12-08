#ifndef ISP_SENSOR_PLUGIN_H
#define ISP_SENSOR_PLUGIN_H

#include <stddef.h>
#include "isp_types.h"
#include "isp_bin.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ISP_SENSOR_PLUGIN_ABI_V1 1u

/* Native loader: resolve isp_sensor_plugin_get_api with dlsym, then validate
 * abi_version, struct_size and sensor_id before calling anything. RTOS may
 * link the same implementation statically. Storage belongs to the caller;
 * io/config types are specified by the sensor's public header. Do not unload
 * the library while a sensor state or callback table is in use. */
typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t sensor_id;
    const char *sensor_name;
    size_t state_size, io_size, config_size;
    isp_status_t (*bind)(void *state, const void *io, const void *config);
    isp_status_t (*set_module)(void *state, const isp_package_t *package);
    isp_status_t (*prepare)(void *state);
    isp_status_t (*start)(void *state);
    isp_status_t (*stop)(void *state);
    isp_status_t (*set_linear)(void *state, uint32_t exposure_lines, uint32_t gain_q8);
} isp_sensor_plugin_api_t;

typedef const isp_sensor_plugin_api_t *(*isp_sensor_plugin_get_api_fn)(void);
const isp_sensor_plugin_api_t *isp_sensor_plugin_get_api(void);

#ifdef __cplusplus
}
#endif
#endif
