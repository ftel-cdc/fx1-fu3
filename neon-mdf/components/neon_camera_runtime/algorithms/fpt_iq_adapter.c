#include "neon_camera_iq.h"
fpt_iq_status_t neon_fpt_iq_init(neon_fpt_iq_adapter_t *a,void *w,size_t bytes,
    const fpt_iq_config_t *c,const void *s,size_t sn,const void *t,size_t tn)
{
    if(!a || a->initialized || !w) return FPT_IQ_E_PARAM;
    fpt_iq_status_t r=fpt_iq_init(w,bytes,c,s,sn,t,tn);
    if(r==FPT_IQ_OK) *a=(neon_fpt_iq_adapter_t){w,bytes,true};
    return r;
}
void neon_fpt_iq_reset(neon_fpt_iq_adapter_t *a)
{
    if(!a) return;
    if(a->initialized) fpt_iq_reset(a->workspace);
    *a=(neon_fpt_iq_adapter_t){0};
}
fpt_iq_status_t neon_fpt_iq_startup(neon_fpt_iq_adapter_t *a,const fpt_3a_info_t *info,fpt_iq_profile_t *out)
{
    if(!a || !a->initialized || !info || !out) return FPT_IQ_E_STATE;
    /* Initial exposure index/luma target are not measured Lux/CCT triggers. */
    fpt_iq_triggers_t t={.valid=FPT_IQ_GAIN_VALID|FPT_IQ_WB_VALID,
        .analog_gain_q8=info->initial.analog_gain_q8,.wb_red_q8=info->initial.wb_red_q8,
        .wb_blue_q8=info->initial.wb_blue_q8};
    return fpt_iq_resolve(a->workspace,&t,out);
}
fpt_iq_status_t neon_fpt_iq_resolve(neon_fpt_iq_adapter_t *a,const fpt_3a_result_t *r,
    const fpt_3a_controls_t *measured,fpt_iq_profile_t *out)
{
    if(!a || !a->initialized || !r || !measured || !out) return FPT_IQ_E_STATE;
    /* Gain belongs to the measured frame, never an unconfirmed AE proposal. */
    fpt_iq_triggers_t t={.valid=FPT_IQ_GAIN_VALID|FPT_IQ_WB_VALID,
        .analog_gain_q8=measured->analog_gain_q8,.wb_red_q8=r->proposed.wb_red_q8,
        .wb_blue_q8=r->proposed.wb_blue_q8};
    if(r->flags&FPT_3A_RESULT_LUX_VALID) { t.valid|=FPT_IQ_LUX_VALID;t.lux_index_q16_16=r->lux_index_q16_16; }
    if(r->flags&FPT_3A_RESULT_CCT_VALID) { t.valid|=FPT_IQ_CCT_VALID;t.cct_kelvin=r->cct_kelvin; }
    return fpt_iq_resolve(a->workspace,&t,out);
}
