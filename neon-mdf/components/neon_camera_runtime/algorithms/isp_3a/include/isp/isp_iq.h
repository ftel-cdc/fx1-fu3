#ifndef ISP_IQ_H
#define ISP_IQ_H

#include "isp_types.h"

/* A single tuning package may carry many mode/profile/gain combinations. */
isp_status_t isp_iq_select(const isp_iq_table_t *table, isp_mode_t mode,
                           uint32_t profile_id, uint32_t gain_q8,
                           isp_static_cfg_t *out);

#endif
