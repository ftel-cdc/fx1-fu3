/* Exercise the real owner selection/pinning code with a fake serialized backend. */
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include "isp/neon_isp_session.h"
static struct { fx1_isp_profile_t profile;neon_isp_session_config_t config;neon_isp_stats_sample_t stats;fx1_isp_backend_t backend; } work;
static bool started=true,returning;
static uint32_t fault,last_errors;
static const neon_isp_session_backend_t *ops;
static void text(const char *s) {(void)s;}
static void log_hex(const char *s,uint32_t v) {(void)s;(void)v;}
#include "native_owner.inc"
static bool available[2];
static uint32_t submissions;
static const void *pinned;
static neon_camera_result_t read_fake(void *b,unsigned e,neon_isp_stats_sample_t *s)
{
 (void)b;assert(e<2);if(!available[e])return NEON_CAMERA_NO_DATA;
 available[e]=false;if(e==0)s->data.aec=a;else s->data.awb=w;return NEON_CAMERA_OK;
}
static unsigned full_reads[2],quick_drops[2];
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *b,unsigned e,
 neon_isp_stats_sample_t *s,fx1_isp_stats_select_fn select,void *user)
{
 assert(e<2);if(!available[e])return NEON_CAMERA_NO_DATA;
 const neon_isp_stats_identity_t *id=e?&w.identity:&a.identity;
 if(!select(user,e,id->frame,id->profile,id->context)) {
  available[e]=false;++quick_drops[e];return NEON_CAMERA_CANCELLED;
 }
 ++full_reads[e];return read_fake(b,e,s);
}
static neon_camera_result_t apply_fake(void *b,const neon_isp_session_transaction_t *t)
{
 (void)b;assert(t->mode==NEON_ISP_APPLY_NEXT);
 assert_gain_mapping(&native.algorithm,256,t->profile.data);
 ++submissions;pinned=t->profile.data;return NEON_CAMERA_PENDING;
}
static void publish(uint32_t frame)
{
 a.identity.frame=w.identity.frame=frame;available[0]=available[1]=true;native_drain();
}
static void retire(uint32_t frame,uint32_t profile,uint32_t errors)
{
 neon_isp_session_observation_t o={.output_count=1};
 o.outputs[0].identity=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,.ingress_frame=frame,.profile_id=profile,.stream_errors=errors};
 native_observe(&o);
}
int main(void)
{
 const neon_isp_session_backend_t fake={.read_stats=read_fake,.apply=apply_fake};ops=&fake;
 fpga_profile(&work.profile);assert(native_init(&native.algorithm,&work.profile));
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,.source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,.bayer_pattern=0,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.stats_capture_mask=7};
 native.next_id=1;logging=true;sample();publish(100);assert(!native.have_ae);
 publish(108);assert(native.have_ae && !native.algorithm.calls); /* drain never computes */
 native_worker();assert(!native.algorithm.calls); /* no retirement proof */
 retire(108,2,0);native_worker();assert(!native.algorithm.calls); /* wrong profile */
 retire(108,1,0);native_worker();assert(native.algorithm.calls==1 && submissions==1 && native.pending);
 assert(native.log_head==1 && native.log_tail==0);
 native_emit_log();assert(native.log_tail==1);
 assert(pinned==&native.candidate && native.queued==1 && native.applied==0);
 static fx1_isp_profile_t saved;saved=native.candidate;
 publish(116);retire(116,1,0);native_worker();
 assert(native.algorithm.calls==1 && submissions==1 && !memcmp(&saved,&native.candidate,sizeof(saved)));
 neon_isp_session_observation_t o={.flags=NEON_ISP_OBS_APPLY_ARMED};native_observe(&o);
 assert(native.armed==1 && native.pending && !native.applied);
 o.flags=NEON_ISP_OBS_APPLIED;o.applied_id=native.pending_id+1;native_observe(&o);assert(native.pending && !native.applied);
 o.applied_id=native.pending_id;o.applied_frame=117;native_observe(&o);assert(!native.pending && native.applied==1);
 publish(124);retire(124,1,4);native_framing_event(4,125);last_errors=4;native_worker();assert(native.algorithm.calls==1 && native.algorithm.held==5);
 assert(!native_frame_after_guard(125) && !native_frame_after_guard(129));
 publish(132);retire(132,1,4);fault=7;native_worker();assert(native.algorithm.calls==1);fault=0;
 native_worker();assert(native.algorithm.calls==2 && submissions==2);
 native.processing=true;publish(140);assert(native.algorithm.calls==2 && !native.have_ae);native.processing=false;
 assert(quick_drops[0]>0 && quick_drops[1]>0);
 native_status();
 assert(native.log_head==2 && native.log_tail==1);
 native.log_head=native.log_tail+NATIVE_LOG_CAPACITY;
 o.applied_id=native.pending_id;native_observe(&o);
 publish(148);retire(148,1,0);native_worker();assert(native.log_dropped==1);
 unsigned ae_before=full_reads[0],awb_before=full_reads[1];
 native_dump_begin();
 for(unsigned f=149;f<190;++f)publish(f);
 assert(full_reads[0]==ae_before && full_reads[1]==awb_before && !native.have_ae);
 native_dump_end();
 o.applied_id=native.pending_id;native_observe(&o);
 publish(196);retire(196,1,4);native_worker();assert(native.algorithm.calls>=4);
 /* Seven ordinary frames must not fetch payload. The next eighth fetches
  * exactly one same-frame/profile pair, not AWB for every intervening frame. */
 o.applied_id=native.pending_id;native_observe(&o);
 ae_before=full_reads[0];awb_before=full_reads[1];
 for(unsigned f=197;f<204;++f)publish(f);
 assert(full_reads[0]==ae_before && full_reads[1]==awb_before);
 publish(204);assert(full_reads[0]==ae_before+1 && full_reads[1]==awb_before+1);
 native_framing_event(4,205);assert(!native_frame_after_guard(209) && native_frame_after_guard(210));
 native_framing_event(4,210);assert(!native_frame_after_guard(214));
 native_framing_event(4,UINT32_MAX-2u);assert(!native_frame_after_guard(1) && native_frame_after_guard(2));
 native.framing_guard_valid=false;last_errors=0x20; /* DROP alone is not framing */
 unsigned calls_before=native.algorithm.calls;
 publish(212);retire(212,1,0);native_worker();assert(native.algorithm.calls==calls_before+1);
 /* Invalid interpolation must never arm or publish a partially mapped profile. */
 o.applied_id=native.pending_id;native_observe(&o);
 isp_pipeline_block_view_t *nr=mutable_block(&native.algorithm,ISP_PIPELINE_NOISE_2D);
 isp_pipeline_block_view_t saved_block=*nr;nr->size=0;
 unsigned submitted_before=submissions;
 publish(220);retire(220,1,0);native_worker();
 assert(submissions==submitted_before && !native.pending && native.algorithm.held==4);
 *nr=saved_block;
 publish(228);retire(228,1,0);native_worker();
 assert(submissions==submitted_before+1 && native.pending);
 puts("PASS owner: stats drain only, retired same-frame/profile gate, framing/fatal holds, immutable pending payload, armed vs confirmed applied, no catch-up");
 return 0;
}
