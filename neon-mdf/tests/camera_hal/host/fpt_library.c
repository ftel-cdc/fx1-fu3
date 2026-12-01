/* Host-only ABI fixture. Never linked into firmware; no AE/AWB/IQ algorithm. */
#include "fpt_3a.h"
#include <string.h>
unsigned host_fpt_calls, host_fpt_resets;
size_t fpt_3a_context_size(void) { return 64; }
size_t fpt_3a_context_alignment(void) { return 16; }
fpt_3a_status_t fpt_3a_init(void *w,size_t n,const fpt_3a_config_t *c,
 const void *s,size_t sn,const void *t,size_t tn,fpt_3a_info_t *i)
{
    if(!w || n<64 || !c || !s || !sn || !t || !tn) return FPT_3A_E_PARAM;
    memset(i,0,sizeof(*i)); i->aec_columns=i->aec_rows=i->awb_columns=i->awb_rows=1;
    i->awb_oe_raw12=4095;i->initial=(fpt_3a_controls_t){123,256,425,420};
    return FPT_3A_OK;
}
fpt_3a_status_t fpt_3a_process(void *w,const fpt_3a_stats_t *s,const fpt_3a_controls_t *e,fpt_3a_result_t *r)
{
    (void)w; ++host_fpt_calls;
    *r=(fpt_3a_result_t){.frame_id=s->frame_id,.context_id=s->context_id,.proposed=*e,
        .flags=FPT_3A_RESULT_AWB_HELD|FPT_3A_RESULT_REPLAY};
    return FPT_3A_OK;
}
void fpt_3a_reset(void *w) { (void)w; ++host_fpt_resets; }

/* Ownership/transport fixture only; real library evidence comes from RV32. */
#include "fpt_iq.h"
size_t fpt_iq_context_size(void) { return 64; }
size_t fpt_iq_context_alignment(void) { return 16; }
fpt_iq_status_t fpt_iq_init(void *w,size_t n,const fpt_iq_config_t *c,const void *s,size_t sn,const void *t,size_t tn)
{ return w && n>=64 && c && s && sn && t && tn ? FPT_IQ_OK : FPT_IQ_E_PARAM; }
fpt_iq_status_t fpt_iq_resolve(const void *w,const fpt_iq_triggers_t *t,fpt_iq_profile_t *out)
{
    if(!w || !out) return FPT_IQ_E_PARAM;
    memset(out,0,sizeof(*out));
    out->wb.enabled=1;out->wb.gain_q8[1]=256;out->ccm.enabled=1;
    out->ccm.matrix_q3_9[0]=out->ccm.matrix_q3_9[4]=out->ccm.matrix_q3_9[8]=512;
    if(t) {out->wb.gain_q8[0]=(uint16_t)t->wb_red_q8;out->wb.gain_q8[2]=(uint16_t)t->wb_blue_q8;}
    return FPT_IQ_OK;
}
void fpt_iq_reset(void *w) { (void)w; }
