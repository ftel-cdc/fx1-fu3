#ifndef ISP_BIN_H
#define ISP_BIN_H

#include <stddef.h>
#include <stdint.h>
#include "isp_types.h"

#define ISP_BIN_MAX_SECTIONS 16u
#define ISP_BIN_SENSOR 1u /* Legacy mode-only package. */
#define ISP_BIN_TUNING 2u
#define ISP_BIN_SENSORMODULE 3u
#define ISP_TUNING_SCHEMA_V1 1u /* Legacy small AEC/AWB package. */
#define ISP_TUNING_SCHEMA_V2 2u /* Structured 3A configuration. */
#define ISP_TUNING_SCHEMA_V3 3u /* V2 3A plus normalized HAS pipeline blocks. */
#define ISP_TUNING_SCHEMA_V4 4u /* Unified typed 16-block tuning for FTEL CSR v1.0.0.2. */
#define ISP_TUNING_SCHEMA_V5 5u /* V4 plus revisioned extended AEC tuning section. */
#define ISP_TUNING_SCHEMA_HAS_PIPELINE(version) \
    ((version) == ISP_TUNING_SCHEMA_V3 || (version) == ISP_TUNING_SCHEMA_V4 || \
     (version) == ISP_TUNING_SCHEMA_V5)
#define ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(version) \
    ((version) == ISP_TUNING_SCHEMA_V4 || (version) == ISP_TUNING_SCHEMA_V5)
#define ISP_PIPELINE_BLOCK_V3_COUNT 12u
#define ISP_PIPELINE_BLOCK_MAX 16u

typedef enum {
    ISP_PIPELINE_INPUT_FORMATTER = 1,
    ISP_PIPELINE_LSC = 2,
    ISP_PIPELINE_BPC = 3,
    ISP_PIPELINE_WB = 4,
    ISP_PIPELINE_DG = 5,
    ISP_PIPELINE_DEMOSAIC = 6,
    ISP_PIPELINE_GAMMA = 7,
    ISP_PIPELINE_CSC = 8,
    ISP_PIPELINE_GTM = 9,
    ISP_PIPELINE_CNF = 10,
    ISP_PIPELINE_RESIZER = 11,
    ISP_PIPELINE_OUTPUT_FORMATTER = 12,
    ISP_PIPELINE_BLC = 13,
    ISP_PIPELINE_CCM = 14,
    ISP_PIPELINE_NOISE_2D = 15,
    ISP_PIPELINE_EE = 16
} isp_pipeline_block_id_t;

/* A zero-copy view into the tuning binary. The payload is schema-normalized,
 * not a CSR image; wire layouts are in docs/bin-format.md. Keep the source
 * binary alive while these views are used. */
typedef struct {
    uint16_t block_id;
    uint16_t schema_revision;
    uint32_t size;
    const uint8_t *payload;
} isp_pipeline_block_view_t;

typedef struct {
    uint16_t count;
    isp_pipeline_block_view_t blocks[ISP_PIPELINE_BLOCK_MAX];
} isp_pipeline_block_set_t;

typedef struct {
    const uint8_t *data;
    size_t size;
    uint16_t version;
    uint16_t kind;
    uint16_t count;
    uint32_t hw_id;
    uint32_t sensor_id;
    uint32_t mode_id;
    struct { uint16_t type; uint32_t offset; uint32_t size; } sections[ISP_BIN_MAX_SECTIONS];
} isp_bin_view_t;

typedef struct {
    const uint8_t *data;
    uint32_t size;
} isp_bin_bytes_t;

/* Strings are ASCII byte spans, NOT NUL terminated. Descriptors are archived
 * UTF-8 JSON objects for inspection; runtime controls use typed metadata/code.
 * All spans borrow the sensormodule binary's storage. */
typedef struct {
    uint8_t autofocus;
    isp_bin_bytes_t module_id, sensor_name, actuator_id;
    isp_bin_bytes_t sensor_library, tuning_binary;
    isp_bin_bytes_t sensor_descriptor, module_descriptor, actuator_descriptor;
    isp_sensor_register_data_t registers;
} isp_sensormodule_t;

typedef struct {
    uint32_t hw_id;
    uint32_t sensor_id;
    uint32_t mode_id;
    isp_sensor_mode_t sensor_mode;
    isp_tuning_t tuning;
    isp_iq_table_t iq;
    isp_pipeline_block_set_t pipeline;
    isp_sensormodule_t module; /* Zeroed for legacy mode-only binaries. */
} isp_package_t;

/* Scalars are copied; pipeline views borrow tuning storage, module views and
 * register sequences borrow sensormodule storage. Keep BOTH binaries alive. */
isp_status_t isp_bin_open(const void *data, size_t size, isp_bin_view_t *out);
isp_status_t isp_sensormodule_decode(const isp_bin_view_t *view,
                                   isp_sensormodule_t *out);
isp_status_t isp_package_decode(const isp_bin_view_t *sensor,
                                const isp_bin_view_t *tuning,
                                isp_package_t *out);
const isp_pipeline_block_view_t *isp_pipeline_block_find(
    const isp_pipeline_block_set_t *set, isp_pipeline_block_id_t block_id);

#endif
