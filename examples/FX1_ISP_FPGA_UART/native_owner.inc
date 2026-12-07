/* Single serialized owner. Numerical work may run inside UART service;
 * text records are deferred to the command loop, outside binary payloads. */
#define NATIVE_LOG_CAPACITY 1024u
typedef struct {
 uint32_t frame,profile,input_lines,input_gain,target,luma,lines,gain,lux,valid,cct,held,red,blue;
} native_log_t;
static struct {
 native_state_t algorithm;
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
static bool logging;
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
  if(r==NEON_CAMERA_NO_DATA || r==NEON_CAMERA_BUSY)continue;
  if(r==NEON_CAMERA_CANCELLED) {++native.fast_discard[e];continue;}
  if(r==NEON_CAMERA_INVALID) {++native.invalid;native.have_ae=native.have_awb=false;continue;}
  if(r!=NEON_CAMERA_OK) {fault=0xFA00u+(uint32_t)r;return;}
  if(e==0)native.have_ae=true;else native.have_awb=true;
 }
}
static void native_drain(void) {native_drain_engines(3u);}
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
  .input_lines=n->input_lines,.input_gain=n->input_gain,.target=n->target,.luma=n->current_luma,
  .lines=n->proposed.exposure_lines,.gain=n->proposed.analog_gain_q8,
  .lux=(uint32_t)n->debug.lux_index_q16_16,.valid=n->debug.valid_mask,
  .cct=(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT)?n->debug.cct_kelvin:0,.held=n->held,
  .red=n->proposed.wb_red_q8,.blue=n->proposed.wb_blue_q8};
}
static void native_print_record(const native_log_t *r)
{
 text("ASSUMED/TEST REPEATED_CONTROLS; Lux depends on assumed controls; effective_confirmed=0\r\n");
 log_hex("TEST_STATS_FRAME",r->frame);log_hex("TEST_STATS_PROFILE",r->profile);
 log_hex("TEST_INPUT_LINES",r->input_lines);log_hex("TEST_INPUT_GAIN_Q8",r->input_gain);log_hex("TEST_TARGET",r->target);
 log_hex("AEC_LUMA",r->luma);log_hex("AEC_PROPOSED_LINES",r->lines);log_hex("AEC_PROPOSED_GAIN_Q8",r->gain);
 log_hex("AEC_TEST_LUX_Q16",r->lux);log_hex("NATIVE_DEBUG_VALID",r->valid);log_hex("AWB_MEASURED_CCT",r->cct);
 log_hex("AWB_RED_Q8",r->red);log_hex("AWB_BLUE_Q8",r->blue);log_hex("NATIVE_HELD_REASON",r->held);
}
static void native_emit_log(void)
{
 if(native.log_tail==native.log_head)return;
 /* Consume an owned copy before text() can service/append more results. */
 native_log_t r=native.log[native.log_tail++%NATIVE_LOG_CAPACITY];
 if(logging)native_print_record(&r);
}
static void native_worker(void)
{
 if(!started || returning || fault || native.dumping || work.backend.stopping || !native.have_ae || !native.have_awb)return;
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
 if(!native_frame_after_guard(native.pair[0].data.aec.identity.frame) ||
    (!native.framing_guard_valid && ((retired->stream_errors|last_errors)&0x1fu))) {
  native.algorithm.held=5;++native.invalid;++native.framing_held;return;
 }
 /* One immutable candidate remains pinned through APPLIED or drain. Skip a
  * schedule while pending; no numerical work is replayed to catch up later. */
 if(native.pending) {++native.skipped;return;}
 native.processing=true;
 native.candidate=work.profile;
 bool result=native_process(&native.algorithm,&native.pair[0].data.aec,&native.pair[1].data.awb,&native.candidate);
 if(result && fx1_isp_iq_valid(&native.candidate) && fx1_isp_iq_geometry(&native.candidate,&work.config)) {
  neon_isp_session_transaction_t tx={.profile={&native.candidate,sizeof(native.candidate),++native.next_id},.mode=NEON_ISP_APPLY_NEXT};
  neon_camera_result_t r=ops->apply(&work.backend,&tx);
  if(r==NEON_CAMERA_OK || r==NEON_CAMERA_PENDING) {
   native.pending=true;native.pending_id=tx.profile.id;++native.queued;
  } else if(r==NEON_CAMERA_BUSY) {++native.skipped;native.algorithm.held=6;}
  else {fault=0xFB00u+(uint32_t)r;}
 } else if(result) {native.algorithm.held=7;++native.invalid;}
 if(logging) {
  if(native.log_head-native.log_tail<NATIVE_LOG_CAPACITY)native.log[native.log_head++%NATIVE_LOG_CAPACITY]=native_log_snapshot();
  else ++native.log_dropped;
 }
 native.processing=false;
}
static void native_status(void)
{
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
 native_log_t r=native_log_snapshot();native_print_record(&r);
}
