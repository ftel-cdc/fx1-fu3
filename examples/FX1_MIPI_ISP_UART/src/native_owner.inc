#include "run_history.h"
/* Single serialized owner. Numerical work runs only in the main loop;
 * text records are deferred to the command loop, outside binary payloads. */
#define NATIVE_LOG_CAPACITY 1024u
typedef struct {
 uint32_t frame,profile,input_lines,input_gain,target,target_q16,luma,lines,gain,lux,valid,cct,held,red,blue;
 uint32_t hw,shr,pgc,dgain,status,release_status,applied_lines,applied_gain,eligible,commit_valid,uncertain,retry,attempted;
} native_log_t;
static struct {
 native_state_t algorithm;
 sensor_state_t sensor;
 uint32_t sensor_request_lines,sensor_request_gain;
 native_log_t latest;
 bool have_latest,sensor_attempted;
 neon_isp_stats_sample_t pair[2]; /* caller-owned, selected payloads only */
 fx1_isp_profile_t candidate;
 neon_isp_frame_identity_t retired[16];
 uint32_t retired_head, anchor, selected, skipped, invalid, pair_miss;
 uint32_t fast_discard[3],selected_frame,selected_profile,selected_context;
 uint32_t framing_fence,framing_observations,framing_held;
 bool framing_guard_valid,dumping;
 uint32_t queued, armed, applied, pending_id, next_id, applied_id, applied_frame;
 native_log_t log[NATIVE_LOG_CAPACITY];
 uint32_t log_head,log_tail,log_dropped;
 bool have_anchor, have_ae, have_awb, processing, pending;
} native __attribute__((section(".workspace")));

/* No per-frame framing-error metadata exists. A fresh observed error excludes
 * every frame through NEXT_FRAME+4 (all possible in-flight contexts plus a quiet
 * guard). Later candidates may resume only if no new sticky event was observed.
 * This is conservative event-window quarantine, not sensor/capture metadata. */
