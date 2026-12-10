/* Exercise the real owner selection/pinning code with a fake serialized backend. */
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include "isp/neon_isp_session.h"
static struct { fx1_isp_profile_t profile;neon_isp_session_config_t config;neon_isp_stats_sample_t stats;fx1_isp_backend_t backend; } work;
static bool started=true,returning;
static uint32_t fault,last_errors;
static const neon_isp_session_backend_t *ops;
static unsigned text_calls;
static bool emit_example;
static void text(const char *s) {++text_calls;if(emit_example)fputs(s,stdout);}
static void log_hex(const char *s,uint32_t v) {++text_calls;if(emit_example)printf("%s=0x%08x\r\n",s,v);}
#include "native_owner.inc"
#include "sensor_mock.h"
static sensor_mock_t sensor_bus;
static void reentrant_service(void *u) {(void)u;assert(native.processing);native_worker();}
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
 assert_gain_mapping(&native.algorithm,native.algorithm.input_gain,t->profile.data);
 ++submissions;pinned=t->profile.data;return NEON_CAMERA_PENDING;
}
static void publish(uint32_t frame)
{
 sensor_bus.frame=frame+1u;
 a.identity.frame=w.identity.frame=frame;available[0]=available[1]=true;native_drain();
}
static void retire(uint32_t frame,uint32_t profile,uint32_t errors)
{
 neon_isp_session_observation_t o={.output_count=1};
 o.outputs[0].identity=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,.ingress_frame=frame,.profile_id=profile,.stream_errors=errors};
 native_observe(&o);
}
static void deadlock_fixture(uint32_t raw_luma)
{
 memset(&native,0,sizeof(native));memset(&work,0,sizeof(work));memset(&run_history,0,sizeof(run_history));
 fault=last_errors=0;returning=false;started=true;logging=false;submissions=0;
 available[0]=available[1]=false;
 fpga_profile(&work.profile);assert(native_init(&native.algorithm,&work.profile));
 work.backend.ch1_only=true; /* Native diagnostic build retires NV12 on CH1. */
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,
  .y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.stats_capture_mask=3};
 sensor_mock_init(&sensor_bus);sensor_bus.hook=reentrant_service;
 sensor_io_t io=sensor_mock_io(&sensor_bus);assert(native_sensor_boot(&io));
 native.log_head=native.log_tail=0;native.next_id=1;
 sample();a.global.sum=(uint64_t)WIDTH*HEIGHT*raw_luma;
 for(unsigned z=0;z<256;++z)a.zones[z].sum=a.zones[z].count*raw_luma;
 memset(a.histogram,0,sizeof(a.histogram));a.histogram[raw_luma>>6]=WIDTH*HEIGHT;
 memset(w.zones,0,sizeof(w.zones));memset(&w.global,0,sizeof(w.global));
 publish(100);assert(!native.have_ae); /* cadence anchor */
}
static void assert_sensor_group(unsigned first)
{
 const sensor_controls_t *c=&native.sensor.requested;
 const uint16_t regs[]={0x302d,0x300c,0x300d,0x300a,0x300b,0x3012,0x302d};
 const uint8_t values[]={1,(uint8_t)c->shr,(uint8_t)(c->shr>>8),
  (uint8_t)c->pgc,(uint8_t)(c->pgc>>8),(uint8_t)c->digital_code,0};
 assert(sensor_bus.transactions==first+7);
 for(unsigned i=0;i<7;++i) {
  assert(sensor_bus.regs[first+i]==regs[i] && sensor_bus.values[first+i]==values[i]);
  unsigned j=4*(first+i);
  assert(sensor_bus.fifo[j]==0x134 && sensor_bus.fifo[j+1]==(regs[i]>>8) &&
   sensor_bus.fifo[j+2]==(regs[i]&255) && sensor_bus.fifo[j+3]==(0x200u|values[i]));
 }
}
static void deadlock_tests(void)
{
 unsigned output_before=text_calls;uint32_t targets[2];
 /* Real AEC on dark and bright frames, with zero qualified AWB cells. */
 for(unsigned bright=0;bright<2;++bright) {
  deadlock_fixture(bright?3800:80);
  unsigned first=sensor_bus.transactions;
  publish(108);retire(108,1,0);native_worker();
  assert(native.algorithm.ae_results==1 && native.algorithm.held==3);
  targets[bright]=native.latest.target_q16;
  assert(targets[bright]==native.algorithm.ae.final_luma_target_q16_16);
  assert(native.latest.target==(targets[bright]+32768u)>>16);
  assert(!submissions && !native.pending && !native.processing);
  assert_sensor_group(first);
  sensor_controls_t expected;
  assert(sensor_quantize(&native.sensor,native.algorithm.proposed.exposure_lines,
   native.algorithm.proposed.analog_gain_q8,&expected));
  assert(!memcmp(&expected,&native.sensor.committed,sizeof(expected)));
  assert(native.sensor.eligible_frame==111 && native.log_head==1);
  assert(native.latest.held==3 && native.latest.attempted && native.latest.status==SENSOR_OK);
  assert(native.latest.applied_lines==expected.exposure_lines && native.latest.applied_gain==expected.analog_gain_q8);
  assert(native.latest.eligible==111 && native.latest.commit_valid && !native.latest.uncertain);
  publish(116);retire(116,1,0);native_worker();
  assert(native.algorithm.ae_results==2 && native.algorithm.held==3 && !submissions);
  assert(native.algorithm.input_lines==expected.exposure_lines && native.algorithm.input_gain==expected.analog_gain_q8);
 }
 assert(targets[0]!=targets[1]); /* Dynamic targets survive the AWB hold path. */
 /* Both a mapping rejection and an AEC target failure must not reuse a
  * previous successful proposal or its attempted flag/cumulative count. */
 for(unsigned target=0;target<2;++target) {
  deadlock_fixture(80);
  publish(108);retire(108,1,0);native_worker();
  assert(native.algorithm.ae_results==1 && native.sensor_attempted);
  if(target) {
   isp_tuning_t *q=&native.algorithm.package.tuning;
   q->ae_target_luma=0; /* Invalid tuning makes AEC produce no valid result. */
  } else a.global.sum++; /* inconsistent zone/global sums */
  unsigned words=sensor_bus.words;
  publish(116);retire(116,1,0);native_worker();
  assert(native.algorithm.held==(target?2u:1u) && native.algorithm.ae_results==1);
  assert(sensor_bus.words==words && !submissions && !native.sensor_attempted);
  assert(!native.latest.attempted && native.latest.status==SENSOR_NOT_ATTEMPTED);
 }
 /* AWB hold and IIC failure coexist: retain held=3, repair the complete
  * group without new AEC, then feed the repaired commit after the delay. */
 for(unsigned timeout=0;timeout<2;++timeout) {
  deadlock_fixture(80);
  sensor_controls_t old=native.sensor.committed;
  sensor_bus.fail_at=sensor_bus.transactions+3;sensor_bus.failure=timeout?0:2;
  publish(108);retire(108,1,0);native_worker();
  assert(native.algorithm.held==3 && native.algorithm.ae_results==1);
  assert(!submissions && !native.pending && native.sensor.uncertain);
  assert(!memcmp(&old,&native.sensor.committed,sizeof(old)));
  assert(native.latest.held==3 && native.latest.attempted && native.latest.uncertain);
  assert(native.latest.status==(timeout?SENSOR_ERR_TIMEOUT:SENSOR_ERR_NACK));
  unsigned first=sensor_bus.transactions;
  publish(116);retire(116,1,0);native_worker();
  assert_sensor_group(first);
  assert(native.algorithm.ae_results==1 && !submissions && !native.sensor.uncertain);
  assert(native.latest.retry && native.latest.attempted && native.latest.status==SENSOR_OK);
  assert(native.sensor.eligible_frame==119);
  sensor_controls_t repaired=native.sensor.committed;
  publish(124);retire(124,1,0);native_worker();
  assert(native.algorithm.ae_results==2 && native.algorithm.held==3 && !submissions);
  assert(native.algorithm.input_lines==repaired.exposure_lines && native.algorithm.input_gain==repaired.analog_gain_q8);
 }
 assert(text_calls==output_before); /* log off never emits UART text */
 puts("PASS AEC/AWB deadlock: dark/bright AWB hold still writes REGHOLD/SHR/PGC; failed AEC never writes; AWB hold + NACK/timeout repairs and feeds delayed controls");
}
int main(int argc,char **argv)
{
 (void)argv;
 const neon_isp_session_backend_t fake={.read_stats=read_fake,.apply=apply_fake};ops=&fake;
 fpga_profile(&work.profile);assert(native_init(&native.algorithm,&work.profile));
 work.backend.ch1_only=true; /* Native diagnostic build retires NV12 on CH1. */
 sensor_mock_init(&sensor_bus);sensor_bus.hook=reentrant_service;
 sensor_io_t sensor_io=sensor_mock_io(&sensor_bus);assert(native_sensor_boot(&sensor_io));
 assert(native.sensor.status==SENSOR_OK && native.sensor.writes_ok==1 && !native.algorithm.feedback_valid);
 assert(run_history.count==0);
 native.log_head=native.log_tail=0;
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,.source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,.bayer_pattern=0,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.stats_capture_mask=3};
 /* Capture computes exact-frame AEC/WB without advancing the live worker,
  * without I2C, and with eligibility / identity rejection. */
 sample();a.identity.frame=w.identity.frame=100;
 native_log_t measured;
 static native_state_t before;before=native.algorithm;
 unsigned writes=sensor_bus.transactions;
 native_dump_begin();
 assert(native_measure_capture(&a,&w,&measured));
 assert(measured.frame==100 && measured.profile==a.identity.profile && run_history.count==0);
 assert(measured.applied_lines==native.sensor.committed.exposure_lines);
 assert(measured.applied_gain==native.sensor.committed.analog_gain_q8);
 assert(measured.target_q16 && measured.luma && measured.cct);
 assert(!memcmp(&before,&native.algorithm,sizeof(before)) && sensor_bus.transactions==writes);
 ++w.identity.frame;assert(!native_measure_capture(&a,&w,&measured));--w.identity.frame;
 a.identity.frame=w.identity.frame=native.sensor.eligible_frame-1u;
 assert(!native_measure_capture(&a,&w,&measured));
 native_dump_end();
 native.next_id=1;logging=true;sample();publish(100);assert(!native.have_ae);
 publish(108);assert(native.have_ae && !native.algorithm.calls); /* drain never computes */
 native_worker();assert(!native.algorithm.calls); /* no retirement proof */
 retire(108,2,0);native_worker();assert(!native.algorithm.calls); /* wrong profile */
 retire(108,1,0);native_worker();assert(native.algorithm.calls==1 && submissions==1 && native.pending);
 assert(native.log_head==1 && native.log_tail==0);
 assert(run_history.count==1 && run_history.records[0].index==1);
 assert(run_history.records[0].stats_frame==108 && run_history.records[0].stats_profile==1);
 assert(run_history.records[0].profile_id==native.pending_id);
 assert(run_history.records[0].sensor_applied_lines==native.sensor.committed.exposure_lines);
 assert(run_history.records[0].sensor_shr==native.sensor.committed.shr);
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
 assert(native.latest.attempted && (native.latest.status==SENSOR_OK || native.latest.status==SENSOR_SKIPPED_UNCHANGED));
 *nr=saved_block;
 publish(228);retire(228,1,0);native_worker();
 assert(submissions==submitted_before+1 && native.pending);
 /* Delay gate uses NEXT_FRAME at write completion, not old stats identity. */
 o.applied_id=native.pending_id;native_observe(&o);
 native.processing=true;sensor_bus.frame=237;
 assert(sensor_apply(&native.sensor,600,512)==SENSOR_OK);native.processing=false;
 assert(native.sensor.eligible_frame==239);
 unsigned aec_before=native.algorithm.calls,words_before=sensor_bus.words,output_before=text_calls;
 publish(236);retire(236,1,0);native_worker();
 assert(native.algorithm.calls==aec_before && sensor_bus.words==words_before && native.algorithm.held==10);
 publish(244);retire(244,1,0);native_worker();
 assert(native.algorithm.input_lines==600 || native.algorithm.input_lines==598);
 assert(native.algorithm.input_gain==512 && native.algorithm.calls==aec_before+1 && text_calls==output_before);
 assert(native.latest.target_q16==native.algorithm.ae.final_luma_target_q16_16);
 assert(native.latest.target==(native.latest.target_q16+32768u)>>16);
 assert(native.latest.input_gain==512 && native.latest.shr==native.sensor.requested.shr && native.latest.pgc==native.sensor.requested.pgc);
 sensor_controls_t previous=native.sensor.committed;
 words_before=sensor_bus.words;native_dump_begin();publish(252);retire(252,1,0);native_worker();
 assert(sensor_bus.words==words_before);native_dump_end();
 o.applied_id=native.pending_id;native_observe(&o);
 /* Dark frame forces a new request. Failed group leaves the old commit and
  * produces an owned log even with log off; the next cycle repairs it. */
 sample();a.global.sum=(uint64_t)WIDTH*HEIGHT*80u;
 for(unsigned z=0;z<256;++z)a.zones[z].sum=a.zones[z].count*80u;
 memset(a.histogram,0,sizeof(a.histogram));a.histogram[1]=WIDTH*HEIGHT;
 sensor_bus.fail_at=sensor_bus.transactions+3;sensor_bus.failure=2;logging=false;
 publish(260);retire(260,1,0);native_worker();
 assert(native.sensor.status==SENSOR_ERR_NACK && native.sensor.uncertain && !native.pending);
 assert(!memcmp(&previous,&native.sensor.committed,sizeof(previous)) && native.latest.status==SENSOR_ERR_NACK);
 assert(native.latest.applied_lines==previous.exposure_lines && native.latest.applied_gain==previous.analog_gain_q8);
 assert(native.latest.hw==native.sensor.requested.exp_lines_hw && native.latest.uncertain);
 aec_before=native.algorithm.calls;unsigned before_retry=submissions;
 publish(268);retire(268,1,0);native_worker();
 assert(native.sensor.status==SENSOR_OK && !native.sensor.uncertain && native.latest.retry);
 assert(native.algorithm.calls==aec_before && submissions==before_retry);
 sensor_controls_t retried=native.sensor.committed;
 publish(276);retire(276,1,0);native_worker();
 assert(native.algorithm.input_lines==retried.exposure_lines && native.algorithm.input_gain==retried.analog_gain_q8);
 assert(native.algorithm.calls==aec_before+1 && submissions==before_retry+1);
 output_before=text_calls;native_emit_log();assert(text_calls==output_before);
 assert(native.sensor.writes_err==1 && native.sensor.writes_ok>=3);
 if(argc>1) {emit_example=true;native_log_t example=native.latest;native_print_record(&example);emit_example=false;}
 /* Owner records must expose total applied gain and the selected DGAIN. */
 assert(IMX274_TIMING_MODE==0);
 native.processing=true;
 for(unsigned code=0;code<3;++code) {
  unsigned first=sensor_bus.transactions;
  assert(sensor_apply(&native.sensor,1026,4096u<<code)==SENSOR_OK);
  assert_sensor_group(first);
  native_log_t record=native_log_snapshot();
  assert(record.dgain==code && record.applied_gain==(4096u<<code));
  sensor_controls_t feedback;
  assert(sensor_feedback(&native.sensor,native.sensor.eligible_frame,&feedback));
  assert(feedback.digital_code==code && feedback.analog_gain_q8==record.applied_gain);
 }
 native.processing=false;
 deadlock_tests();
 puts("PASS closed-loop owner: ACKed quantized controls feed next AEC/IQ, completion+2 frame gate, no reentrant AEC or dump writes, error log/hold release/retry and feedback recovery");
 puts("PASS owner: stats drain only, retired same-frame/profile gate, framing/fatal holds, immutable pending payload, armed vs confirmed applied, no catch-up");
 return 0;
}
