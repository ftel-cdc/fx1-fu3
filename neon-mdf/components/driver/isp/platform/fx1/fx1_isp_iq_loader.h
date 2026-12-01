#ifndef FX1_ISP_IQ_LOADER_H
#define FX1_ISP_IQ_LOADER_H
#include "fx1_isp_backend.h"
bool fx1_isp_iq_valid(const fx1_isp_profile_t *);
uint32_t fx1_isp_iq_caps(const fx1_isp_profile_t *);
bool fx1_isp_iq_geometry(const fx1_isp_profile_t *,const neon_isp_session_config_t *);
neon_camera_result_t fx1_isp_iq_load(fx1_isp_backend_t *);
/* Bounded owner steps, no spin-wait, no allocation. */
neon_camera_result_t fx1_isp_iq_tables(fx1_isp_backend_t *);
#endif
