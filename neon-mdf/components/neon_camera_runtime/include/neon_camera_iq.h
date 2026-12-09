#ifndef NEON_CAMERA_IQ_H
#define NEON_CAMERA_IQ_H
#include "neon_camera_3a.h"
#include "isp/platform/fx1/fx1_isp_profile.h"
#include "isp/isp_iq_setting.h"
#define NEON_ISP_IQ_ABI_VERSION 2u
typedef enum {
    NEON_ISP_IQ_OK=0, NEON_ISP_IQ_E_PARAM=-1, NEON_ISP_IQ_E_BINARY=-2,
    NEON_ISP_IQ_E_MODE=-3, NEON_ISP_IQ_E_UNSUPPORTED=-4, NEON_ISP_IQ_E_STATE=-5
} neon_isp_iq_status_t;
typedef struct {
    uint32_t abi_version,width,height,raw_bits,bayer_pattern;
} neon_isp_iq_config_t;
typedef struct {
    isp_package_t package;
    isp_gamma_setting_t gamma;
    isp_sharpness_setting_t sharpness;
} neon_isp_iq_workspace_t;
/* Serialize on the compute worker. Output scratch is exclusively borrowed by
 * the existing pipeline until explicit release, including STOP/timeout. */
typedef struct {
    void *workspace; size_t bytes; bool initialized;
} neon_isp_iq_adapter_t;
size_t neon_isp_iq_workspace_size(void);
size_t neon_isp_iq_workspace_alignment(void);
neon_isp_iq_status_t neon_isp_iq_init(neon_isp_iq_adapter_t *,void *,size_t,
    const neon_isp_iq_config_t *,const void *,size_t,const void *,size_t);
neon_isp_iq_status_t neon_isp_iq_startup(neon_isp_iq_adapter_t *,const neon_isp_3a_info_t *,fx1_isp_iq_payload_t *);
neon_isp_iq_status_t neon_isp_iq_resolve(neon_isp_iq_adapter_t *,const neon_isp_3a_result_t *,
    const neon_isp_3a_controls_t *,fx1_isp_iq_payload_t *);
void neon_isp_iq_reset(neon_isp_iq_adapter_t *);
#endif
