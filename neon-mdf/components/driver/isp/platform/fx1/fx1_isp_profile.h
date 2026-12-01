#ifndef FX1_ISP_PROFILE_H
#define FX1_ISP_PROFILE_H
#include <stdint.h>
#include "fpt_iq.h"
/* One native profile contract, including disabled-block diagnostic profiles.
 * Algorithm outputs are owned values; bank/resident allocation belongs to driver.
 * Statistics configuration is a board/package contract, not invented tuning. */
#define FX1_ISP_PROFILE_ABI 2u
typedef struct {
    uint32_t engines, context;
    uint16_t ae_columns, ae_rows, awb_columns, awb_rows;
    uint16_t ae_clip_min, ae_clip_max, ae_ue, ae_oe, awb_ue, awb_oe;
    uint8_t ae_source;
} fx1_isp_statistics_config_t;
typedef struct {
    uint32_t abi;
    fpt_iq_profile_t iq;
    fx1_isp_statistics_config_t statistics;
} fx1_isp_profile_t;
#define FX1_ISP_PROFILE_INITIALIZER { .abi=FX1_ISP_PROFILE_ABI, \
    .iq={.wb={.enabled=1,.gain_q8={256,256,256}},.dg={.enabled=1,.gain_q8=256}} }
#endif
