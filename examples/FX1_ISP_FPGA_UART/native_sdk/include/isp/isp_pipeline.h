#ifndef ISP_PIPELINE_H
#define ISP_PIPELINE_H

#include "isp_driver.h"
#include "isp_hal.h"

/* Each component owns its register map and RTOS-specific context.
 * stop must be safe after a partial/failed start and repeatable by BSP quiesce.
 * Failed pipeline init/start latches FAULT. Before rebind, BSP must quiesce and
 * release/reset resources, including those touched by a failed probe/configure.
 * Pipeline cleanup does not replace the stream DMA ownership barrier. */
typedef struct {
    void *user;
    isp_status_t (*probe)(void *user);
    isp_status_t (*configure)(void *user, const isp_sensor_mode_t *mode);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
    isp_status_t (*stage_controls)(void *user, const isp_frame_request_t *request);
    /* Optional pure quantization; valid before configure, no register writes. */
    isp_status_t (*normalize_controls)(void *user, isp_controls_t *controls);
} isp_sensor_hw_ops_t;

typedef struct {
    void *user;
    isp_status_t (*configure)(void *user, const isp_sensor_mode_t *mode);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
} isp_csi_hw_ops_t;

/* Optional actuator path, populated for camera modules with autofocus. */
typedef struct {
    void *user;
    isp_status_t (*probe)(void *user);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
    isp_status_t (*stage_position)(void *user, uint16_t position,
                                    uint64_t target_frame_id);
} isp_actuator_hw_ops_t;

typedef struct {
    void *user;
    isp_status_t (*configure)(void *user, const isp_sensor_mode_t *mode,
                              const isp_static_cfg_t *initial_iq);
    isp_status_t (*start)(void *user);
    isp_status_t (*stop)(void *user);
    isp_status_t (*stage_request)(void *user, const isp_frame_request_t *request);
    /* Optional until a board backend implements normalized block decoding. */
    isp_status_t (*configure_pipeline)(void *user,
                                       const isp_pipeline_block_set_t *blocks);
    /* Optional decoded 3A statistics setup before stream start. */
    isp_status_t (*configure_statistics)(void *user, const isp_tuning_t *tuning);
    isp_status_t (*configure_baseline)(void *user, const isp_frame_request_t *baseline);
    /* Undo a successfully staged ISP request if arm_frame subsequently fails.
     * A failure means activation may have won the race; quiesce is required. */
    isp_status_t (*cancel_request)(void *user, uint64_t target_frame_id);
} isp_engine_hw_ops_t;

/* The backend must define stage/arm/cancel against measured sensor and ISP
 * update timing. The current skeleton does not establish a hardware-wide
 * atomic commit point. A failed stage must leave or restore a safe state. */
typedef struct {
    void *user;
    isp_status_t (*arm_frame)(void *user, uint64_t target_frame_id);
    void (*cancel_frame)(void *user, uint64_t target_frame_id);
} isp_frame_sync_ops_t;

typedef struct {
    isp_sensor_hw_ops_t sensor;
    isp_csi_hw_ops_t csi;
    isp_engine_hw_ops_t engine;
    isp_actuator_hw_ops_t actuator;
    uint8_t has_actuator;
    isp_frame_sync_ops_t sync;
    uint8_t state;
} isp_pipeline_t;

/* Bind an SoC backend to the SDK's driver interface. */
isp_status_t isp_pipeline_bind(isp_pipeline_t *pipeline,
                               const isp_sensor_hw_ops_t *sensor,
                               const isp_csi_hw_ops_t *csi,
                               const isp_engine_hw_ops_t *engine,
                               const isp_frame_sync_ops_t *sync,
                               isp_driver_ops_t *driver);
isp_status_t isp_pipeline_attach_actuator(isp_pipeline_t *pipeline,
                                          const isp_actuator_hw_ops_t *actuator);

#endif
