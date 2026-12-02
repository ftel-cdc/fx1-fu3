#include "neon_camera_iq.h"
#include <string.h>

size_t neon_isp_iq_workspace_size(void) { return sizeof(neon_isp_iq_workspace_t); }
size_t neon_isp_iq_workspace_alignment(void) { return _Alignof(neon_isp_iq_workspace_t); }
static uint16_t le16(const uint8_t *p)
{ return (uint16_t)((uint16_t)p[0]|((uint16_t)p[1]<<8)); }
static uint32_t le32(const uint8_t *p)
{ return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
/* Arithmetic sign extension, avoiding implementation-defined unsigned casts. */
static int16_t signed16(const uint8_t *p)
{ uint16_t u=le16(p);return (int16_t)((int32_t)(u&32767u)-(int32_t)(u&32768u)); }
static int32_t signed32(const uint8_t *p)
{ uint32_t u=le32(p);return (int32_t)(u&INT32_MAX)-(u>>31 ? INT32_MAX : 0)-(int32_t)(u>>31); }
static const uint8_t *fixed(const isp_package_t *p,isp_pipeline_block_id_t id,uint16_t revision,uint32_t size)
{
    const isp_pipeline_block_view_t *b=isp_pipeline_block_find(&p->pipeline,id);
    return b && b->payload && b->schema_revision==revision && b->size==size ? b->payload:NULL;
}
/* Only current public fixed layouts are accepted. Older layouts require an
 * explicit migration, never default values for missing settings. The native
 * decoder validates container/CRC/binding and typed dynamic blocks first. */
static bool input_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_INPUT_FORMATTER,2,24);
    if(!b || b[0]!=1 || b[1]!=p->sensor_mode.raw_bits || b[3] || b[15] || b[12]>1 || b[13]>3 || b[14]>3)
        return false;
    uint32_t cfa;
    switch(b[2]) { case 0:cfa=0;break;case 1:cfa=3;break;case 2:cfa=1;break;case 3:cfa=2;break;default:return false; }
    if(cfa!=0 || b[2]!=p->sensor_mode.bayer_pattern) return false;
    q->input.width=le16(b+4);q->input.height=le16(b+6);q->input.stride_bytes=le32(b+8);
    q->input.packing=b[12];q->input.rotation=b[13];q->input.flip=b[14];
    q->input.crop_left=le16(b+16);q->input.crop_right=le16(b+18);
    q->input.crop_top=le16(b+20);q->input.crop_bottom=le16(b+22);
    return q->input.width==p->sensor_mode.width && q->input.height==p->sensor_mode.height &&
        (!q->input.stride_bytes || (!(q->input.stride_bytes&1u) && q->input.stride_bytes>=2u*q->input.width)) &&
        (uint32_t)q->input.crop_left+q->input.crop_right<q->input.width &&
        (uint32_t)q->input.crop_top+q->input.crop_bottom<q->input.height;
}
static bool wb_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_WB,1,8);
    if(!b || b[0]>1 || b[1]) return false;
    q->wb.enabled=b[0];
    for(unsigned i=0;i<3;++i) {
        q->wb.gain_q8[i]=le16(b+2+2*i);
        if(!q->wb.gain_q8[i] || q->wb.gain_q8[i]>4095) return false;
    }
    return q->wb.gain_q8[1]==256;
}
static bool dg_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_DG,1,4);
    if(!b || b[0]>1 || b[1]) return false;
    q->dg.enabled=b[0];q->dg.gain_q8=le16(b+2);
    return q->dg.gain_q8 && q->dg.gain_q8<=4095;
}
static bool demosaic_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_DEMOSAIC,2,8);
    if(!b) return false;
    q->demosaic.width=le16(b);q->demosaic.height=le16(b+2);
    q->demosaic.green_margin=le16(b+4);q->demosaic.rb_margin=le16(b+6);
    return q->demosaic.width==p->sensor_mode.width && q->demosaic.height==p->sensor_mode.height;
}
static bool csc_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_CSC,2,24);
    if(!b || b[1]>1 || b[2]>1 || b[3]) return false;
    switch(b[0]) { case 0:q->csc.standard=0;break;case 1:q->csc.standard=1;break;default:return false; }
    q->csc.full_range=b[1];q->csc.look_enabled=b[2];q->csc.contrast_q8=le16(b+4);q->csc.brightness=signed16(b+6);
    if(q->csc.contrast_q8>4095 || q->csc.brightness< -512 || q->csc.brightness>511) return false;
    for(unsigned i=0;i<4;++i) {
        q->csc.chroma_matrix_q14[i]=signed32(b+8+4*i);
        if(q->csc.chroma_matrix_q14[i]< -131072 || q->csc.chroma_matrix_q14[i]>131071) return false;
    }
    return true;
}
static bool gtm_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_GTM,2,137);
    if(!b || b[0]>1 || b[1]>1 || b[6]>31) return false;
    q->gtm.enabled=b[0];q->gtm.manual=b[1];q->gtm.key_q8=le16(b+2);q->gtm.lwhite_q8=le16(b+4);q->gtm.roi_log2=b[6];
    for(unsigned i=0;i<65;++i) q->gtm.ratio_q8[i]=le16(b+7+2*i);
    return q->gtm.key_q8<=255 && q->gtm.lwhite_q8;
}
static bool resizer_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_RESIZER,1,7);
    if(!b || b[0]>1 || b[6]>1) return false;
    q->resizer.enabled=b[0];q->resizer.mode=b[1];q->resizer.input_width=le16(b+2);
    q->resizer.input_height=le16(b+4);q->resizer.update=b[6];
    /* Receiver backend currently supports bypass only. Preserve the encoded
     * mode but refuse enabled scaling instead of inventing its enum/rate. */
    return !q->resizer.enabled && !q->resizer.mode &&
        q->resizer.input_width==p->sensor_mode.width && q->resizer.input_height==p->sensor_mode.height;
}
static bool output_setting(const isp_package_t *p,fx1_isp_iq_payload_t *q)
{
    const uint8_t *b=fixed(p,ISP_PIPELINE_OUTPUT_FORMATTER,2,12);
    if(!b || b[0]!=1 || b[1]!=0 || b[2]>1 || b[3]) return false;
    q->output.format=0; /* schema NV12 -> receiver NV12 */
    q->output.row_padding=b[2];q->output.width=le16(b+4);q->output.height=le16(b+6);
    q->output.y_stride_bytes=le16(b+8);q->output.uv_stride_bytes=le16(b+10);
    return q->output.width==p->sensor_mode.width && q->output.height==p->sensor_mode.height &&
        !((q->output.width|q->output.height)&1u) && q->output.y_stride_bytes>=q->output.width &&
        q->output.uv_stride_bytes>=q->output.width;
}
static neon_isp_iq_status_t resolve(neon_isp_iq_adapter_t *a,const isp_controls_t *controls,
    const isp_iq_trigger_context_t *triggers,bool replace_wb,fx1_isp_iq_payload_t *q)
{
    if(!a || !a->initialized || !controls || !q) return NEON_ISP_IQ_E_STATE;
    neon_isp_iq_workspace_t *w=a->workspace;
    const isp_package_t *p=&w->package;
    /* Caller must discard scratch on error; it is never published partially. */
    memset(q,0,sizeof(*q));
    if(!input_setting(p,q) || !wb_setting(p,q) || !dg_setting(p,q) || !demosaic_setting(p,q) ||
       !csc_setting(p,q) || !gtm_setting(p,q) || !resizer_setting(p,q) || !output_setting(p,q))
        return NEON_ISP_IQ_E_UNSUPPORTED;
    isp_frame_iq_setting_t frame={0};
    isp_lsc_setting_t lsc;
    isp_bpc_setting_t bpc;
    isp_cnf_setting_t cnf;
    isp_noise_setting_t noise;
#define BLOCK(id) isp_pipeline_block_find(&p->pipeline,ISP_PIPELINE_##id)
    if(isp_iq_frame_setting_with_triggers(&p->pipeline,controls,p->tuning.default_profile_id,triggers,&frame)!=ISP_OK ||
       isp_iq_lsc_setting(BLOCK(LSC),triggers,&lsc)!=ISP_OK ||
       isp_iq_bpc_setting(BLOCK(BPC),controls->analog_gain_q8,p->sensor_mode.width,p->sensor_mode.height,&bpc)!=ISP_OK ||
       isp_iq_gamma_setting(BLOCK(GAMMA),triggers,&w->gamma)!=ISP_OK ||
       isp_iq_cnf_setting(BLOCK(CNF),controls->analog_gain_q8,&cnf)!=ISP_OK ||
       isp_iq_noise_setting(BLOCK(NOISE_2D),controls->analog_gain_q8,&noise)!=ISP_OK ||
       isp_iq_sharpness_setting(BLOCK(EE),controls->analog_gain_q8,p->sensor_mode.width,p->sensor_mode.height,&w->sharpness)!=ISP_OK)
        return NEON_ISP_IQ_E_BINARY;
    q->blc.enabled=frame.blc_enable;q->blc.range_scale_enabled=frame.blc_range_scale_enable;
    q->blc.pedestal=frame.blc_shared_pedestal;
    memcpy(q->blc.offset,frame.blc_offset,sizeof(q->blc.offset));memcpy(q->blc.scale_q16,frame.blc_scale_q16,sizeof(q->blc.scale_q16));
    q->ccm.enabled=frame.ccm_enable;memcpy(q->ccm.matrix_q3_9,frame.ccm_matrix_q3_9,sizeof(q->ccm.matrix_q3_9));
    memcpy(q->ccm.offset_q3_9,frame.ccm_offset_q3_9,sizeof(q->ccm.offset_q3_9));
    /* Preserve authored WB enable. Replace only values with proven controls;
     * startup WB is supplied by native startup API when explicitly enabled. */
    if(replace_wb) memcpy(q->wb.gain_q8,frame.wb_gain_q8,sizeof(q->wb.gain_q8));
    q->lsc.enabled=lsc.enabled;q->lsc.nx=lsc.nx;q->lsc.ny=lsc.ny;q->lsc.strength_q16=lsc.strength_q16;
    uint32_t coefficients=4u*lsc.nx*lsc.ny;
    if(coefficients>FX1_ISP_IQ_LSC_MAX_COEFFICIENTS) return NEON_ISP_IQ_E_BINARY;
    for(uint32_t i=0;i<coefficients;++i)
        if(isp_iq_lsc_coefficient(BLOCK(LSC),&lsc,i,&q->lsc.gain_q18[i])!=ISP_OK) return NEON_ISP_IQ_E_BINARY;
    q->bpc.enabled=bpc.enabled;q->bpc.color_threshold_enabled=bpc.color_threshold_enable;q->bpc.factory_enabled=bpc.factory_enable;
    memcpy(q->bpc.threshold,bpc.threshold,sizeof(q->bpc.threshold));q->bpc.factory_count=bpc.factory_count;
    if(bpc.factory_count>FX1_ISP_IQ_BPC_MAX_POINTS || (bpc.factory_count && !bpc.factory_coordinates)) return NEON_ISP_IQ_E_BINARY;
    for(unsigned i=0;i<bpc.factory_count;++i) {
        q->bpc.points[i].x=le16(bpc.factory_coordinates+4*i);q->bpc.points[i].y=le16(bpc.factory_coordinates+4*i+2);
    }
    q->gamma.enabled=w->gamma.enabled;memcpy(q->gamma.curve,w->gamma.curve,sizeof(q->gamma.curve));
    q->cnf.enabled=cnf.enabled;q->cnf.chroma_threshold=cnf.chroma_threshold;q->cnf.luma_threshold=cnf.luma_threshold;q->cnf.blend_q8=cnf.chroma_blend_q8;
    q->noise.enabled=noise.enabled;q->noise.mode=noise.mode;q->noise.median_enabled=noise.median_prefilter_enabled;
    q->noise.manual_variance=noise.manual_variance;q->noise.variance_scale_q8=noise.variance_scale_q8;
    q->noise.variance_min=noise.variance_min;q->noise.variance_max=noise.variance_max;
    q->noise.blend_q8=noise.blend_q8;q->noise.seed_variance=noise.seed_variance;
    memcpy(q->noise.subband_scale_q8,noise.subband_scale_q8,sizeof(q->noise.subband_scale_q8));
    memcpy(q->noise.variance_curve,noise.variance_curve,sizeof(q->noise.variance_curve));
    const isp_sharpness_setting_t *ee=&w->sharpness;
    q->ee.enabled=ee->enabled;q->ee.activity_enabled=ee->activity_enable;q->ee.contrast_enabled=ee->contrast_enable;
    q->ee.radial_enabled=ee->radial_enable;q->ee.clamp_pos=ee->clamp_pos;q->ee.clamp_neg=ee->clamp_neg;
    q->ee.alpha_q15=ee->alpha_q15;q->ee.beta_q15=ee->beta_q15;
    memcpy(q->ee.center_x2,ee->radial_center_x2,sizeof(q->ee.center_x2));
    memcpy(q->ee.radial_gain_q15,ee->radial_gain_q15,sizeof(q->ee.radial_gain_q15));
    memcpy(q->ee.radial_r2_thresholds,ee->radial_r2_thresholds,sizeof(q->ee.radial_r2_thresholds));
    memcpy(q->ee.activity_q15,ee->activity_lut_q15,sizeof(q->ee.activity_q15));
    memcpy(q->ee.luma_q15,ee->luma_lut_q15,sizeof(q->ee.luma_q15));
    memcpy(q->ee.contrast_pos_q15,ee->contrast_pos_lut_q15,sizeof(q->ee.contrast_pos_q15));
    memcpy(q->ee.contrast_neg_q15,ee->contrast_neg_lut_q15,sizeof(q->ee.contrast_neg_q15));
#undef BLOCK
    /* Values stay intact on unsupported enabled CNF; never synthesize GF_EPS. */
    return q->cnf.enabled ? NEON_ISP_IQ_E_UNSUPPORTED:NEON_ISP_IQ_OK;
}
neon_isp_iq_status_t neon_isp_iq_init(neon_isp_iq_adapter_t *a,void *memory,size_t bytes,
    const neon_isp_iq_config_t *c,const void *s,size_t sn,const void *t,size_t tn)
{
    if(!a || a->initialized || !memory || !c || c->abi_version!=NEON_ISP_IQ_ABI_VERSION ||
       bytes<neon_isp_iq_workspace_size() || (uintptr_t)memory%neon_isp_iq_workspace_alignment()) return NEON_ISP_IQ_E_PARAM;
    neon_isp_iq_workspace_t *w=memory;
    memset(w,0,sizeof(*w));
    neon_isp_3a_config_t mode={NEON_ISP_3A_ABI_VERSION,c->width,c->height,c->raw_bits,c->bayer_pattern,0};
    neon_isp_3a_status_t status=neon_isp_package_open(&w->package,&mode,s,sn,t,tn);
    if(status!=NEON_ISP_3A_OK) return status==NEON_ISP_3A_E_MODE?NEON_ISP_IQ_E_MODE:NEON_ISP_IQ_E_BINARY;
    *a=(neon_isp_iq_adapter_t){.workspace=memory,.bytes=bytes,.initialized=true};return NEON_ISP_IQ_OK;
}
void neon_isp_iq_reset(neon_isp_iq_adapter_t *a)
{
    if(!a) return;
    if(a->initialized) memset(a->workspace,0,sizeof(neon_isp_iq_workspace_t));
    memset(a,0,sizeof(*a));
}
neon_isp_iq_status_t neon_isp_iq_startup(neon_isp_iq_adapter_t *a,const neon_isp_3a_info_t *info,fx1_isp_iq_payload_t *out)
{
    if(!a || !a->initialized || !info) return NEON_ISP_IQ_E_STATE;
    neon_isp_iq_workspace_t *w=a->workspace;
    isp_controls_t controls={.exposure_lines=info->initial.exposure_lines,.analog_gain_q8=info->initial.analog_gain_q8,
        .wb_red_q8=info->initial.wb_red_q8,.wb_blue_q8=info->initial.wb_blue_q8};
    isp_iq_trigger_context_t triggers={.valid_mask=ISP_IQ_TRIGGER_VALID_GAIN,.analog_gain_q8=controls.analog_gain_q8};
    /* Startup CCT is not a measured trigger. Preserve authored fixed WB unless
     * the package explicitly enables the native AWB startup override. */
    return resolve(a,&controls,&triggers,w->package.tuning.awb.startup_enabled!=0,out);
}
neon_isp_iq_status_t neon_isp_iq_resolve(neon_isp_iq_adapter_t *a,const neon_isp_3a_result_t *r,
    const neon_isp_3a_controls_t *measured,fx1_isp_iq_payload_t *out)
{
    if(!r || !measured) return NEON_ISP_IQ_E_PARAM;
    isp_controls_t controls={.exposure_lines=measured->exposure_lines,.analog_gain_q8=measured->analog_gain_q8,
        .wb_red_q8=r->proposed.wb_red_q8,.wb_blue_q8=r->proposed.wb_blue_q8};
    isp_iq_trigger_context_t triggers={.valid_mask=ISP_IQ_TRIGGER_VALID_GAIN,.analog_gain_q8=measured->analog_gain_q8,
        .source_frame_id=r->frame_id,.source_context_id=r->context_id};
    if(r->flags&NEON_ISP_3A_RESULT_LUX_VALID) {
        triggers.valid_mask|=ISP_IQ_TRIGGER_VALID_LUX;triggers.lux_index_q16_16=r->lux_index_q16_16;
    }
    if((r->flags&NEON_ISP_3A_RESULT_CCT_VALID) && !(r->flags&NEON_ISP_3A_RESULT_CCT_INITIAL)) {
        triggers.valid_mask|=ISP_IQ_TRIGGER_VALID_CCT;triggers.cct_kelvin=r->cct_kelvin;
    }
    return resolve(a,&controls,&triggers,true,out);
}

