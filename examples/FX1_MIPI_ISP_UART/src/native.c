#include <string.h>
#include <limits.h>
#include "native.h"
#include "image_layout.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
extern const unsigned char native_sensor[],native_sensor_end[],native_tuning[],native_tuning_end[];
/* AEC RAW12 sum -> native 8-bit equivalent, same convention as receiver adapter. */
static uint64_t norm(uint64_t sum,uint32_t count)
{ uint64_t n=sum>>4,limit=(uint64_t)count*255u;return n>limit?limit:n; }
/* Validate the complete candidate against the same board geometry as main.c.
 * Callers retain scratch ownership and must discard it if mapping fails. */
static bool profile_valid(const fx1_isp_profile_t *p)
{
 const neon_isp_session_config_t config={.width=WIDTH,.height=HEIGHT,
  .y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.dma_alignment=16,.raw_depth=10,.bayer_pattern=0,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.stream_drop=true,
  .stats_capture_mask=p->statistics.engines};
 return fx1_isp_iq_valid(p) && fx1_isp_iq_geometry(p,&config);
}
bool native_gain_iq(native_state_t *n,uint32_t gain,fx1_isp_profile_t *p)
{
 isp_noise_setting_t noise;
 isp_bpc_setting_t bpc;
 isp_cnf_setting_t cnf;
 isp_sharpness_setting_t *ee=&n->sharpness;
#define BLOCK(id) isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_##id)
 if(!gain || isp_iq_noise_setting(BLOCK(NOISE_2D),gain,&noise)!=ISP_OK ||
    isp_iq_sharpness_setting(BLOCK(EE),gain,WIDTH,HEIGHT,ee)!=ISP_OK ||
    isp_iq_bpc_setting(BLOCK(BPC),gain,WIDTH,HEIGHT,&bpc)!=ISP_OK ||
    isp_iq_cnf_setting(BLOCK(CNF),gain,&cnf)!=ISP_OK ||
    bpc.factory_count>FX1_ISP_IQ_BPC_MAX_POINTS || (bpc.factory_count && !bpc.factory_coordinates))return false;
#undef BLOCK
 fx1_isp_iq_payload_t *q=&p->iq;
 q->noise.enabled=noise.enabled;q->noise.mode=noise.mode;q->noise.levels=noise.levels;q->noise.median_enabled=noise.median_prefilter_enabled;
 q->noise.manual_variance=noise.manual_variance;q->noise.variance_scale_q8=noise.variance_scale_q8;
 q->noise.variance_min=noise.variance_min;q->noise.variance_max=noise.variance_max;
 q->noise.blend_q8=noise.blend_q8;q->noise.seed_variance=noise.seed_variance;
 memcpy(q->noise.subband_scale_q8,noise.subband_scale_q8,sizeof(q->noise.subband_scale_q8));
 memcpy(q->noise.subband_l2_scale_q8,noise.subband_l2_scale_q8,sizeof(q->noise.subband_l2_scale_q8));
 memcpy(q->noise.subband_l3_scale_q8,noise.subband_l3_scale_q8,sizeof(q->noise.subband_l3_scale_q8));
 memcpy(q->noise.variance_curve,noise.variance_curve,sizeof(q->noise.variance_curve));
 q->ee.enabled=ee->enabled;q->ee.activity_enabled=ee->activity_enable;q->ee.contrast_enabled=ee->contrast_enable;
 q->ee.radial_enabled=ee->radial_enable;q->ee.alpha_q15=ee->alpha_q15;q->ee.beta_q15=ee->beta_q15;
 q->ee.clamp_pos=ee->clamp_pos;q->ee.clamp_neg=ee->clamp_neg;
 memcpy(q->ee.center_x2,ee->radial_center_x2,sizeof(q->ee.center_x2));
 memcpy(q->ee.radial_r2_thresholds,ee->radial_r2_thresholds,sizeof(q->ee.radial_r2_thresholds));
 memcpy(q->ee.radial_gain_q15,ee->radial_gain_q15,sizeof(q->ee.radial_gain_q15));
 memcpy(q->ee.activity_q15,ee->activity_lut_q15,sizeof(q->ee.activity_q15));
 memcpy(q->ee.luma_q15,ee->luma_lut_q15,sizeof(q->ee.luma_q15));
 memcpy(q->ee.contrast_pos_q15,ee->contrast_pos_lut_q15,sizeof(q->ee.contrast_pos_q15));
 memcpy(q->ee.contrast_neg_q15,ee->contrast_neg_lut_q15,sizeof(q->ee.contrast_neg_q15));
 q->bpc.enabled=bpc.enabled;q->bpc.color_threshold_enabled=bpc.color_threshold_enable;q->bpc.factory_enabled=bpc.factory_enable;
 memcpy(q->bpc.threshold,bpc.threshold,sizeof(q->bpc.threshold));q->bpc.factory_count=bpc.factory_count;
 uint32_t previous=0;
 for(unsigned i=0;i<bpc.factory_count;++i) {
  uint16_t x,y;
  if(isp_iq_bpc_coordinate(&bpc,i,&x,&y)!=ISP_OK)return false;
  uint32_t position=(uint32_t)y*WIDTH+x;
  if(x>=WIDTH || y>=HEIGHT || (i && position<=previous))return false;
  q->bpc.points[i].x=x;q->bpc.points[i].y=y;previous=position;
 }
 /* Rev3 supplies MAS controls directly; legacy thresholds remain metadata
  * and require explicitly authored board controls when CNF is enabled. */
 q->cnf.enabled=cnf.enabled;
 if(cnf.mas_valid) {
  q->cnf.mas_valid=1;q->cnf.updated=cnf.enabled;q->cnf.gf_eps=cnf.epsilon;
  q->cnf.gf_radius=cnf.radius;q->cnf.blend_q8=cnf.blend_weight_q8;
 }
 q->cnf.tuning_chroma_threshold=cnf.chroma_threshold;
 q->cnf.tuning_luma_threshold=cnf.luma_threshold;
 q->cnf.tuning_blend_q8=cnf.chroma_blend_q8;
 return profile_valid(p);
}
/* Typed IQ to board profile mapping; no binary offsets in the example. */
static bool native_static_iq(native_state_t *n,fx1_isp_profile_t *p)
{
 isp_gtm_setting_t g; isp_dg_setting_t d; isp_csc_setting_t c;
 isp_demosaic_setting_t m; isp_input_setting_t in; isp_wb_setting_t wb;
#define BLOCK(id) isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_##id)
 if(isp_iq_wb_setting(BLOCK(WB),&wb)!=ISP_OK ||
    isp_iq_gtm_setting(BLOCK(GTM),&g)!=ISP_OK ||
    isp_iq_dg_setting(BLOCK(DG),&d)!=ISP_OK ||
    isp_iq_csc_setting(BLOCK(CSC),&c)!=ISP_OK ||
    isp_iq_demosaic_setting(BLOCK(DEMOSAIC),&m)!=ISP_OK ||
    isp_iq_input_setting(BLOCK(INPUT_FORMATTER),&in)!=ISP_OK)return false;
#undef BLOCK
 if(in.bpp!=10 || in.bayer_pattern!=0 || in.width!=WIDTH || in.height!=HEIGHT ||
    m.width!=WIDTH || m.height!=HEIGHT)return false;
 fx1_isp_iq_payload_t *q=&p->iq;
 q->wb.enabled=wb.enabled;
 memcpy(q->wb.gain_q8,wb.gain_q8,sizeof(wb.gain_q8));
 q->gtm.enabled=g.enabled;q->gtm.manual=g.manual;q->gtm.key_q8=g.key_q8;
 q->gtm.lwhite_q8=g.lwhite_q8;q->gtm.roi_log2=g.roi_log2;
 memcpy(q->gtm.ratio_q8,g.ratio_q8,sizeof(g.ratio_q8));
 q->dg.enabled=d.enabled;q->dg.gain_q8=d.gain_q8;
 q->csc.standard=c.standard;q->csc.full_range=c.full_range;q->csc.look_enabled=c.look_enabled;
 q->csc.contrast_q8=c.contrast_q8;q->csc.brightness=c.brightness;
 memcpy(q->csc.chroma_matrix_q14,c.chroma_matrix_q14,sizeof(c.chroma_matrix_q14));
 q->demosaic.width=m.width;q->demosaic.height=m.height;
 q->demosaic.green_margin=m.green_margin;q->demosaic.rb_margin=m.rb_margin;
 q->input.bpp=in.bpp;q->input.bayer_pattern=in.bayer_pattern;
 q->input.width=in.width;q->input.height=in.height;q->input.stride_bytes=in.stride_bytes;
 q->input.packing=in.packing;q->input.rotation=in.rotation;q->input.flip=in.flip;
 q->input.crop_left=in.crop[0];q->input.crop_right=in.crop[1];
 q->input.crop_top=in.crop[2];q->input.crop_bottom=in.crop[3];
 return profile_valid(p);
}
static void native_service(const native_service_t *s) {if(s && s->service)s->service();}
static void native_site(const native_service_t *s,uint32_t site) {if(s && s->site)s->site(site);}
static uint32_t native_cycles(const native_service_t *s) {return s && s->cycles?s->cycles():0;}
static bool native_frame_iq(native_state_t *n,fx1_isp_profile_t *p,
 const isp_controls_t *controls,const isp_iq_trigger_context_t *triggers,const native_service_t *service)
{
 isp_lsc_setting_t lsc;
 const isp_pipeline_block_view_t *lb=isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_LSC);
 const isp_pipeline_block_view_t *gb=isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_GAMMA);
 isp_status_t status=isp_iq_frame_setting_with_triggers(&n->package.pipeline,controls,n->package.tuning.default_profile_id,triggers,&n->iq);
 native_service(service);if(status!=ISP_OK)return false;
 status=isp_iq_lsc_setting(lb,triggers,&lsc);
 native_service(service);if(status!=ISP_OK)return false;
 status=isp_iq_gamma_setting(gb,triggers,&n->gamma);
 native_service(service);
 if(status!=ISP_OK || 4u*lsc.nx*lsc.ny>FX1_ISP_IQ_LSC_MAX_COEFFICIENTS)return false;
 fx1_isp_iq_payload_t *q=&p->iq;
 q->wb.gain_q8[0]=controls->wb_red_q8;q->wb.gain_q8[1]=256;q->wb.gain_q8[2]=controls->wb_blue_q8;
 q->blc.enabled=n->iq.blc_enable;q->blc.range_scale_enabled=n->iq.blc_range_scale_enable;q->blc.pedestal=n->iq.blc_shared_pedestal;
 memcpy(q->blc.offset,n->iq.blc_offset,sizeof(q->blc.offset));memcpy(q->blc.scale_q16,n->iq.blc_scale_q16,sizeof(q->blc.scale_q16));
 q->ccm.enabled=n->iq.ccm_enable;q->ccm.updated=1;
 memcpy(q->ccm.matrix_q3_9,n->iq.ccm_matrix_q3_9,sizeof(q->ccm.matrix_q3_9));memcpy(q->ccm.offset_q3_9,n->iq.ccm_offset_q3_9,sizeof(q->ccm.offset_q3_9));
 q->lsc.enabled=lsc.enabled;q->lsc.nx=lsc.nx;q->lsc.ny=lsc.ny;q->lsc.strength_q16=lsc.strength_q16;
 if(lsc.enabled)for(unsigned i=0;i<4u*lsc.nx*lsc.ny;++i) {
  if(isp_iq_lsc_coefficient(lb,&lsc,i,&q->lsc.gain_q18[i])!=ISP_OK)return false;
  if((i&127u)==127u)native_service(service);
 }
 q->gamma.enabled=n->gamma.enabled;memcpy(q->gamma.curve,n->gamma.curve,sizeof(q->gamma.curve));
 bool gain_ready=native_gain_iq(n,controls->analog_gain_q8,p);native_service(service);
 return gain_ready;
}
bool native_init(native_state_t *n,fx1_isp_profile_t *p)
{
 memset(n,0,sizeof(*n));isp_bin_view_t s,t;
 if(isp_bin_open(native_sensor,(size_t)(native_sensor_end-native_sensor),&s)!=ISP_OK ||
    isp_bin_open(native_tuning,(size_t)(native_tuning_end-native_tuning),&t)!=ISP_OK ||
    s.kind!=ISP_BIN_SENSORMODULE || t.kind!=ISP_BIN_TUNING ||
    isp_package_decode(&s,&t,&n->package)!=ISP_OK) return false;
 const isp_sensor_mode_t *m=&n->package.sensor_mode;const isp_tuning_t *q=&n->package.tuning;
 if(n->package.sensor_id!=274 || n->package.mode_id || m->width!=WIDTH || m->height!=HEIGHT ||
    m->raw_bits!=10 || m->bayer_pattern!=0 || !m->pixel_clock_hz || !m->line_length_pck ||
    q->version!=5 || q->aec_extended.revision!=6 || !q->aec_extended.valid ||
    q->aec.grid_columns!=16 || q->aec.grid_rows!=16 || q->aec.histogram_bins!=64 ||
    q->awb.grid_columns!=16 || q->awb.grid_rows!=16 ||
    !q->awb.screening_present || !q->awb.temporal_convergence_present ||
    isp_awb_screening_validate(&q->awb)!=ISP_OK) return false;
 n->initial=(isp_controls_t){.exposure_lines=m->limits.min_exposure_lines,
  .analog_gain_q8=m->limits.min_analog_gain_q8,.wb_red_q8=256,.wb_blue_q8=256};
 if(isp_ae_startup_controls(m,q,&n->initial)!=ISP_OK ||
    isp_awb_startup_controls(q,&n->initial)!=ISP_OK) return false;
 n->startup_native_gain=n->initial.analog_gain_q8;
 if(n->initial.exposure_lines<m->limits.min_exposure_lines ||
    n->initial.exposure_lines>m->limits.max_exposure_lines ||
    n->initial.analog_gain_q8<m->limits.min_analog_gain_q8 ||
    n->initial.analog_gain_q8>m->limits.max_analog_gain_q8 ||
    isp_ae_exposure_index_for_controls(m,q,&n->initial,&n->startup_ei)!=ISP_OK) return false;
 p->statistics=(fx1_isp_statistics_config_t){.engines=3u,.context=1,
  .ae_columns=16,.ae_rows=16,.awb_columns=16,.awb_rows=16,
  .ae_clip_min=0,.ae_clip_max=4095,
  .ae_ue=q->awb.ue_threshold_raw12,.ae_oe=q->awb.oe_threshold_raw12,
  .awb_ue=q->awb.ue_threshold_raw12,.awb_oe=q->awb.oe_threshold_raw12,.ae_source=0};
 /* Gain-only blocks need no measured Lux/CCT and can be loaded at startup. */
 isp_iq_trigger_context_t startup={.valid_mask=ISP_IQ_TRIGGER_VALID_GAIN|ISP_IQ_TRIGGER_VALID_CCT,
  .analog_gain_q8=n->initial.analog_gain_q8,.cct_kelvin=q->awb.startup_cct_kelvin};
 if(!native_static_iq(n,p) || !native_frame_iq(n,p,&n->initial,&startup,0))return false;
 n->input_lines=n->initial.exposure_lines;n->input_gain=n->initial.analog_gain_q8;
 n->target=q->aec_extended.startup_enabled?q->aec_extended.startup_luma_target:q->ae_target_luma;
 n->target_q16=n->target*65536u;
 n->proposed=n->initial;n->held=9; /* awaiting same-frame retired statistics */
 n->ready=true;return true;
}
static bool id_ok(const neon_isp_stats_identity_t *i)
{ return i->valid && !i->overflow && i->width==WIDTH && i->height==HEIGHT; }
static bool zone_ok(const neon_isp_aec_zone_t *z,uint32_t population)
{
 return z->count==population && z->sum<=z->count*4095u &&
  z->ue<=population && z->oe<=population && z->ue+z->oe<=population;
}
/* AWB cell-grid edges are floor(k*(dimension/2)/N)*2. Merge entire zones
 * into vertical strips: all 16 rows, one column per strip. 1920/16=120
 * coincides exactly with AEC x edges. AEC y edges (68 lines) differ from
 * AWB (66/68 lines); the full height is the shared boundary. No splitting,
 * percentage-derived counts, or qualified-cell -> scalar count substitution. */
