/* Host orchestration fixture at the receiver adapter boundary. No package
 * decoder, native AE/AWB/IQ implementation or firmware linkage. Real native
 * algorithms are exercised separately by test_native_isp / RV32 probe. */
#include "neon_camera_iq.h"
#include <string.h>
unsigned host_isp_calls,host_isp_resets;
neon_isp_iq_status_t host_iq_result;
size_t neon_isp_3a_workspace_size(void) { return 64; }
size_t neon_isp_3a_workspace_alignment(void) { return 16; }
size_t neon_isp_iq_workspace_size(void) { return 64; }
size_t neon_isp_iq_workspace_alignment(void) { return 16; }
neon_isp_3a_status_t neon_isp_3a_init(neon_isp_3a_adapter_t *a,void *w,size_t bytes,
    const neon_isp_3a_config_t *c,const void *s,size_t sn,const void *t,size_t tn,uint64_t generation,uint32_t epoch)
{
    if(!a || a->initialized || !w || bytes<64 || !c || !s || !sn || !t || !tn || !generation)
        return NEON_ISP_3A_E_PARAM;
    *a=(neon_isp_3a_adapter_t){.workspace=w,.workspace_bytes=bytes,.config=*c,
        .generation=generation,.recovery_epoch=epoch,.initialized=true,
        .info={.aec_columns=1,.aec_rows=1,.awb_columns=1,.awb_rows=1,.awb_oe_raw12=4095,
            .initial={123,256,425,420}}};
    return NEON_ISP_3A_OK;
}
void neon_isp_3a_reset(neon_isp_3a_adapter_t *a)
{
    if(!a) return;
    if(a->initialized) ++host_isp_resets;
    memset(a,0,sizeof(*a));
}
neon_camera_result_t neon_isp_3a_process(neon_isp_3a_adapter_t *a,const neon_camera_stats_snapshot_t *s,
    const neon_isp_3a_controls_t *e,bool effective_valid,neon_isp_3a_result_t *out,neon_isp_3a_status_t *status)
{
    if(!a || !a->initialized || !s || !e || !out || !status) return NEON_CAMERA_INVALID;
    *status=NEON_ISP_3A_E_STATE;
    if(!effective_valid) return NEON_CAMERA_NO_DATA;
    uint32_t delta=s->key.frame-a->last_frame;
    if(s->key.generation!=a->generation || s->key.recovery_epoch!=a->recovery_epoch ||
       (a->have_frame && (!delta || delta>=UINT32_C(0x80000000)))) return NEON_CAMERA_STALE;
    neon_camera_result_t valid=neon_camera_stats_validate(s,3);
    if(valid!=NEON_CAMERA_OK) return valid;
    ++host_isp_calls;
    *out=(neon_isp_3a_result_t){.frame_id=s->key.frame,.context_id=s->aec.identity.context,.proposed=*e,
        .flags=NEON_ISP_3A_RESULT_AWB_HELD | ((a->config.flags&NEON_ISP_3A_REPLAY)?NEON_ISP_3A_RESULT_REPLAY:0u)};
    a->last_frame=s->key.frame;a->have_frame=true;*status=NEON_ISP_3A_OK;
    return NEON_CAMERA_OK;
}
neon_isp_iq_status_t neon_isp_iq_init(neon_isp_iq_adapter_t *a,void *w,size_t n,const neon_isp_iq_config_t *c,
    const void *s,size_t sn,const void *t,size_t tn)
{
    if(!a || !w || n<64 || !c || !s || !sn || !t || !tn) return NEON_ISP_IQ_E_PARAM;
    *a=(neon_isp_iq_adapter_t){.workspace=w,.bytes=n,.initialized=true};return NEON_ISP_IQ_OK;
}
static neon_isp_iq_status_t iq(neon_isp_iq_adapter_t *a,const neon_isp_3a_controls_t *controls,fx1_isp_iq_payload_t *out)
{
    if(!a || !a->initialized || !out) return NEON_ISP_IQ_E_STATE;
    if(host_iq_result!=NEON_ISP_IQ_OK) return host_iq_result;
    memset(out,0,sizeof(*out));
    out->wb.enabled=out->ccm.enabled=1;out->wb.gain_q8[1]=256;
    out->wb.gain_q8[0]=(uint16_t)controls->wb_red_q8;out->wb.gain_q8[2]=(uint16_t)controls->wb_blue_q8;
    out->ccm.matrix_q3_9[0]=out->ccm.matrix_q3_9[4]=out->ccm.matrix_q3_9[8]=512;
    return NEON_ISP_IQ_OK;
}
neon_isp_iq_status_t neon_isp_iq_startup(neon_isp_iq_adapter_t *a,const neon_isp_3a_info_t *info,fx1_isp_iq_payload_t *out)
{ return info?iq(a,&info->initial,out):NEON_ISP_IQ_E_PARAM; }
neon_isp_iq_status_t neon_isp_iq_resolve(neon_isp_iq_adapter_t *a,const neon_isp_3a_result_t *r,
    const neon_isp_3a_controls_t *measured,fx1_isp_iq_payload_t *out)
{ return r && measured?iq(a,&r->proposed,out):NEON_ISP_IQ_E_PARAM; }
void neon_isp_iq_reset(neon_isp_iq_adapter_t *a) { if(a) memset(a,0,sizeof(*a)); }
