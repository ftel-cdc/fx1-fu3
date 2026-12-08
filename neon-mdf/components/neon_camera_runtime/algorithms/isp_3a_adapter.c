#include "neon_camera_3a.h"
#include "isp/neon_isp_geometry.h"
#include <string.h>

size_t neon_isp_3a_workspace_size(void) { return sizeof(neon_isp_3a_workspace_t); }
size_t neon_isp_3a_workspace_alignment(void) { return _Alignof(neon_isp_3a_workspace_t); }

/* Public schema CFA: RGGB, BGGR, GRBG, GBRG. Receiver IFMT uses
 * RGGB, GRBG, GBRG, BGGR. Never pass either enum through unchanged. */
static bool receiver_cfa(uint32_t native, uint32_t *receiver)
{
    switch(native) {
    case 0: *receiver=0; return true;
    case 1: *receiver=3; return true;
    case 2: *receiver=1; return true;
    case 3: *receiver=2; return true;
    default: return false;
    }
}
neon_isp_3a_status_t neon_isp_package_open(isp_package_t *p,const neon_isp_3a_config_t *c,
    const void *sensor,size_t sn,const void *tuning,size_t tn)
{
    if(!p || !c || !sensor || !tuning || !sn || !tn ||
       c->abi_version!=NEON_ISP_3A_ABI_VERSION || (c->flags&~NEON_ISP_3A_REPLAY)) return NEON_ISP_3A_E_PARAM;
    isp_bin_view_t s,t;
    if(isp_bin_open(sensor,sn,&s)!=ISP_OK || isp_bin_open(tuning,tn,&t)!=ISP_OK ||
       s.kind!=ISP_BIN_SENSORMODULE || t.kind!=ISP_BIN_TUNING ||
       isp_package_decode(&s,&t,p)!=ISP_OK) return NEON_ISP_3A_E_BINARY;
    uint32_t cfa,w,h;
    const isp_sensor_mode_t *m=&p->sensor_mode;
    if(p->sensor_id!=274u || p->mode_id!=0u || p->module.autofocus ||
       !ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(p->tuning.version) ||
       p->pipeline.count!=ISP_PIPELINE_BLOCK_MAX || !receiver_cfa(m->bayer_pattern,&cfa)) return NEON_ISP_3A_E_MODE;
    neon_isp_session_config_t geometry={.source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,
        .width=m->width,.height=m->height,.bayer_pattern=(uint8_t)cfa};
    if(neon_isp_active_geometry(&geometry,&w,&h)!=NEON_CAMERA_OK ||
       w!=m->width || h!=m->height || w!=c->width || h!=c->height ||
       m->raw_bits!=10u || m->raw_bits!=c->raw_bits || cfa!=0u || cfa!=c->bayer_pattern ||
       m->csi_lanes!=4u || m->csi_virtual_channels!=1u ||
       !m->limits.min_exposure_lines || m->limits.min_exposure_lines>m->limits.max_exposure_lines ||
       !m->limits.min_analog_gain_q8 || m->limits.min_analog_gain_q8>m->limits.max_analog_gain_q8 ||
       !p->tuning.aec.grid_columns || p->tuning.aec.grid_columns>32u ||
       !p->tuning.aec.grid_rows || p->tuning.aec.grid_rows>24u || p->tuning.aec.histogram_bins!=64u ||
       !p->tuning.awb.grid_columns || p->tuning.awb.grid_columns>64u ||
       !p->tuning.awb.grid_rows || p->tuning.awb.grid_rows>32u) return NEON_ISP_3A_E_MODE;
    /* Decoder checks CRC, bounds, IDs and byte-for-byte module binding. Fixed
     * block schema/ranges and all dynamic leaves are checked by IQ before READY. */
    for(unsigned id=1;id<=ISP_PIPELINE_BLOCK_MAX;++id)
        if(!isp_pipeline_block_find(&p->pipeline,(isp_pipeline_block_id_t)id)) return NEON_ISP_3A_E_BINARY;
    return NEON_ISP_3A_OK;
}
neon_isp_3a_status_t neon_isp_3a_init(neon_isp_3a_adapter_t *a,void *memory,size_t bytes,
    const neon_isp_3a_config_t *c,const void *sensor,size_t sn,const void *tuning,size_t tn,
    uint64_t generation,uint32_t epoch)
{
    if(!a || a->initialized || !memory || !generation || bytes<neon_isp_3a_workspace_size() ||
       (uintptr_t)memory%neon_isp_3a_workspace_alignment()) return NEON_ISP_3A_E_PARAM;
    neon_isp_3a_workspace_t *w=memory;
    memset(w,0,sizeof(*w));
    neon_isp_3a_status_t status=neon_isp_package_open(&w->package,c,sensor,sn,tuning,tn);
    if(status!=NEON_ISP_3A_OK) return status;
    const isp_sensor_mode_t *m=&w->package.sensor_mode;
    const isp_tuning_t *t=&w->package.tuning;
    isp_controls_t initial={.exposure_lines=m->limits.min_exposure_lines,
        .analog_gain_q8=m->limits.min_analog_gain_q8,.wb_red_q8=256,.wb_blue_q8=256};
    if(isp_ae_startup_controls(m,t,&initial)!=ISP_OK || isp_awb_startup_controls(t,&initial)!=ISP_OK)
        return NEON_ISP_3A_E_BINARY;
    *a=(neon_isp_3a_adapter_t){.workspace=memory,.workspace_bytes=bytes,.config=*c,
        .sensor_bin=sensor,.sensor_bytes=sn,.tuning_bin=tuning,.tuning_bytes=tn,
        .generation=generation,.recovery_epoch=epoch,.initialized=true,
        .info={.sensor_width=m->width,.sensor_height=m->height,.sensor_raw_bits=m->raw_bits,
            .sensor_bayer_pattern=c->bayer_pattern,.aec_columns=t->aec.grid_columns,.aec_rows=t->aec.grid_rows,
            .awb_columns=t->awb.grid_columns,.awb_rows=t->awb.grid_rows,
            .awb_ue_raw12=t->awb.ue_threshold_raw12,.awb_oe_raw12=t->awb.oe_threshold_raw12,
            .initial={initial.exposure_lines,initial.analog_gain_q8,initial.wb_red_q8,initial.wb_blue_q8}}};
    return NEON_ISP_3A_OK;
}
void neon_isp_3a_reset(neon_isp_3a_adapter_t *a)
{
    if(!a) return;
    if(a->initialized) memset(a->workspace,0,sizeof(neon_isp_3a_workspace_t));
    memset(a,0,sizeof(*a));
}
/* Hardware sum is normalized RAW12. Convert the complete sum, never each
 * sample or RAW input pixels. Count remains the accepted scalar denominator. */
