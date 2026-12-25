#include "fx1_isp_iq_loader.h"
#include "isp/neon_isp_geometry.h"
#include "fx1_isp/fx1_isp_csr.h"
#define R(n) FX1_ISP_##n##_OFFSET
static void wr(fx1_isp_backend_t *b,uint32_t r,uint32_t v) { b->port.io.write(b->port.io.user,r,v); }
static uint32_t rd(fx1_isp_backend_t *b,uint32_t r) { return b->port.io.read(b->port.io.user,r); }
uint32_t fx1_isp_iq_caps(const fx1_isp_profile_t *p)
{
    uint32_t caps=0;
    if(p->iq.gamma.enabled) caps|=FX1_ISP_TUNE_CAPS_GAMMA_BANK_MASK;
    if(p->iq.lsc.enabled || p->iq.ee.enabled) caps|=FX1_ISP_TUNE_CAPS_RESIDENT_OWNERSHIP_MASK;
    /* SEAL gates NR tuning against INIT defaults even when NR_2D is off. */
    uint32_t nr_ctrl=p->iq.noise.enabled?(p->iq.noise.mode|((uint32_t)p->iq.noise.median_enabled<<2)|
        ((uint32_t)(p->iq.noise.levels?p->iq.noise.levels:FX1_ISP_TUNE_NR_CTRL_LEVELS_RESET)<<FX1_ISP_TUNE_NR_CTRL_LEVELS_SHIFT)):FX1_ISP_TUNE_NR_CTRL_RESET;
    if(nr_ctrl!=FX1_ISP_TUNE_NR_CTRL_RESET || p->iq.noise.manual_variance!=FX1_ISP_TUNE_NR_VARIANCE_RESET ||
       p->iq.noise.variance_scale_q8!=FX1_ISP_TUNE_NR_SCALE_RESET ||
       (p->iq.noise.variance_min|((uint32_t)p->iq.noise.variance_max<<16))!=FX1_ISP_TUNE_NR_LIMITS_RESET ||
       p->iq.noise.blend_q8!=FX1_ISP_TUNE_NR_BLEND_RESET || p->iq.noise.seed_variance!=FX1_ISP_TUNE_NR_SEED_RESET)
        caps|=FX1_ISP_TUNE_CAPS_NR_MASK;
    for(unsigned i=0;i<4;++i) if(p->iq.noise.subband_scale_q8[i]!=FX1_ISP_TUNE_NR_LL_SCALE_RESET ||
        p->iq.noise.subband_l2_scale_q8[i]!=FX1_ISP_TUNE_NR_L2_LL_SCALE_RESET ||
        p->iq.noise.subband_l3_scale_q8[i]!=FX1_ISP_TUNE_NR_L3_LL_SCALE_RESET)
        caps|=FX1_ISP_TUNE_CAPS_NR_MASK;
    if(p->iq.cnf.blend_q8!=FX1_ISP_TUNE_CNF_BLEND_RESET) caps|=FX1_ISP_TUNE_CAPS_CNF_BLEND_MASK;
    if(p->iq.bpc.enabled && (p->iq.bpc.factory_enabled || p->iq.bpc.color_threshold_enabled)) caps|=FX1_ISP_TUNE_CAPS_BPC_CAL_MASK;
    if(p->iq.csc.look_enabled) caps|=FX1_ISP_TUNE_CAPS_CSC_LOOK_MASK;
    if(p->iq.csc.full_range) caps|=FX1_ISP_TUNE_CAPS_CSC_WIDE_RANGE_MASK;
    if(p->iq.demosaic.green_margin || p->iq.demosaic.rb_margin) caps|=FX1_ISP_TUNE_CAPS_DEMOSAIC_MASK;
    if(p->statistics.engines&1u) caps|=FX1_ISP_TUNE_CAPS_BAYER_AE_MASK;
    return caps;
}
bool fx1_isp_iq_valid(const fx1_isp_profile_t *p)
{
    if(!p || p->abi!=FX1_ISP_PROFILE_ABI) return false;
    const fx1_isp_iq_payload_t *q=&p->iq;
    /* Legacy thresholds are not guided-filter EPS. An enabled CNF needs
     * explicitly authored MAS controls; no implicit conversion is permitted. */
    if(q->cnf.tuning_chroma_threshold>510 || q->cnf.tuning_luma_threshold>255 ||
       q->cnf.tuning_blend_q8>256 || q->cnf.blend_q8>256 || q->cnf.gf_radius>7 || q->cnf.enabled>1 || q->cnf.mas_valid>1 || q->cnf.updated>1 || q->ccm.updated>1 ||
       (q->cnf.enabled && (!q->cnf.mas_valid || q->cnf.chroma_threshold ||
        q->cnf.luma_threshold)) || q->input.packing || q->input.rotation || q->input.flip || q->input.crop_left || q->input.crop_right ||
       q->input.crop_top || q->input.crop_bottom || q->resizer.enabled || q->output.format || q->output.row_padding) return false;
    if(q->blc.enabled>1 || q->blc.range_scale_enabled>1 || q->blc.pedestal>4095 ||
       q->lsc.enabled>1 || q->lsc.strength_q16>65536 || q->bpc.enabled>1 ||
       q->bpc.color_threshold_enabled>1 || q->bpc.factory_enabled>1 || q->wb.enabled>1 ||
       q->dg.enabled>1 || q->ccm.enabled>1 || q->gamma.enabled>1 || q->csc.standard>1 ||
       q->csc.full_range>1 || q->csc.look_enabled>1 || q->gtm.enabled>1 || q->gtm.manual>1 ||
       q->noise.enabled>1 || q->noise.mode>2 || q->noise.levels>3 || q->noise.median_enabled>1 || q->noise.blend_q8>256 ||
       q->noise.variance_min>q->noise.variance_max || q->ee.enabled>1) return false;
    for(unsigned i=0;i<4;++i) if(q->blc.offset[i]>4095 || q->blc.scale_q16[i]>262143) return false;
    for(unsigned i=0;i<3;++i) if(q->wb.gain_q8[i]>4095 ||
        q->ccm.offset_q3_9[i]<-2048 || q->ccm.offset_q3_9[i]>2047) return false;
    if(q->dg.gain_q8>4095) return false;
    for(unsigned i=0;i<9;++i) if(q->ccm.matrix_q3_9[i]<-2048 || q->ccm.matrix_q3_9[i]>2047) return false;
    if(q->lsc.enabled) {
        if(q->lsc.nx<2 || q->lsc.nx>32 || q->lsc.ny<2 || q->lsc.ny>32) return false;
        for(unsigned i=0;i<4u*q->lsc.nx*q->lsc.ny;++i)
            if(!q->lsc.gain_q18[i] || q->lsc.gain_q18[i]>0x1fffffu) return false;
    }
    if(q->bpc.factory_count>FX1_ISP_IQ_BPC_MAX_POINTS) return false;
    for(unsigned i=0;i<6;++i) if(q->bpc.threshold[i]>4095) return false;
    if(q->gamma.enabled) for(unsigned i=0;i<256;++i)
        if(q->gamma.curve[i]>4095 || (i && q->gamma.curve[i]<q->gamma.curve[i-1])) return false;
    if(q->csc.brightness < -512 || q->csc.brightness>511 || q->csc.contrast_q8>4095) return false;
    for(unsigned i=0;i<4;++i) if(q->csc.chroma_matrix_q14[i]<-131072 || q->csc.chroma_matrix_q14[i]>131071) return false;
    if(q->ee.enabled) {
        if(q->ee.alpha_q15>32768 || q->ee.beta_q15>32768 || q->ee.activity_enabled>1 ||
            q->ee.contrast_enabled>1 || q->ee.radial_enabled>1 || q->ee.center_x2[0]>8191 || q->ee.center_x2[1]>8191) return false;
        for(unsigned i=0;i<3;++i) if(q->ee.radial_r2_thresholds[i]>0x7ffffffu ||
            (i && q->ee.radial_r2_thresholds[i]<q->ee.radial_r2_thresholds[i-1])) return false;
        for(unsigned i=0;i<4;++i) if(q->ee.radial_gain_q15[i]>49152) return false;
        for(unsigned i=0;i<64;++i) if(q->ee.activity_q15[i]>32768 || q->ee.luma_q15[i]>32768) return false;
        for(unsigned i=0;i<32;++i) if(q->ee.contrast_pos_q15[i]>32768 || q->ee.contrast_neg_q15[i]>32768) return false;
    }
    const fx1_isp_statistics_config_t *s=&p->statistics;
    if(s->engines&~7u) return false;
    if((s->engines&1u) && (!s->ae_columns || s->ae_columns>32 || !s->ae_rows || s->ae_rows>24 ||
        s->ae_clip_min>s->ae_clip_max || s->ae_clip_max>4095 || s->ae_ue>s->ae_oe || s->ae_oe>4095 || s->ae_source>1)) return false;
    if((s->engines&2u) && (!s->awb_columns || s->awb_columns>64 || !s->awb_rows || s->awb_rows>32 ||
        s->awb_ue>s->awb_oe || s->awb_oe>4095)) return false;
    return true;
}
bool fx1_isp_iq_geometry(const fx1_isp_profile_t *p,const neon_isp_session_config_t *c)
{
    uint32_t w,h;
    if(neon_isp_active_geometry(c,&w,&h)!=NEON_CAMERA_OK || p->statistics.engines!=c->stats_capture_mask) return false;
    const fx1_isp_iq_payload_t *q=&p->iq;
    if((q->input.bpp && (q->input.bpp!=c->raw_depth || q->input.bayer_pattern!=c->bayer_pattern)) ||
       (q->input.width && (q->input.width!=w || q->input.height!=h)) ||
       (q->demosaic.width && (q->demosaic.width!=w || q->demosaic.height!=h)) ||
       (q->output.width && (q->output.width!=w || q->output.height!=h)) ||
       (q->lsc.enabled && (q->lsc.nx>w || q->lsc.ny>h)) ||
       ((p->statistics.engines&2u) && (p->statistics.awb_columns>w/2 || p->statistics.awb_rows>h/2))) return false;
    /* Nonzero package strides are constraints, not requests to reconfigure
     * DMA. STREAM has a packed raster of unpacked16 samples, no RAW DMA stride. */
    uint32_t input_stride=c->source==NEON_ISP_SOURCE_STREAM?2u*c->width:c->raw_stride;
    if((q->input.stride_bytes && q->input.stride_bytes!=input_stride) ||
       (q->output.y_stride_bytes && q->output.y_stride_bytes!=c->y_stride) ||
       (q->output.uv_stride_bytes && q->output.uv_stride_bytes!=c->uv_stride)) return false;
    if(q->ee.enabled && q->ee.radial_enabled && (q->ee.center_x2[0]>2*(w-1) || q->ee.center_x2[1]>2*(h-1))) return false;
    uint32_t previous=0;
    for(unsigned i=0;i<q->bpc.factory_count;++i) {
        uint32_t position=(uint32_t)q->bpc.points[i].y*w+q->bpc.points[i].x;
        if(q->bpc.points[i].x>=w || q->bpc.points[i].y>=h || (i && position<=previous)) return false;
        previous=position;
    }
    return true;
}
neon_camera_result_t fx1_isp_iq_load(fx1_isp_backend_t *b)
{
    const fx1_isp_profile_t *p=b->transaction.profile.data;
    const fx1_isp_iq_payload_t *q=&p->iq;
    if(!fx1_isp_iq_geometry(p,&b->config)) return NEON_CAMERA_UNSUPPORTED;
    /* Three residents; bank ownership includes sealed inactive banks. The
     * target bank was unsealed before this call. Never infer free from idle.
     * On VP_FX1_V3.0 (MAS Table 31), LSC LOAD_BEGIN also rejects active_profile
     * even when active_valid is 0 (reset active_profile=0). */
#if !defined(FX1_PLATFORM_FPGA) /* the FPGA images never use vp_direct_ingress and count every byte of code */
    unsigned hw_active = (rd(b, R(LSC_PROFILE_STATUS)) &
                          FX1_ISP_LSC_PROFILE_STATUS_ACTIVE_PROFILE_MASK) >>
                         FX1_ISP_LSC_PROFILE_STATUS_ACTIVE_PROFILE_SHIFT;
#endif
    unsigned resident;
    for(resident=0;resident<3;++resident) {
#if !defined(FX1_PLATFORM_FPGA)
        bool pinned=b->vp_direct_ingress && q->lsc.enabled && resident==hw_active;
#else
        bool pinned=false;
#endif
        for(unsigned bank=0;bank<2;++bank)
            if(b->bank_resident_valid[bank] && b->bank_resident[bank]==resident) pinned=true;
        if(!pinned) break;
    }
    if(resident==3) return NEON_CAMERA_BUSY;
    b->resident=(uint8_t)resident;b->table_stage=b->table_index=0;
    if(q->lsc.enabled && rd(b,R(LSC_MESH_NODES))!=((uint32_t)q->lsc.nx|((uint32_t)q->lsc.ny<<8))) return NEON_CAMERA_UNSUPPORTED;
    wr(b,R(BLC_CTRL),q->blc.enabled);wr(b,R(BLC_GAIN_SEL),(uint32_t)q->blc.range_scale_enabled<<8);
    wr(b,R(BLC_OFS_G0_DFT),q->blc.pedestal);
    for(unsigned i=0;i<4;++i) wr(b,R(BLC_OFS_G0_R)+4*i,q->blc.offset[i]);
    for(unsigned i=0;i<4;++i) wr(b,R(BLC_SCALE_G0_R)+4*i,q->blc.scale_q16[i]);
    wr(b,R(LSC_CTRL),0);wr(b,R(LSC_STRENGTH),q->lsc.strength_q16);
    wr(b,R(TUNE_LSC_CTRL),0); /* uniform DDA mesh; select resident after validation */
    wr(b,R(BPC_CTRL),q->bpc.enabled);
    wr(b,R(BPC_THRESH),((uint32_t)q->bpc.threshold[0]<<16)|q->bpc.threshold[1]);
    wr(b,R(TUNE_BPC_CTRL),q->bpc.enabled?(q->bpc.color_threshold_enabled|((uint32_t)q->bpc.factory_enabled<<1)):0u);
    wr(b,R(TUNE_BPC_G_THRESH),q->bpc.threshold[2]|((uint32_t)q->bpc.threshold[3]<<16));
    wr(b,R(TUNE_BPC_RB_THRESH),q->bpc.threshold[4]|((uint32_t)q->bpc.threshold[5]<<16));
    wr(b,R(TUNE_BPC_COUNT),q->bpc.factory_count);
    wr(b,R(WB_CTRL),q->wb.enabled);
    wr(b,R(WB_GAIN_R),q->wb.gain_q8[0]);wr(b,R(WB_GAIN_G),q->wb.gain_q8[1]);wr(b,R(TUNE_WB_GB),q->wb.gain_q8[1]);wr(b,R(WB_GAIN_B),q->wb.gain_q8[2]);
    wr(b,R(DG_CTRL),q->dg.enabled);wr(b,R(DG_GAIN),q->dg.gain_q8);
    if(fx1_isp_iq_caps(p)&FX1_ISP_TUNE_CAPS_DEMOSAIC_MASK) wr(b,R(TUNE_DEMOSAIC_MARGIN),q->demosaic.green_margin|((uint32_t)q->demosaic.rb_margin<<16));
    wr(b,R(CCM_CTRL),q->ccm.enabled|((uint32_t)q->ccm.updated<<2));
    for(unsigned i=0;i<9;++i) wr(b,R(CCM_CRR)+4*i,(uint16_t)q->ccm.matrix_q3_9[i]&4095u);
    for(unsigned i=0;i<3;++i) wr(b,R(CCM_OFS_R)+4*i,(uint16_t)q->ccm.offset_q3_9[i]&4095u);
    wr(b,R(GAMMA_CTRL),0);
    wr(b,R(CSC_CTRL),q->csc.standard);
    wr(b,R(TUNE_CSC_CTRL),q->csc.look_enabled|((uint32_t)q->csc.full_range<<1));
    wr(b,R(TUNE_CSC_CONTRAST),q->csc.contrast_q8);wr(b,R(TUNE_CSC_BRIGHTNESS),(uint16_t)q->csc.brightness&1023u);
    for(unsigned i=0;i<4;++i) wr(b,R(TUNE_CSC_UU)+4*i,(uint32_t)q->csc.chroma_matrix_q14[i]&0x3ffffu);
    wr(b,R(GTM_CTRL),((uint32_t)q->gtm.manual<<1)|(q->gtm.manual?0u:q->gtm.enabled));
    if(!q->ee.enabled) wr(b,R(EE_CTRL),0);
    wr(b,R(GTM_KEY),q->gtm.key_q8);wr(b,R(GTM_LWHITE),q->gtm.lwhite_q8);wr(b,R(GTM_ROI_LOG2),q->gtm.roi_log2);
    wr(b,R(NR_2D_CTRL),q->noise.enabled);
    wr(b,R(TUNE_NR_CTRL),q->noise.enabled?(q->noise.mode|((uint32_t)q->noise.median_enabled<<2)|
        ((uint32_t)(q->noise.levels?q->noise.levels:FX1_ISP_TUNE_NR_CTRL_LEVELS_RESET)<<FX1_ISP_TUNE_NR_CTRL_LEVELS_SHIFT)):FX1_ISP_TUNE_NR_CTRL_RESET);
    wr(b,R(TUNE_NR_VARIANCE),q->noise.manual_variance);wr(b,R(TUNE_NR_SCALE),q->noise.variance_scale_q8);
    wr(b,R(TUNE_NR_LIMITS),q->noise.variance_min|((uint32_t)q->noise.variance_max<<16));
    for(unsigned i=0;i<4;++i) {
        wr(b,R(TUNE_NR_LL_SCALE)+4*i,q->noise.subband_scale_q8[i]);
        wr(b,R(TUNE_NR_L2_LL_SCALE)+4*i,q->noise.subband_l2_scale_q8[i]);
        wr(b,R(TUNE_NR_L3_LL_SCALE)+4*i,q->noise.subband_l3_scale_q8[i]);
    }
    wr(b,R(TUNE_NR_BLEND),q->noise.blend_q8);wr(b,R(TUNE_NR_SEED),q->noise.seed_variance);
    wr(b,R(CNF_CTRL),q->cnf.enabled|((uint32_t)q->cnf.updated<<2));
    if(q->cnf.mas_valid) wr(b,R(CNF_GF_EPS),(q->cnf.gf_eps&0xFFFFu)|((uint32_t)(q->cnf.gf_radius&7u)<<16));
    wr(b,R(TUNE_CNF_BLEND),q->cnf.blend_q8);
    const fx1_isp_statistics_config_t *s=&p->statistics;
    uint32_t w=0,h=0;
    if(neon_isp_active_geometry(&b->config,&w,&h)!=NEON_CAMERA_OK) return NEON_CAMERA_INVALID;
    wr(b,R(AEC_CTRL),s->engines&1u);wr(b,R(AEC_CONTEXT_ID),s->context);
    if(s->engines&1u) {
        wr(b,R(AEC_ZONE_CFG),s->ae_columns|((uint32_t)s->ae_rows<<8));
        wr(b,R(AEC_ZONE_SIZE),(w+s->ae_columns-1u)/s->ae_columns|(((h+s->ae_rows-1u)/s->ae_rows)<<16));
        wr(b,R(AEC_SAMPLE_CLIP),s->ae_clip_min|((uint32_t)s->ae_clip_max<<16));
        wr(b,R(AEC_THRESH),s->ae_ue|((uint32_t)s->ae_oe<<16));wr(b,R(TUNE_AEC_SOURCE),s->ae_source);
    }
    wr(b,R(AWB_CTRL),(s->engines&2u)?1u|((uint32_t)s->awb_columns<<1)|((uint32_t)s->awb_rows<<8):0u);
    wr(b,R(AWB_CONTEXT_ID),s->context);wr(b,R(AWB_UNDEREXPOSED_LIMIT),s->awb_ue);wr(b,R(AWB_SATURATION_LIMIT),s->awb_oe);
    wr(b,R(TUNE_AWB_CTRL),0); /* ABI has no hardware color-region programming output */
    wr(b,R(AF_CTRL),(s->engines>>2)&1u);wr(b,R(AF_CONTEXT_ID),s->context);
    wr(b,R(TUNE_PROFILE_ID),b->transaction.profile.id);
    b->port.io.barrier(b->port.io.user);
    return rd(b,R(TUNE_ERROR))?NEON_CAMERA_HW_ERROR:NEON_CAMERA_OK;
}
