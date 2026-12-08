#include <string.h>
#include "isp/isp_af.h"

isp_status_t isp_af_begin(isp_af_state_t *state, const isp_af_config_t *config,
                           uint16_t *first_position)
{
    if (!state || !config || !first_position || !config->coarse_step ||
        config->near_position >= config->far_position)
        return ISP_EINVAL;
    memset(state, 0, sizeof(*state));
    state->config = *config;
    state->commanded_position = config->near_position;
    state->scanning = 1u;
    *first_position = config->near_position;
    return ISP_OK;
}

isp_status_t isp_af_on_sample(isp_af_state_t *state, uint16_t measured_position,
                               uint32_t focus_metric, uint16_t *next_position,
                               uint8_t *complete)
{
    uint32_t candidate;
    if (!state || !next_position || !complete || !state->scanning ||
        measured_position != state->commanded_position)
        return ISP_EINVAL;
    if (!state->have_sample || focus_metric > state->best_metric) {
        state->best_metric = focus_metric;
        state->best_position = measured_position;
        state->have_sample = 1u;
    }
    candidate = (uint32_t)measured_position + state->config.coarse_step;
    if (measured_position == state->config.far_position) {
        state->scanning = 0u;
        *next_position = state->best_position;
        *complete = 1u;
    } else {
        state->commanded_position = (uint16_t)(candidate > state->config.far_position ?
                                               state->config.far_position : candidate);
        *next_position = state->commanded_position;
        *complete = 0u;
    }
    return ISP_OK;
}