static bool raw12_sum(uint64_t sum,uint64_t count)
{ return count<=UINT32_MAX && sum<=count*4095u; }
static uint64_t normalized_sum(uint64_t sum,uint32_t count)
{ uint64_t value=sum>>4,limit=(uint64_t)count*255u;return value>limit?limit:value; }
static bool counts(const neon_isp_aec_zone_t *z,uint32_t population)
{
    return raw12_sum(z->sum,z->count) && z->count<=population &&
        z->ue<=population && z->oe<=population && z->ue+z->oe<=population;
}
neon_camera_result_t neon_isp_3a_process(neon_isp_3a_adapter_t *a,
    const neon_camera_stats_snapshot_t *s,const neon_isp_3a_controls_t *effective,bool effective_valid,
    neon_isp_3a_result_t *out,neon_isp_3a_status_t *library_status)
{
    if(library_status) *library_status=NEON_ISP_3A_E_STATE;
    if(!a || !a->initialized || !s || !effective || !out || !library_status) return NEON_CAMERA_INVALID;
    if(!effective_valid) return NEON_CAMERA_NO_DATA;
    if(s->key.generation!=a->generation || s->key.recovery_epoch!=a->recovery_epoch ||
       (a->have_frame && (!((uint32_t)(s->key.frame-a->last_frame)) ||
        (uint32_t)(s->key.frame-a->last_frame)>=UINT32_C(0x80000000)))) return NEON_CAMERA_STALE;
    neon_camera_result_t valid=neon_camera_stats_validate(s,NEON_CAMERA_STATS_AEC|NEON_CAMERA_STATS_AWB);
    if(valid!=NEON_CAMERA_OK) return valid;
    neon_isp_3a_workspace_t *w=a->workspace;
    const isp_sensor_limits_t *limits=&w->package.sensor_mode.limits;
    const neon_isp_aec_snapshot_t *ae=&s->aec;
    const neon_isp_awb_snapshot_t *awb=&s->awb;
    uint32_t width=a->config.width,height=a->config.height,population=width*height;
    if(effective->exposure_lines<limits->min_exposure_lines || effective->exposure_lines>limits->max_exposure_lines ||
       effective->analog_gain_q8<limits->min_analog_gain_q8 || effective->analog_gain_q8>limits->max_analog_gain_q8 ||
       effective->wb_red_q8<w->package.tuning.awb.min_gain_q8 || effective->wb_red_q8>w->package.tuning.awb.max_gain_q8 ||
       effective->wb_blue_q8<w->package.tuning.awb.min_gain_q8 || effective->wb_blue_q8>w->package.tuning.awb.max_gain_q8)
        return NEON_CAMERA_INVALID;
    if(ae->identity.width!=width || ae->identity.height!=height || ae->source!=0u || ae->domain!=1u || ae->native_depth!=1u ||
       ae->columns!=a->info.aec_columns || ae->rows!=a->info.aec_rows ||
       awb->columns!=a->info.awb_columns || awb->rows!=a->info.awb_rows ||
       !ae->zone_width || !ae->zone_height || ae->zone_width>width || ae->zone_height>height ||
       (ae->columns-1u)*ae->zone_width>=width || ae->columns*ae->zone_width<width ||
       (ae->rows-1u)*ae->zone_height>=height || ae->rows*ae->zone_height<height) return NEON_CAMERA_UNSUPPORTED;
    if(!counts(&ae->global,population) || !ae->global.count) return NEON_CAMERA_INVALID;
    uint64_t zone_count=0,zone_sum=0,hist_count=0;
    for(unsigned i=0;i<ae->columns*ae->rows;++i) {
        uint32_t x=i%ae->columns*ae->zone_width,y=i/ae->columns*ae->zone_height;
        uint32_t zw=width-x,zh=height-y;
        if(zw>ae->zone_width) zw=ae->zone_width;
        if(zh>ae->zone_height) zh=ae->zone_height;
        const neon_isp_aec_zone_t *z=&ae->zones[i];
        if(!counts(z,zw*zh)) return NEON_CAMERA_INVALID;
        w->aec[i]=(isp_aec_zone_stats_t){.bayer_sum=normalized_sum(z->sum,(uint32_t)z->count),.bayer_count=(uint32_t)z->count,
            .sample_count=zw*zh,.underexposed_count=(uint32_t)z->ue,.saturated_count=(uint32_t)z->oe};
        zone_count+=z->count;zone_sum+=z->sum;
    }
    for(unsigned i=0;i<64;++i) {
        if(ae->histogram[i]>UINT32_MAX) return NEON_CAMERA_INVALID;
        w->histogram[i]=(uint32_t)ae->histogram[i];hist_count+=ae->histogram[i];
    }
    if(zone_count!=ae->global.count || zone_sum!=ae->global.sum || hist_count!=ae->global.count)
        return NEON_CAMERA_INVALID;
    /* MAS exposes qualified AWB cells only. No same-frame scalar populations:
     * deliberately omit AWB valid bits/ROIs and hold WB/CCT, even if screening
     * is disabled. Never reconstruct UE/OE from cells or seed measured CCT. */
    uint32_t delta=s->key.frame-a->last_frame;
    if(a->have_frame && a->native_frame_sequence>UINT64_MAX-delta) return NEON_CAMERA_INVALID;
    uint64_t sequence=a->have_frame?a->native_frame_sequence+delta:s->key.frame;
    isp_stats_t stats={.frame_id=sequence,.context_id=ae->identity.context,
        .valid_mask=ISP_STATS_VALID_AEC_GLOBAL|ISP_STATS_VALID_AEC_ZONES|ISP_STATS_VALID_AEC_HIST,
        .aec_grid_columns=(uint8_t)ae->columns,.aec_grid_rows=(uint8_t)ae->rows,.histogram_bins=64,
        .aec_bayer_sum=normalized_sum(ae->global.sum,(uint32_t)ae->global.count),.aec_bayer_count=(uint32_t)ae->global.count,
        .aec_sample_count=population,.aec_underexposed_count=(uint32_t)ae->global.ue,
        .aec_saturated_count=(uint32_t)ae->global.oe,.aec_histogram=w->histogram,
        .aec_zones=w->aec,.aec_zone_count=ae->columns*ae->rows};
    isp_controls_t controls={.exposure_lines=effective->exposure_lines,.analog_gain_q8=effective->analog_gain_q8,
        .wb_red_q8=effective->wb_red_q8,.wb_blue_q8=effective->wb_blue_q8};
    /* All rejecting checks precede temporal APIs. Successful measurement is the
     * commit point: later IQ rejection/stale completion does not replay it.
     * New generation/epoch/run reinitializes both histories on worker entry. */
    uint32_t luma;
    if(isp_ae_measure_current_luma(&stats,&w->package.tuning,&luma)!=ISP_OK) {
        *library_status=NEON_ISP_3A_E_STATS;return NEON_CAMERA_NO_DATA;
    }
    isp_3a_debug_result_t debug={0};
    isp_ae_update_for_mode_stateful(&stats,&w->package.sensor_mode,&w->package.tuning,&controls,&w->ae,&debug);
    isp_awb_update_for_lux_stateful_debug(&stats,&w->package.tuning,&controls,
        (debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX)?debug.lux_index_q16_16:0,&w->awb,&debug);
    neon_isp_3a_result_t result={.frame_id=s->key.frame,.context_id=ae->identity.context,
        .current_luma=w->ae.current_luma,.flags=NEON_ISP_3A_RESULT_AWB_HELD,
        .proposed={controls.exposure_lines,controls.analog_gain_q8,effective->wb_red_q8,effective->wb_blue_q8}};
    if(a->config.flags&NEON_ISP_3A_REPLAY) result.flags|=NEON_ISP_3A_RESULT_REPLAY;
    if(debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX) {
        result.flags|=NEON_ISP_3A_RESULT_LUX_VALID;result.lux_index_q16_16=debug.lux_index_q16_16;
    }
    a->last_frame=s->key.frame;a->have_frame=true;a->native_frame_sequence=sequence;
    *out=result;*library_status=NEON_ISP_3A_OK;return NEON_CAMERA_OK;
}

