#ifndef ISP_IQ_MODULE_H
#define ISP_IQ_MODULE_H

#include "isp_iq_setting.h"

/* Per-frame module groups that can be staged independently on FTEL v1. */
#define ISP_IQ_UPDATE_BLC (1u << 0)
#define ISP_IQ_UPDATE_WB  (1u << 1)
#define ISP_IQ_UPDATE_CCM (1u << 2)
#define ISP_IQ_UPDATE_ALL (ISP_IQ_UPDATE_BLC | ISP_IQ_UPDATE_WB | ISP_IQ_UPDATE_CCM)

typedef struct {
    uint8_t valid;
    isp_frame_iq_setting_t programmed;
} isp_iq_module_state_t;

typedef struct {
    isp_frame_iq_setting_t setting;
    uint32_t update_mask;
} isp_iq_module_output_t;

/* Calculate the frame result and identify changed IQ module groups. This is
 * the small-target equivalent of CamX CheckDependenceChange + RunCalculation:
 * it owns no MMIO and does not advance state until commit is called. */
isp_status_t isp_iq_module_prepare(const isp_iq_module_state_t *state,
                                   const isp_pipeline_block_set_t *blocks,
                                   const isp_controls_t *controls,
                                   uint32_t profile_id,
                                   const isp_iq_trigger_context_t *triggers,
                                   uint8_t force_update,
                                   isp_iq_module_output_t *out);

/* Call after successful programming while stopped, or after confirmed hardware
 * profile activation when streaming. Queued writes/APPLY alone are not enough. */
void isp_iq_module_commit(isp_iq_module_state_t *state,
                          const isp_iq_module_output_t *output);

void isp_iq_module_reset(isp_iq_module_state_t *state);

#endif
