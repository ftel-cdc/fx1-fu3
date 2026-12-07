#ifndef ISP_AF_H
#define ISP_AF_H

#include "isp_types.h"

/* Reference contrast scan. Position units come from the actuator driver.
 * A settled sample is required for each commanded position. */
typedef struct {
    uint16_t near_position;
    uint16_t far_position;
    uint16_t coarse_step;
} isp_af_config_t;

typedef struct {
    isp_af_config_t config;
    uint16_t commanded_position;
    uint16_t best_position;
    uint32_t best_metric;
    uint8_t scanning;
    uint8_t have_sample;
} isp_af_state_t;

isp_status_t isp_af_begin(isp_af_state_t *state, const isp_af_config_t *config,
                           uint16_t *first_position);
isp_status_t isp_af_on_sample(isp_af_state_t *state, uint16_t measured_position,
                               uint32_t focus_metric, uint16_t *next_position,
                               uint8_t *complete);

#endif
