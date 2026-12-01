#ifndef NEON_CAMERA_IQ_H
#define NEON_CAMERA_IQ_H
#include "neon_camera_3a.h"
#include "fpt_iq.h"
/* Pure ABI adapter: no algorithm, CSR, JSON or sensor I/O. */
typedef struct { void *workspace; size_t bytes; bool initialized; } neon_fpt_iq_adapter_t;
fpt_iq_status_t neon_fpt_iq_init(neon_fpt_iq_adapter_t *,void *,size_t,
    const fpt_iq_config_t *,const void *,size_t,const void *,size_t);
fpt_iq_status_t neon_fpt_iq_startup(neon_fpt_iq_adapter_t *,const fpt_3a_info_t *,fpt_iq_profile_t *);
fpt_iq_status_t neon_fpt_iq_resolve(neon_fpt_iq_adapter_t *,const fpt_3a_result_t *,
    const fpt_3a_controls_t *measured,fpt_iq_profile_t *);
void neon_fpt_iq_reset(neon_fpt_iq_adapter_t *);
#endif
