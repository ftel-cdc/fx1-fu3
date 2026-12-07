#include <string.h>
#include "isp/isp_iq_module.h"

static int blc_equal(const isp_frame_iq_setting_t *a,
                     const isp_frame_iq_setting_t *b)
{
    uint32_t i;
    if (a->blc_bank != b->blc_bank ||
        a->blc_schema_revision != b->blc_schema_revision ||
        a->blc_range_scale_enable != b->blc_range_scale_enable ||
        a->blc_enable != b->blc_enable ||
        a->blc_shared_pedestal != b->blc_shared_pedestal) return 0;
    for (i = 0u; i < 4u; ++i)
        if (a->blc_offset[i] != b->blc_offset[i] ||
            a->blc_scale_q16[i] != b->blc_scale_q16[i]) return 0;
    return 1;
}

static int ccm_equal(const isp_frame_iq_setting_t *a,
                     const isp_frame_iq_setting_t *b)
{
    uint32_t i;
    if (a->ccm_enable != b->ccm_enable) return 0;
    for (i = 0u; i < 9u; ++i)
        if (a->ccm_matrix_q3_9[i] != b->ccm_matrix_q3_9[i]) return 0;
    for (i = 0u; i < 3u; ++i)
        if (a->ccm_offset_q3_9[i] != b->ccm_offset_q3_9[i]) return 0;
    return 1;
}

static int wb_equal(const isp_frame_iq_setting_t *a,
                    const isp_frame_iq_setting_t *b)
{
    return a->wb_gain_q8[0] == b->wb_gain_q8[0] &&
           a->wb_gain_q8[1] == b->wb_gain_q8[1] &&
           a->wb_gain_q8[2] == b->wb_gain_q8[2];
}

isp_status_t isp_iq_module_prepare(const isp_iq_module_state_t *state,
                                   const isp_pipeline_block_set_t *blocks,
                                   const isp_controls_t *controls,
                                   uint32_t profile_id,
                                   const isp_iq_trigger_context_t *triggers,
                                   uint8_t force_update,
                                   isp_iq_module_output_t *out)
{
    isp_iq_module_output_t result;
    isp_status_t status;
    if (!out || force_update > 1u) return ISP_EINVAL;
    memset(&result, 0, sizeof(result));
    status = isp_iq_frame_setting_with_triggers(blocks, controls, profile_id,
                                                 triggers, &result.setting);
    if (status != ISP_OK) return status;

    if (force_update || !state || !state->valid) {
        result.update_mask = ISP_IQ_UPDATE_ALL;
    } else {
        if (!blc_equal(&state->programmed, &result.setting))
            result.update_mask |= ISP_IQ_UPDATE_BLC;
        if (!wb_equal(&state->programmed, &result.setting))
            result.update_mask |= ISP_IQ_UPDATE_WB;
        if (!ccm_equal(&state->programmed, &result.setting))
            result.update_mask |= ISP_IQ_UPDATE_CCM;
    }
    *out = result;
    return ISP_OK;
}

void isp_iq_module_commit(isp_iq_module_state_t *state,
                          const isp_iq_module_output_t *output)
{
    if (!state || !output) return;
    state->programmed = output->setting;
    state->valid = 1u;
}

void isp_iq_module_reset(isp_iq_module_state_t *state)
{
    if (state) memset(state, 0, sizeof(*state));
}