bool native_map(native_state_t *n,const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w,const native_service_t *service)
{
 if(!id_ok(&a->identity) || !id_ok(&w->identity) ||
    a->identity.frame!=w->identity.frame || a->identity.profile!=w->identity.profile ||
    a->identity.context!=w->identity.context || a->identity.context!=1 ||
    a->source!=0 || a->domain!=1 || a->native_depth!=1 ||
    a->columns!=16 || a->rows!=16 || a->zone_width!=120 || a->zone_height!=68 ||
    w->columns!=16 || w->rows!=16 ||
    !zone_ok(&a->global,WIDTH*HEIGHT)) return false;
 uint64_t total=0,sum=0,ue=0,oe=0,hist=0,red=0,green=0,blue=0,cells=0;
 memset(n->rgb,0,sizeof(n->rgb));
 for(unsigned y=0;y<16;++y) {
  if(y==8u)native_service(service);
  for(unsigned x=0;x<16;++x) {
   unsigned i=y*16+x;uint32_t h=HEIGHT-y*68u;if(h>68)h=68;
   const neon_isp_aec_zone_t *z=&a->zones[i];
   if(!zone_ok(z,120u*h))return false;
   n->aec[i]=(isp_aec_zone_stats_t){.bayer_sum=norm(z->sum,(uint32_t)z->count),
    .bayer_count=(uint32_t)z->count,.sample_count=120u*h,
    .underexposed_count=(uint32_t)z->ue,.saturated_count=(uint32_t)z->oe};
   total+=z->count;sum+=z->sum;ue+=z->ue;oe+=z->oe;
   const neon_isp_awb_zone_t *c=&w->zones[i];
   uint32_t cellrows=((y+1u)*(HEIGHT/2u)/16u)-(y*(HEIGHT/2u)/16u);
   if(c->cells>60u*cellrows || c->red>(uint64_t)c->cells*4095u ||
      c->green>(uint64_t)c->cells*4095u || c->blue>(uint64_t)c->cells*4095u) return false;
   isp_awb_zone_stats_t *r=&n->rgb[x];
   r->red_sum+=c->red;r->green_sum+=c->green;r->blue_sum+=c->blue;
   r->red_count+=c->cells;r->green_count+=c->cells;r->blue_count+=c->cells;
   r->sample_count+=(uint32_t)z->count;r->underexposed_count+=(uint32_t)z->ue;r->saturated_count+=(uint32_t)z->oe;
   red+=c->red;green+=c->green;blue+=c->blue;cells+=c->cells;
 }
 }
 for(unsigned i=0;i<64;++i) {
  if(a->histogram[i]>UINT32_MAX)return false;
  n->histogram[i]=(uint32_t)a->histogram[i];hist+=a->histogram[i];
 }
 if(total!=a->global.count || sum!=a->global.sum || ue!=a->global.ue || oe!=a->global.oe ||
    hist!=total || red!=w->global.red || green!=w->global.green || blue!=w->global.blue || cells!=w->global.cells) return false;
 for(unsigned x=0;x<16;++x) {
  isp_awb_zone_stats_t *r=&n->rgb[x];
  r->red_sum=norm(r->red_sum,r->red_count);r->green_sum=norm(r->green_sum,r->green_count);r->blue_sum=norm(r->blue_sum,r->blue_count);
 }
 n->stats=(isp_stats_t){.frame_id=a->identity.frame,.context_id=a->identity.context,
  .valid_mask=ISP_STATS_VALID_AEC_GLOBAL|ISP_STATS_VALID_AEC_ZONES|ISP_STATS_VALID_AEC_HIST|ISP_STATS_VALID_AWB_ZONES,
  .aec_grid_columns=16,.aec_grid_rows=16,.histogram_bins=64,
  .aec_bayer_sum=norm(sum,(uint32_t)total),.aec_bayer_count=(uint32_t)total,.aec_sample_count=(uint32_t)total,
  .aec_underexposed_count=(uint32_t)ue,.aec_saturated_count=(uint32_t)oe,
  .aec_zones=n->aec,.aec_zone_count=256,.aec_histogram=n->histogram,
  .awb_grid_columns=16,.awb_grid_rows=1,.awb_zones=n->rgb,.awb_zone_count=16};
 return true;
}
bool native_process(native_state_t *n,const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w,
 fx1_isp_profile_t *p,const fx1_isp_profile_t *active,const native_service_t *service)
{
 n->source_profile=a->identity.profile;n->stats.frame_id=a->identity.frame;
 memset(&n->debug,0,sizeof(n->debug));n->current_luma=0;
 uint32_t delta=a->identity.frame-n->last_frame;
 if(n->have_frame && (!delta || delta>=0x80000000u || n->frame_sequence>UINT64_MAX-delta)) {n->held=8;return false;}
 native_site(service,DMA_SITE_MAP);native_service(service);
 uint32_t stage=native_cycles(service);
 *p=*active;
 bool mapped=n->ready && native_map(n,a,w,service);
 native_max_us(&n->timing.max_map_us,native_cycles(service)-stage);
 native_service(service);
 if(!mapped){n->held=1;return false;}
 uint64_t sequence=n->have_frame?n->frame_sequence+delta:a->identity.frame;
 n->stats.frame_id=sequence;
 n->source_profile=a->identity.profile;
 if(!n->feedback_valid) {n->held=10;return false;}
 n->proposed=n->feedback; /* owner supplies an ACKed, latency-eligible quantized commit */
 /* AWB convergence starts from the last backend-confirmed ISP WB profile. */
 n->proposed.wb_red_q8=p->iq.wb.gain_q8[0];
 n->proposed.wb_blue_q8=p->iq.wb.gain_q8[2];
 n->input_lines=n->proposed.exposure_lines;n->input_gain=n->proposed.analog_gain_q8;
 memset(&n->debug,0,sizeof(n->debug));++n->calls;
 native_site(service,DMA_SITE_AE);stage=native_cycles(service);
 isp_ae_update_for_mode_stateful(&n->stats,&n->package.sensor_mode,&n->package.tuning,&n->proposed,&n->ae,&n->debug);
 native_max_us(&n->timing.max_ae_us,native_cycles(service)-stage);native_service(service);
 n->current_luma=n->ae.current_luma;
 if(!(n->debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX) || n->ae.final_luma_target_q16_16==0){n->held=2;return false;}
 n->target_q16=n->ae.final_luma_target_q16_16;n->target=(n->target_q16+32768u)>>16;
 n->last_frame=a->identity.frame;n->frame_sequence=sequence;n->have_frame=true;
 ++n->ae_results;++n->awb_calls;
 native_site(service,DMA_SITE_AWB);stage=native_cycles(service);
 isp_awb_update_for_lux_stateful_debug(&n->stats,&n->package.tuning,&n->proposed,n->debug.lux_index_q16_16,&n->awb,&n->debug);
 native_max_us(&n->timing.max_awb_us,native_cycles(service)-stage);native_service(service);
 if(!(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT) || (n->debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL)) {n->held=3;return false;}
 ++n->awb_results;++n->iq_calls;
 /* Native IQ uses the input sensor feedback gain, AEC Lux and measured AWB CCT.
  * Gain-only NR/EE/BPC use the same feedback gain. Legacy CNF keeps explicit MAS controls. */
 isp_iq_trigger_context_t trigger={.valid_mask=ISP_IQ_TRIGGER_VALID_GAIN|ISP_IQ_TRIGGER_VALID_LUX|ISP_IQ_TRIGGER_VALID_CCT,
  .analog_gain_q8=n->input_gain,.lux_index_q16_16=n->debug.lux_index_q16_16,.cct_kelvin=n->debug.cct_kelvin,
  .source_frame_id=n->stats.frame_id,.source_context_id=a->identity.context};
 isp_controls_t iqcontrols=n->proposed;iqcontrols.exposure_lines=n->input_lines;iqcontrols.analog_gain_q8=n->input_gain;
 native_site(service,DMA_SITE_IQ);stage=native_cycles(service);
 bool iq_ready=native_frame_iq(n,p,&iqcontrols,&trigger,service);
 native_max_us(&n->timing.max_iq_us,native_cycles(service)-stage);native_service(service);
 if(!iq_ready) {n->held=4;return false;}
 ++n->iq_results;n->held=0;return true;
}
