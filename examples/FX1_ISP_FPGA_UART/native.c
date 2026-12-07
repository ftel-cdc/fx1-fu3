#include <string.h>
#include <limits.h>
#include "native.h"
#include "image_layout.h"
extern const unsigned char native_sensor[],native_sensor_end[],native_tuning[],native_tuning_end[];
/* AEC RAW12 sum -> native 8-bit equivalent, same convention as receiver adapter. */
static uint64_t norm(uint64_t sum,uint32_t count)
{ uint64_t n=sum>>4,limit=(uint64_t)count*255u;return n>limit?limit:n; }
bool native_init(native_state_t *n,fx1_isp_profile_t *p)
{
 memset(n,0,sizeof(*n));isp_bin_view_t s,t;
 if(isp_bin_open(native_sensor,(size_t)(native_sensor_end-native_sensor),&s)!=ISP_OK ||
    isp_bin_open(native_tuning,(size_t)(native_tuning_end-native_tuning),&t)!=ISP_OK ||
    s.kind!=ISP_BIN_SENSORMODULE || t.kind!=ISP_BIN_TUNING ||
    isp_package_decode(&s,&t,&n->package)!=ISP_OK) return false;
 bool awb_revision_ok=false;
 for(unsigned i=0;i<t.count;++i) if(t.sections[i].type==0x101u && t.sections[i].size>=2) {
  const uint8_t *b=t.data+t.sections[i].offset;awb_revision_ok=b[0]==8 && b[1]==0;
 }
 if(!awb_revision_ok)return false;
 isp_sensor_mode_t *m=&n->package.sensor_mode;isp_tuning_t *q=&n->package.tuning;
 if(n->package.sensor_id!=274 || n->package.mode_id || m->width!=WIDTH || m->height!=HEIGHT ||
    m->raw_bits!=10 || m->bayer_pattern!=0 || !m->pixel_clock_hz || !m->line_length_pck ||
    q->version!=5 || q->aec_extended.revision!=6 || !q->aec_extended.valid ||
    q->aec.grid_columns!=16 || q->aec.grid_rows!=16 || q->aec.histogram_bins!=64 ||
    q->awb.grid_columns!=16 || q->awb.grid_rows!=16 ||
    !q->awb.screening_present || q->awb.ue_threshold_raw12!=96 || q->awb.oe_threshold_raw12!=3744 ||
    isp_awb_screening_validate(&q->awb)!=ISP_OK) return false;
 /* Explicit TEST tuning overlay, package bytes remain unchanged. Constant
  * target curve and disabled histogram target adjustment guarantee target=50
  * on every call; preserve convergence history, knees, timing and metering. */
 q->ae_target_luma=50;q->aec_extended.startup_enabled=1;
 q->aec_extended.start_exposure_index_q16_16=200*65536;
 q->aec_extended.startup_luma_target=50;q->aec_extended.histogram_enabled=0;
 for(unsigned i=0;i<q->aec_extended.lux_target_region_count;++i)
  q->aec_extended.lux_target_regions[i].luma_target=50;
 n->initial=(isp_controls_t){.exposure_lines=m->limits.min_exposure_lines,
  .analog_gain_q8=m->limits.min_analog_gain_q8,.wb_red_q8=256,.wb_blue_q8=256};
 if(isp_ae_startup_controls(m,q,&n->initial)!=ISP_OK ||
    isp_awb_startup_controls(q,&n->initial)!=ISP_OK) return false;
 n->startup_native_gain=n->initial.analog_gain_q8;
 /* Keep native shutter conversion, explicitly report any 1x inconsistency. */
 n->initial.analog_gain_q8=256;
 if(256<m->limits.min_analog_gain_q8 || 256>m->limits.max_analog_gain_q8 ||
    isp_ae_exposure_index_for_controls(m,q,&n->initial,&n->startup_ei)!=ISP_OK) return false;
 p->statistics=(fx1_isp_statistics_config_t){.engines=p->statistics.engines|3u,.context=1,
  .ae_columns=16,.ae_rows=16,.awb_columns=16,.awb_rows=16,
  .ae_clip_min=0,.ae_clip_max=4095,.ae_ue=96,.ae_oe=3744,
  .awb_ue=96,.awb_oe=3744,.ae_source=0};
 n->input_lines=n->initial.exposure_lines;n->input_gain=256;n->target=50;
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
bool native_map(native_state_t *n,const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w)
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
 for(unsigned y=0;y<16;++y) for(unsigned x=0;x<16;++x) {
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
bool native_process(native_state_t *n,const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w,fx1_isp_profile_t *p)
{
 n->source_profile=a->identity.profile;n->stats.frame_id=a->identity.frame;
 memset(&n->debug,0,sizeof(n->debug));n->current_luma=0;
 uint32_t delta=a->identity.frame-n->last_frame;
 if(n->have_frame && (!delta || delta>=0x80000000u || n->frame_sequence>UINT64_MAX-delta)) {n->held=8;return false;}
 if(!n->ready || !native_map(n,a,w)){n->held=1;return false;}
 uint64_t sequence=n->have_frame?n->frame_sequence+delta:a->identity.frame;
 n->stats.frame_id=sequence;
 n->source_profile=a->identity.profile;
 n->proposed=n->initial; /* sensor proposals NEVER feed the next AEC call */
 /* AWB convergence starts from the last backend-confirmed ISP WB profile. */
 n->proposed.wb_red_q8=p->iq.wb.gain_q8[0];
 n->proposed.wb_blue_q8=p->iq.wb.gain_q8[2];
 n->input_lines=n->proposed.exposure_lines;n->input_gain=n->proposed.analog_gain_q8;n->target=50;
 memset(&n->debug,0,sizeof(n->debug));++n->calls;
 isp_ae_update_for_mode_stateful(&n->stats,&n->package.sensor_mode,&n->package.tuning,&n->proposed,&n->ae,&n->debug);
 n->current_luma=n->ae.current_luma;
 if(!(n->debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX) || n->ae.final_luma_target_q16_16!=50u*65536u){n->held=2;return false;}
 n->last_frame=a->identity.frame;n->frame_sequence=sequence;n->have_frame=true;
 ++n->ae_results;++n->awb_calls;
 isp_awb_update_for_lux_stateful_debug(&n->stats,&n->package.tuning,&n->proposed,n->debug.lux_index_q16_16,&n->awb,&n->debug);
 if(!(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT) || (n->debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL)) {n->held=3;return false;}
 ++n->awb_results;++n->iq_calls;
 /* Native IQ uses ASSUMED input gain, AEC test Lux and measured AWB CCT.
  * All blocks other than native BLC/WB/CCM/LSC/Gamma retain csrw values. */
 isp_iq_trigger_context_t trigger={.valid_mask=ISP_IQ_TRIGGER_VALID_GAIN|ISP_IQ_TRIGGER_VALID_LUX|ISP_IQ_TRIGGER_VALID_CCT,
  .analog_gain_q8=256,.lux_index_q16_16=n->debug.lux_index_q16_16,.cct_kelvin=n->debug.cct_kelvin,
  .source_frame_id=n->stats.frame_id,.source_context_id=a->identity.context};
 isp_controls_t iqcontrols=n->proposed;iqcontrols.exposure_lines=n->initial.exposure_lines;iqcontrols.analog_gain_q8=256;
 isp_lsc_setting_t lsc;
 const isp_pipeline_block_view_t *lb=isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_LSC);
 const isp_pipeline_block_view_t *gb=isp_pipeline_block_find(&n->package.pipeline,ISP_PIPELINE_GAMMA);
 if(isp_iq_frame_setting_with_triggers(&n->package.pipeline,&iqcontrols,n->package.tuning.default_profile_id,&trigger,&n->iq)!=ISP_OK ||
    isp_iq_lsc_setting(lb,&trigger,&lsc)!=ISP_OK || isp_iq_gamma_setting(gb,&trigger,&n->gamma)!=ISP_OK ||
    4u*lsc.nx*lsc.ny>FX1_ISP_IQ_LSC_MAX_COEFFICIENTS) {n->held=4;return false;}
 fx1_isp_iq_payload_t *q=&p->iq;
 q->wb.gain_q8[0]=n->proposed.wb_red_q8;q->wb.gain_q8[1]=256;q->wb.gain_q8[2]=n->proposed.wb_blue_q8;
 q->blc.enabled=n->iq.blc_enable;q->blc.range_scale_enabled=n->iq.blc_range_scale_enable;q->blc.pedestal=n->iq.blc_shared_pedestal;
 memcpy(q->blc.offset,n->iq.blc_offset,sizeof(q->blc.offset));memcpy(q->blc.scale_q16,n->iq.blc_scale_q16,sizeof(q->blc.scale_q16));
 q->ccm.enabled=n->iq.ccm_enable;q->ccm.updated=1;
 memcpy(q->ccm.matrix_q3_9,n->iq.ccm_matrix_q3_9,sizeof(q->ccm.matrix_q3_9));memcpy(q->ccm.offset_q3_9,n->iq.ccm_offset_q3_9,sizeof(q->ccm.offset_q3_9));
 q->lsc.enabled=lsc.enabled;q->lsc.nx=lsc.nx;q->lsc.ny=lsc.ny;q->lsc.strength_q16=lsc.strength_q16;
 for(unsigned i=0;i<4u*lsc.nx*lsc.ny;++i) if(isp_iq_lsc_coefficient(lb,&lsc,i,&q->lsc.gain_q18[i])!=ISP_OK){n->held=4;return false;}
 q->gamma.enabled=n->gamma.enabled;memcpy(q->gamma.curve,n->gamma.curve,sizeof(q->gamma.curve));
 ++n->iq_results;n->held=0;return true;
}