static void native_framing_event(uint32_t errors,uint32_t next_frame)
{
 if(!(errors&0x1fu))return; /* DROP is flow control, not framing. */
 native.framing_fence=next_frame+NEON_ISP_SESSION_SLOTS;
 native.framing_guard_valid=true;native.algorithm.held=5;++native.framing_observations;
 native.have_ae=native.have_awb=false;
}
static bool native_frame_after_guard(uint32_t frame)
{
 if(!native.framing_guard_valid)return true;
 uint32_t d=frame-native.framing_fence;
 return d && d<0x80000000u;
}
static bool native_accept_stats(void *user,unsigned engine,uint32_t frame,uint32_t profile,uint32_t context)
{
 (void)user;
 if(engine==2)return !native.dumping;
 if(engine==0) {
  bool due=native_due(frame,&native.anchor,&native.have_anchor);
  if(!due)return false;
  if(native.dumping || native.processing || native.pending || fault || !native_frame_after_guard(frame)) {
   ++native.skipped;return false;
  }
  ++native.selected;if(native.have_ae)++native.pair_miss;
  native.have_ae=native.have_awb=false;
  native.selected_frame=frame;native.selected_profile=profile;native.selected_context=context;
  return true;
 }
 return !native.dumping && !native.processing && !native.pending && !fault && native.have_ae &&
  frame==native.selected_frame && profile==native.selected_profile && context==native.selected_context;
}
static void native_drain_engines(unsigned mask)
{
 /* Two hardware banks, bounded work. Rejected leases only read identity.
  * Accepted payload is read directly into retained pair RAM; no full struct copy. */
 for(unsigned round=0;round<2;++round)for(unsigned e=0;e<2;++e) {
  if(!(mask&(1u<<e)))continue;
  neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,e,&native.pair[e],native_accept_stats,0);
  bool failed=false;
  if(r==NEON_CAMERA_CANCELLED)++native.fast_discard[e];
  else if(r==NEON_CAMERA_INVALID) {++native.invalid;native.have_ae=native.have_awb=false;}
  else if(r==NEON_CAMERA_OK) {if(e==0)native.have_ae=true;else native.have_awb=true;}
  else if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY) {
   if(!fault)fault=0xFA00u+(uint32_t)r;
   failed=true;
  }
  /* Bookkeeping precedes poll so a fresh framing event can invalidate this pair. */
  dma_service();
  if(failed)return;
 }
}
static void native_drain_body(void)
{
 if(!started || returning)return;
 if(capture_meta.collecting) {capture_drain();capture_match();return;}
 if(work.config.stats_capture_mask&4u) {
  neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,2,&work.stats,native_accept_stats,0);
  if(r==NEON_CAMERA_CANCELLED) {++native.fast_discard[2];r=NEON_CAMERA_NO_DATA;}
  if(r==NEON_CAMERA_OK)++af_reads;
  else if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY)record_fault(0xF100u+(uint32_t)r);
  dma_service();
 }
 native_drain_engines(3u);
}
static void native_drain(void)
{
 dma_gap_tag=DMA_SITE_DRAIN;uint32_t start=cycles();
 native_drain_body();native_max_us(&dma_metrics.max_drain_us,cycles()-start);
}
static void native_dump_begin(void)
{ native.dumping=true;native.have_ae=native.have_awb=false; }
static void native_dump_end(void)
{ native.dumping=false; }
static void native_observe(const neon_isp_session_observation_t *o)
{
 if((o->flags&NEON_ISP_OBS_APPLY_ARMED) && native.pending)++native.armed;
 if(o->flags&NEON_ISP_OBS_APPLIED) {
  native.applied_id=o->applied_id;native.applied_frame=o->applied_frame;
  if(native.pending && o->applied_id==native.pending_id) {++native.applied;work.profile=native.candidate;native.pending=false;}
 }
 for(unsigned i=0;i<o->output_count;++i)
  native.retired[native.retired_head++%16u]=o->outputs[i].identity;
}
static native_log_t native_log_snapshot(void)
{
 const native_state_t *n=&native.algorithm;
 return (native_log_t){.frame=(uint32_t)n->stats.frame_id,.profile=n->source_profile,
  .input_lines=n->input_lines,.input_gain=n->input_gain,.target=n->target,.target_q16=n->target_q16,.luma=n->current_luma,
  .lines=n->proposed.exposure_lines,.gain=n->proposed.analog_gain_q8,
  .lux=(uint32_t)n->debug.lux_index_q16_16,.valid=n->debug.valid_mask,
  .cct=(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT)?n->debug.cct_kelvin:0,.held=n->held,
  .red=n->proposed.wb_red_q8,.blue=n->proposed.wb_blue_q8,
  .hw=native.sensor.requested.exp_lines_hw,.shr=native.sensor.requested.shr,.pgc=native.sensor.requested.pgc,.dgain=native.sensor.requested.digital_code,
  .attempted=native.sensor_attempted,.status=native.sensor_attempted?native.sensor.status:SENSOR_NOT_ATTEMPTED,.release_status=native.sensor.release_status,
  .applied_lines=native.sensor.committed.exposure_lines,.applied_gain=native.sensor.committed.analog_gain_q8,
  .eligible=native.sensor.eligible_frame,.commit_valid=native.sensor.have_commit,.uncertain=native.sensor.uncertain};
}
static void native_print_record(const native_log_t *r)
{
 text("SENSOR_FEEDBACK=IIC_ACKED_DELAY_MODEL; effective_confirmed=0 (no sensor readback)\r\n");
 log_hex("STATS_FRAME",r->frame);log_hex("STATS_PROFILE",r->profile);
 log_hex("AEC_INPUT_LINES",r->input_lines);log_hex("AEC_INPUT_GAIN_Q8",r->input_gain);log_hex("AEC_TARGET",r->target);log_hex("AEC_TARGET_Q16",r->target_q16);
 log_hex("AEC_LUMA",r->luma);log_hex("AEC_PROPOSED_LINES",r->lines);log_hex("AEC_PROPOSED_GAIN_Q8",r->gain);
 log_hex("AEC_LUX_Q16",r->lux);log_hex("NATIVE_DEBUG_VALID",r->valid);log_hex("AWB_MEASURED_CCT",r->cct);
 log_hex("AWB_RED_Q8",r->red);log_hex("AWB_BLUE_Q8",r->blue);log_hex("NATIVE_HELD_REASON",r->held);
 log_hex("SENSOR_EXP_LINES_HW",r->hw);log_hex("SENSOR_SHR",r->shr);log_hex("SENSOR_PGC",r->pgc);log_hex("SENSOR_DGAIN",r->dgain);
 log_hex("SENSOR_WRITE_STATUS",r->status);text("SENSOR_WRITE_STATUS_NAME=");text(sensor_status_name((sensor_result_t)r->status));text("\r\n");
 log_hex("SENSOR_WRITE_ATTEMPTED",r->attempted);log_hex("SENSOR_RELEASE_STATUS",r->release_status);log_hex("SENSOR_APPLIED_LINES",r->applied_lines);
 log_hex("SENSOR_APPLIED_GAIN_Q8",r->applied_gain);log_hex("SENSOR_ELIGIBLE_FRAME",r->eligible);
 log_hex("SENSOR_COMMIT_VALID",r->commit_valid);log_hex("SENSOR_UNCERTAIN",r->uncertain);log_hex("SENSOR_RETRY",r->retry);
}
static void native_record(bool retry)
{
 native.latest=native_log_snapshot();native.latest.retry=retry;native.have_latest=true;
 if(retry) {native.latest.frame=native.pair[0].data.aec.identity.frame;native.latest.profile=native.pair[0].data.aec.identity.profile;}
 if(native.log_head-native.log_tail<NATIVE_LOG_CAPACITY)native.log[native.log_head++%NATIVE_LOG_CAPACITY]=native.latest;
 else ++native.log_dropped;
}
static sensor_result_t native_sensor_apply(uint32_t lines,uint32_t gain)
{
 dma_gap_tag=DMA_SITE_SENSOR;dma_service();
 if(fault || returning || work.backend.stopping ||
    (native.algorithm.have_frame && !native_frame_after_guard(native.pair[0].data.aec.identity.frame)))return SENSOR_ERR_BUSY;
 uint32_t start=cycles();
 sensor_result_t r=sensor_apply(&native.sensor,lines,gain);
 native_max_us(&native.algorithm.timing.max_sensor_us,cycles()-start);
 return r;
}
static bool native_sensor_boot(const sensor_io_t *io)
{
 const isp_sensor_mode_t *m=&native.algorithm.package.sensor_mode;
 if(!sensor_configure(&native.sensor,io,m->line_length_pck,m->pixel_clock_hz))return false;
 native.sensor_request_lines=native.algorithm.initial.exposure_lines;
 native.sensor_request_gain=native.algorithm.initial.analog_gain_q8;
 native.processing=true;native.sensor_attempted=true;
 native.algorithm.feedback_valid=false;
 (void)native_sensor_apply(native.sensor_request_lines,native.sensor_request_gain);
 native_record(false);native.processing=false;
 return true; /* IIC failures remain visible/retryable, never fabricate feedback. */
}
static void native_emit_log(void)
{
 if(native.log_tail==native.log_head)return;
 /* Consume an owned copy before text() can service/append more results. */
 native_log_t r=native.log[native.log_tail++%NATIVE_LOG_CAPACITY];
 if(logging)native_print_record(&r);
}
static void native_save_run(bool success,uint32_t profile_id)
{
 if(!success || run_history.count>=RUN_HISTORY_CAPACITY)return;
 native_log_t r=native_log_snapshot();
 const neon_isp_awb_zone_t *wb=&native.pair[1].data.awb.global;
 run_record_t record={
  .stats_frame=r.frame,.stats_profile=r.profile,.profile_id=profile_id,
  .aec_lux_q16=r.lux,.aec_target=r.target,.aec_target_q16=r.target_q16,.aec_luma=r.luma,
  .aec_input_lines=r.input_lines,.aec_input_gain_q8=r.input_gain,
  .aec_proposed_lines=r.lines,.aec_proposed_gain_q8=r.gain,
  .sensor_applied_lines=r.applied_lines,.sensor_applied_gain_q8=r.applied_gain,
  .sensor_shr=native.sensor.committed.shr,.sensor_pgc=native.sensor.committed.pgc,
  .sensor_dgain=native.sensor.committed.digital_code,.sensor_write_status=r.status,
  .awb_measured_cct=r.cct,.awb_red_q8=r.red,.awb_blue_q8=r.blue,
  .wb_r_over_g_q16=run_ratio(wb->red,wb->green),.wb_b_over_g_q16=run_ratio(wb->blue,wb->green)};
 run_history_append(&record);
}
static void native_worker(void)
{
 if(!started || returning || fault || !native.sensor.configured || native.processing || native.dumping || work.backend.stopping || !native.have_ae || !native.have_awb)return;
 if(native.pair[0].data.aec.identity.frame!=native.pair[1].data.awb.identity.frame || native.pair[0].data.aec.identity.profile!=native.pair[1].data.awb.identity.profile) {
  if((uint32_t)(native.pair[1].data.awb.identity.frame-native.pair[0].data.aec.identity.frame)<0x80000000u) {
   native.have_ae=false;++native.pair_miss;
  }
  return;
 }
 const neon_isp_frame_identity_t *retired=0;
 for(unsigned i=0;i<16;++i) {
  const neon_isp_frame_identity_t *id=&native.retired[i];
  if((id->valid&(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE))==(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE) &&
     id->ingress_frame==native.pair[0].data.aec.identity.frame && id->profile_id==native.pair[0].data.aec.identity.profile)retired=id;
 }
 if(!retired)return; /* Algorithm requires independently retired same-frame evidence. */
 native.have_ae=false;
 native.sensor_attempted=false;
 if(!native_frame_after_guard(native.pair[0].data.aec.identity.frame) ||
    (!native.framing_guard_valid && ((retired->stream_errors|last_errors)&0x1fu))) {
  native.algorithm.held=5;++native.invalid;++native.framing_held;return;
 }
 /* One immutable candidate remains pinned through APPLIED or drain. Skip a
  * schedule while pending; no numerical work is replayed to catch up later. */
 if(native.pending) {++native.skipped;return;}
 native.processing=true;
 sensor_controls_t feedback;
 if(!sensor_feedback(&native.sensor,native.pair[0].data.aec.identity.frame,&feedback)) {
  native.algorithm.held=10;
  if(!native.sensor.have_commit || native.sensor.uncertain) {
   /* Partial writes may have latched mixed values: repair the whole group
    * before another AEC call, without treating the old commit as effective. */
   native.sensor_attempted=true;native.algorithm.feedback_valid=false;
   (void)native_sensor_apply(native.sensor_request_lines,native.sensor_request_gain);
   native_record(true);
  }
  native.processing=false;return;
 }
 native.algorithm.feedback=native.algorithm.initial;
 native.algorithm.feedback.exposure_lines=feedback.exposure_lines;
 native.algorithm.feedback.analog_gain_q8=feedback.analog_gain_q8;
 native.algorithm.feedback_valid=true;
 uint32_t ae_before=native.algorithm.ae_results,awb_before=native.algorithm.awb_results;
 const native_service_t service={.service=dma_service,.cycles=cycles,.site=dma_site};
 bool result=native_process(&native.algorithm,&native.pair[0].data.aec,&native.pair[1].data.awb,
  &native.candidate,&work.profile,&service);
 dma_service();
 /* DMA callbacks can observe a new framing event while numerical work runs.
  * Pair/candidate RAM remains pinned; reject it before any sensor/profile apply. */
 if(fault || returning || work.backend.stopping ||
    !native_frame_after_guard(native.pair[0].data.aec.identity.frame)) {
  native.algorithm.held=5;++native.invalid;++native.framing_held;
  native_record(false);native.processing=false;return;
 }
 /* AEC completes before AWB/IQ. A missing CCT must not prevent exposure
  * recovery; only this call's successful AEC may supply a new request. */
 bool ae_updated=native.algorithm.ae_results!=ae_before;
 bool history_success=ae_updated && native.algorithm.awb_results!=awb_before;
 uint32_t history_profile_id=0;
 sensor_result_t written=SENSOR_NOT_ATTEMPTED;
 if(ae_updated) {
  native.sensor_request_lines=native.algorithm.proposed.exposure_lines;
  native.sensor_request_gain=native.algorithm.proposed.analog_gain_q8;
  native.sensor_attempted=true;native.algorithm.feedback_valid=false;
  written=native_sensor_apply(native.sensor_request_lines,native.sensor_request_gain);
  if(written!=SENSOR_OK && written!=SENSOR_SKIPPED_UNCHANGED) {
   if(result)native.algorithm.held=11;
   native_save_run(history_success,0);native_record(false);native.processing=false;return;
  }
 }
 if(result && ae_updated && (written==SENSOR_OK || written==SENSOR_SKIPPED_UNCHANGED)) {
  dma_gap_tag=DMA_SITE_APPLY;uint32_t apply_start=cycles();
  bool valid=fx1_isp_iq_valid(&native.candidate) && fx1_isp_iq_geometry(&native.candidate,&work.config);
  uint32_t apply_cycles=cycles()-apply_start;
  if(valid) {
   dma_service();
   if(fault || work.backend.stopping || returning || !native_frame_after_guard(native.pair[0].data.aec.identity.frame)) {
    native_max_us(&dma_metrics.max_apply_us,apply_cycles);
    native.algorithm.held=7;native_save_run(history_success,0);native_record(false);native.processing=false;return;
   }
   neon_isp_session_transaction_t tx={.profile={&native.candidate,sizeof(native.candidate),++native.next_id},.mode=NEON_ISP_APPLY_NEXT};
   apply_start=cycles();
   neon_camera_result_t r=ops->apply(&work.backend,&tx);
   apply_cycles+=cycles()-apply_start;
   if(r==NEON_CAMERA_OK || r==NEON_CAMERA_PENDING) {
    native.pending=true;native.pending_id=tx.profile.id;++native.queued;history_profile_id=tx.profile.id;
   } else if(r==NEON_CAMERA_BUSY) {++native.skipped;native.algorithm.held=6;}
   else {if(!fault)fault=0xFB00u+(uint32_t)r;}
  } else {native.algorithm.held=7;++native.invalid;}
  native_max_us(&dma_metrics.max_apply_us,apply_cycles);
  dma_service();
 } else if(result) {native.algorithm.held=7;++native.invalid;}
 native_save_run(history_success,history_profile_id);
 native_record(false);
 native.processing=false;
}
static void native_status(void)
{
 native_log_t latest=native.have_latest?native.latest:native_log_snapshot();
 log_hex("STATS_AEC_FAST_DISCARD",native.fast_discard[0]);
 log_hex("STATS_AWB_FAST_DISCARD",native.fast_discard[1]);log_hex("STATS_AF_FAST_DISCARD",native.fast_discard[2]);
 log_hex("FRAMING_ERROR_OBSERVATIONS",native.framing_observations);
 log_hex("FRAMING_GUARD_THROUGH",native.framing_fence);log_hex("FRAMING_GUARD_HELD",native.framing_held);
 log_hex("NATIVE_SELECTED",native.selected);log_hex("NATIVE_SKIPPED",native.skipped);
 log_hex("NATIVE_PAIR_MISS",native.pair_miss);log_hex("NATIVE_INVALID",native.invalid);
 log_hex("AEC_CALLS",native.algorithm.calls);log_hex("AEC_RESULTS",native.algorithm.ae_results);
 log_hex("AWB_CALLS",native.algorithm.awb_calls);log_hex("AWB_RESULTS",native.algorithm.awb_results);
 log_hex("IQ_CALLS",native.algorithm.iq_calls);log_hex("IQ_RESULTS",native.algorithm.iq_results);
 log_hex("PROFILE_QUEUED",native.queued);log_hex("PROFILE_ARMED",native.armed);log_hex("PROFILE_APPLIED",native.applied);
 log_hex("PROFILE_CONFIRMED_ID",native.applied_id);log_hex("PROFILE_CONFIRMED_FRAME",native.applied_frame);
 log_hex("NATIVE_LOG_DROPPED",native.log_dropped);
 log_hex("SENSOR_WRITES_OK",native.sensor.writes_ok);log_hex("SENSOR_WRITES_SKIPPED",native.sensor.writes_skipped);
 log_hex("SENSOR_WRITES_ERR",native.sensor.writes_err);log_hex("SENSOR_LAST_SR",native.sensor.last_sr);log_hex("SENSOR_LAST_ISR",native.sensor.last_isr);
 native_print_record(&latest);
}

/* Same-frame capture measurement on a private convergence-state copy. This
 * never writes I2C, queues a profile, or advances the live 3A worker. */
static native_state_t capture_algorithm __attribute__((section(".workspace")));
static bool native_measure_capture(const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w,native_log_t *r)
{
 sensor_controls_t feedback;
 if(!sensor_feedback(&native.sensor,a->identity.frame,&feedback))return false;
 native_state_t *n=&capture_algorithm;
 /* Uncached DDR: bound each copy interval so DMA keeps returning slots.
  * Live numerical state is pinned by native.dumping throughout capture. */
 for(size_t offset=0;offset<sizeof(*n);offset+=16384u) {
  size_t bytes=sizeof(*n)-offset;if(bytes>16384u)bytes=16384u;
  memcpy((unsigned char *)n+offset,(const unsigned char *)&native.algorithm+offset,bytes);
  dma_service();
 }
 const native_service_t service={.service=dma_service};
 bool mapped=native_map(n,a,w,&service);dma_service();
 if(!mapped)return false;
 n->proposed=n->initial;
 n->proposed.exposure_lines=feedback.exposure_lines;n->proposed.analog_gain_q8=feedback.analog_gain_q8;
 n->proposed.wb_red_q8=work.profile.iq.wb.gain_q8[0];n->proposed.wb_blue_q8=work.profile.iq.wb.gain_q8[2];
 memset(&n->debug,0,sizeof(n->debug));
 dma_service();
 isp_ae_update_for_mode_stateful(&n->stats,&n->package.sensor_mode,&n->package.tuning,&n->proposed,&n->ae,&n->debug);
 dma_service();
 if(!(n->debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX) || !n->ae.final_luma_target_q16_16)return false;
 isp_awb_update_for_lux_stateful_debug(&n->stats,&n->package.tuning,&n->proposed,n->debug.lux_index_q16_16,&n->awb,&n->debug);
 dma_service();
 *r=(native_log_t){.frame=a->identity.frame,.profile=a->identity.profile,
  .red=n->proposed.wb_red_q8,.blue=n->proposed.wb_blue_q8,
  .cct=(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT) && !(n->debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL)?n->debug.cct_kelvin:0,
  .luma=n->ae.current_luma,.target_q16=n->ae.final_luma_target_q16_16,
  .target=(n->ae.final_luma_target_q16_16+32768u)>>16,.lux=(uint32_t)n->debug.lux_index_q16_16,
  .applied_lines=feedback.exposure_lines,.applied_gain=feedback.analog_gain_q8,
  .shr=feedback.shr,.pgc=feedback.pgc,.dgain=feedback.digital_code,.status=native.sensor.status};
 return true;
}
