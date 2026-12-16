/* Exercise the actual owner with a register fixture, including archive copies. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#define MIPI_PORT_H
#define CPU_HZ 100000000u
#define MIPI_KEEP_RESIDENT 0
static uint32_t ticks,step=100u,regs[0x9000/4],ch2_stuck,free_written,polls,stats_reads,printed;
static bool snapping,missing_stats,inject_framing,measure_drain,measure_apply;
static uint32_t poll_delay,apply_calls;
static bool check_stats_service,stats_awaiting_dma,bad_awb_payload;
static unsigned checked_reads,checked_services;
static int stats_result;
void (*uart_service)(void);
static uint32_t cycles(void) {ticks+=step;return ticks;}
static void barrier(void) {}
static uint32_t reg_read(uint32_t off) {assert(off<sizeof(regs));return regs[off/4];}
static void reg_write(uint32_t off,uint32_t v);
static int uart_get(void) {return -1;}
void uart_put(uint8_t c) {(void)c;++printed;}
void text(const char *s) {printed+=(unsigned)strlen(s);}
void dec(uint32_t v) {(void)v;++printed;}
void hex(uint32_t v) {(void)v;++printed;}
void log_hex(const char *s,uint32_t v) {(void)v;text(s);}
#include "native.h"
static bool watch_measure,measure_active,check_archives;
static unsigned measure_polls,measure_stage;
static sensor_result_t apply_probe(sensor_state_t *,uint32_t,uint32_t);
static bool feedback_probe(const sensor_state_t *,uint32_t,sensor_controls_t *);
static bool map_probe(native_state_t *,const neon_isp_aec_snapshot_t *,const neon_isp_awb_snapshot_t *,const native_service_t *);
static void ae_probe(const isp_stats_t *,const isp_sensor_mode_t *,const isp_tuning_t *,isp_controls_t *,isp_aec_state_t *,isp_3a_debug_result_t *);
static void awb_probe(const isp_stats_t *,const isp_tuning_t *,isp_controls_t *,int32_t,isp_awb_state_t *,isp_3a_debug_result_t *);
#define sensor_apply apply_probe
#define sensor_feedback feedback_probe
#define native_map map_probe
#define isp_ae_update_for_mode_stateful ae_probe
#define isp_awb_update_for_lux_stateful_debug awb_probe
#define main firmware_main
#include "main.c"
#undef main
#undef sensor_apply
#undef sensor_feedback
#undef native_map
#undef isp_ae_update_for_mode_stateful
#undef isp_awb_update_for_lux_stateful_debug
static sensor_result_t apply_probe(sensor_state_t *s,uint32_t lines,uint32_t gain)
{
 if(measure_apply) {assert(dma_gap_tag==DMA_SITE_SENSOR);return SENSOR_SKIPPED_UNCHANGED;}
 return sensor_apply(s,lines,gain);
}
#define MEASURE_CHUNKS ((sizeof(native_state_t)+16383u)/16384u)
static bool feedback_probe(const sensor_state_t *sensor,uint32_t frame,sensor_controls_t *out)
{
 if(watch_measure && out) {
  assert(!held && !rgb_held && native.dumping && !work.backend.published);
  assert(!(reg_read(R(CH2_ODMA_BUF_DONE))&1u));
  if(check_archives) {
   assert(!memcmp((void *)(uintptr_t)OUTPUT_BASE,(void *)(uintptr_t)ARCHIVE_BASE,FRAME_BYTES));
   assert(!memcmp((void *)(uintptr_t)RGB_OUTPUT_BASE,(void *)(uintptr_t)RGB_ARCHIVE_BASE,RGB_BYTES));
  }
  measure_active=true;measure_polls=measure_stage=0;
  memset(&capture_algorithm,0xA5,sizeof(capture_algorithm));
  for(size_t i=0;i<sizeof(capture_algorithm);i+=16384u)
   ((unsigned char *)&capture_algorithm)[i]=((const unsigned char *)&native.algorithm)[i]^0xFFu;
 }
 return sensor_feedback(sensor,frame,out);
}
static bool map_probe(native_state_t *n,const neon_isp_aec_snapshot_t *a,const neon_isp_awb_snapshot_t *w,const native_service_t *service)
{
 if(measure_active) {assert(measure_polls==MEASURE_CHUNKS && !measure_stage);measure_stage=1;}
 return native_map(n,a,w,service);
}
static void ae_probe(const isp_stats_t *stats,const isp_sensor_mode_t *mode,const isp_tuning_t *tuning,
 isp_controls_t *controls,isp_aec_state_t *state,isp_3a_debug_result_t *debug)
{
 if(measure_active) {assert(measure_stage==1 && measure_polls==MEASURE_CHUNKS+3u);measure_stage=2;}
 isp_ae_update_for_mode_stateful(stats,mode,tuning,controls,state,debug);
}
static void awb_probe(const isp_stats_t *stats,const isp_tuning_t *tuning,isp_controls_t *controls,
 int32_t lux,isp_awb_state_t *state,isp_3a_debug_result_t *debug)
{
 if(measure_active) {assert(measure_stage==2 && measure_polls==MEASURE_CHUNKS+4u);measure_stage=3;}
 isp_awb_update_for_lux_stateful_debug(stats,tuning,controls,lux,state,debug);
}
static neon_isp_aec_snapshot_t scene_aec;
static neon_isp_awb_snapshot_t scene_awb;
static void setup_scene(void)
{
 scene_aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=41,.profile=3,.context=1,.width=WIDTH,.height=HEIGHT};
 scene_awb.identity=scene_aec.identity;
 scene_aec.source=0;scene_aec.domain=1;scene_aec.native_depth=1;
 scene_aec.columns=scene_aec.rows=scene_awb.columns=scene_awb.rows=16;
 scene_aec.zone_width=120;scene_aec.zone_height=68;
 for(unsigned y=0;y<16u;++y)for(unsigned x=0;x<16u;++x) {
  unsigned i=y*16u+x,h=HEIGHT-y*68u;if(h>68u)h=68u;
  scene_aec.zones[i].count=120u*h;scene_aec.zones[i].sum=scene_aec.zones[i].count*1024u;
  scene_aec.global.count+=scene_aec.zones[i].count;scene_aec.global.sum+=scene_aec.zones[i].sum;
  uint32_t cells=60u*(((y+1u)*(HEIGHT/2u)/16u)-(y*(HEIGHT/2u)/16u));
  scene_awb.zones[i]=(neon_isp_awb_zone_t){.cells=cells,.red=(uint64_t)cells*1240u,
   .green=(uint64_t)cells*2000u,.blue=(uint64_t)cells*1100u};
  scene_awb.global.cells+=cells;scene_awb.global.red+=scene_awb.zones[i].red;
  scene_awb.global.green+=scene_awb.zones[i].green;scene_awb.global.blue+=scene_awb.zones[i].blue;
 }
 scene_aec.histogram[16]=scene_aec.global.count;
}
/* Original monolithic measurement as an arithmetic regression reference. */
static native_log_t reference_metadata(void)
{
 static native_state_t baseline;
 native_state_t *n=&baseline;*n=native.algorithm;
 sensor_controls_t feedback;assert(sensor_feedback(&native.sensor,41,&feedback));
 assert(native_map(n,&scene_aec,&scene_awb,0));
 n->proposed=n->initial;n->proposed.exposure_lines=feedback.exposure_lines;n->proposed.analog_gain_q8=feedback.analog_gain_q8;
 n->proposed.wb_red_q8=work.profile.iq.wb.gain_q8[0];n->proposed.wb_blue_q8=work.profile.iq.wb.gain_q8[2];
 memset(&n->debug,0,sizeof(n->debug));
 isp_ae_update_for_mode_stateful(&n->stats,&n->package.sensor_mode,&n->package.tuning,&n->proposed,&n->ae,&n->debug);
 assert(n->debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX);
 isp_awb_update_for_lux_stateful_debug(&n->stats,&n->package.tuning,&n->proposed,n->debug.lux_index_q16_16,&n->awb,&n->debug);
 return (native_log_t){.frame=41,.profile=3,.red=n->proposed.wb_red_q8,.blue=n->proposed.wb_blue_q8,
  .cct=(n->debug.valid_mask&ISP_3A_DEBUG_VALID_CCT) && !(n->debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL)?n->debug.cct_kelvin:0,
  .luma=n->ae.current_luma,.target_q16=n->ae.final_luma_target_q16_16,.target=(n->ae.final_luma_target_q16_16+32768u)>>16,
  .lux=(uint32_t)n->debug.lux_index_q16_16,.applied_lines=feedback.exposure_lines,.applied_gain=feedback.analog_gain_q8,
  .shr=feedback.shr,.pgc=feedback.pgc,.dgain=feedback.digital_code,.status=native.sensor.status};
}
static void reg_write(uint32_t off,uint32_t v)
{
 assert(off<sizeof(regs));
 if(off==R(CH2_ODMA_BUF_DONE))regs[off/4]&=~(v&~ch2_stuck);
 else if(off==R(CH2_ODMA_BUF_FREE)) {
  assert(!(v&reg_read(R(CH2_ODMA_BUF_DONE))) && !(v&rgb_held));
  free_written|=v;regs[off/4]|=v;
 } else regs[off/4]=v;
}
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *b,unsigned e,
 neon_isp_stats_sample_t *s,fx1_isp_stats_select_fn select,void *u)
{
 (void)b;(void)e;(void)s;(void)select;(void)u;++stats_reads;
 if(measure_drain) {assert(dma_gap_tag==DMA_SITE_DRAIN);ticks+=7000u;}
 if(check_stats_service) {
  assert(!stats_awaiting_dma); /* No second engine read before DMA service. */
  if(checked_reads)assert(free_written&4u);
  ++checked_reads;stats_awaiting_dma=true;
  regs[R(CH2_ODMA_BUF_DONE)/4]|=4u;free_written&=~4u;
  ticks+=2000000u; /* Model a 20 ms payload read. */
  if(stats_result==NEON_CAMERA_OK) {
   if(e==0)s->data.aec=scene_aec;
   else if(e==1) {s->data.awb=scene_awb;if(bad_awb_payload)s->data.awb.columns=0;}
  }
  return (neon_camera_result_t)stats_result;
 }
 return NEON_CAMERA_NO_DATA;
}
static neon_camera_result_t poll_dma(void *backend,neon_isp_session_observation_t *o)
{
 if(check_stats_service && stats_awaiting_dma) {++checked_services;stats_awaiting_dma=false;}
 (void)backend;++polls;assert(dma_gap_tag==DMA_SITE_POLL);ticks+=poll_delay;memset(o,0,sizeof(*o));
 if(measure_active) {
  assert(native.dumping && !held && !rgb_held);
  ++measure_polls;
  if(measure_polls<=MEASURE_CHUNKS) {
   size_t end=measure_polls*16384u;if(end>sizeof(capture_algorithm))end=sizeof(capture_algorithm);
   assert(!memcmp(&capture_algorithm,&native.algorithm,end));
   if(end<sizeof(capture_algorithm)) {
    unsigned char expected=((const unsigned char *)&native.algorithm)[end]^0xFFu;
    assert(((const unsigned char *)&capture_algorithm)[end]==expected);
   }
  }
 }
 o->hardware.dma_error=reg_read(R(DMA_ERR));
 o->hardware.stream_error=reg_read(R(INPUT_STREAM_ERR));
 if(inject_framing && native.processing) {o->hardware.stream_error|=2u;inject_framing=false;}
 regs[R(INPUT_STREAM_ERR)/4]=0; /* Backend acknowledges framing errors. */
 if(snapping) {
  assert(native.dumping); /* Also during every row copy and final slot release. */
  if(want_snapshot && !snapshot_found) {
   o->output_count=1;o->outputs[0].slot=0;
   o->outputs[0].identity=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,
    .ingress_frame=41,.profile_id=3};
   work.backend.published=1;
   regs[R(CH2_ODMA_BUF_DONE)/4]=1;
   regs[R(TUNE_CH2_BUF0_FRAME)/4]=41;regs[R(TUNE_CH2_BUF0_PROFILE)/4]=3;
   if(!missing_stats) {
    neon_isp_stats_identity_t id={.valid=true,.frame=41,.profile=3,.context=1,.width=WIDTH,.height=HEIGHT};
    capture_meta.aec_recent[0].identity=id;capture_meta.recent[0].identity=id;
    if(!use_tpg) {
     capture_meta.aec_recent[0]=scene_aec;
     capture_meta.recent[0].columns=scene_awb.columns;capture_meta.recent[0].rows=scene_awb.rows;
     capture_meta.recent[0].global=scene_awb.global;
     memcpy(capture_meta.recent[0].zones,scene_awb.zones,sizeof(capture_meta.recent[0].zones));
    }
   }
  }
 }
 return NEON_CAMERA_OK;
}
static neon_camera_result_t release_dma(void *backend,uint32_t slots)
{
 (void)backend;assert(!(slots&held));work.backend.published&=~slots;
 return NEON_CAMERA_OK;
}
static neon_camera_result_t apply_dma(void *b,const neon_isp_session_transaction_t *tx)
{
 (void)b;assert(tx && dma_gap_tag==DMA_SITE_APPLY);++apply_calls;ticks+=13700u;return NEON_CAMERA_PENDING;
}
static const neon_isp_session_backend_t fixture_ops={.poll=poll_dma,.release_outputs=release_dma,.apply=apply_dma};
static void test_stats_dma_cadence(void)
{
 const neon_camera_result_t results[]={NEON_CAMERA_OK,NEON_CAMERA_NO_DATA,NEON_CAMERA_BUSY,
  NEON_CAMERA_CANCELLED,NEON_CAMERA_INVALID,NEON_CAMERA_TIMEOUT};
 step=100u;snapping=false;measure_active=false;watch_measure=false;use_tpg=false;
 regs[R(DMA_ERR)/4]=regs[R(INPUT_STREAM_ERR)/4]=0;
 for(unsigned capture=0;capture<2u;++capture)for(unsigned r=0;r<sizeof(results)/sizeof(results[0]);++r) {
  check_stats_service=true;stats_awaiting_dma=false;checked_reads=checked_services=0;
  stats_result=results[r];fault=0;held=rgb_held=0;free_written|=4u;
  snapshot_found=false;capture_meta.collecting=capture!=0;
  capture_meta.matched=capture_meta.aec_matched=false;capture_meta.head=capture_meta.aec_head=0;
  work.config.stats_capture_mask=3;
  dma_metrics.have_cycle=false;dma_metrics.max_dma_gap_us=dma_metrics.max_drain_us=0;
  dma_gap_tag=capture?DMA_SITE_SNAP:DMA_SITE_DRAIN;dma_service();
  if(capture) {native_dump_begin();dma_gap_tag=DMA_SITE_SNAP;capture_drain();native_dump_end();}
  else native_drain();
  unsigned count=(!capture && results[r]==NEON_CAMERA_TIMEOUT)?1u:4u;
  assert(checked_reads==count && checked_services==count && !stats_awaiting_dma && (free_written&4u));
  assert(dma_metrics.max_dma_gap_us>=20000u && dma_metrics.max_dma_gap_us<21000u);
  if(!capture)assert(dma_metrics.max_drain_us>=20000u*count);
  if(capture && results[r]==NEON_CAMERA_OK) {
   assert(capture_meta.aec_head==2 && capture_meta.head==2);
   assert(!memcmp(&capture_meta.aec_recent[0],&scene_aec,sizeof(scene_aec)));
   assert(!memcmp(capture_meta.recent[0].zones,scene_awb.zones,sizeof(capture_meta.recent[0].zones)));
  }
 }
 /* Invalid AWB payload and optional AF also return DMA before reading again. */
 fault=0;capture_meta.collecting=true;bad_awb_payload=true;stats_result=NEON_CAMERA_OK;
 checked_reads=checked_services=0;capture_meta.head=0;capture_drain();
 assert(checked_reads==4 && checked_services==4 && !capture_meta.head);
 bad_awb_payload=false;capture_meta.collecting=false;work.config.stats_capture_mask=7;
 checked_reads=checked_services=0;native_drain();
 assert(checked_reads==5 && checked_services==5 && !stats_awaiting_dma);
 check_stats_service=false;fault=0;
 puts("PASS stats cadence: DMA after every AE/AWB/AF read, accepted/copied/invalid/empty/busy/cancelled/error paths, 20 ms gaps versus full-turn drain timing");
}
int main(void)
{
 ops=&fixture_ops;started=true;
 /* A partially successful W1C must free cleared slots now, retry the rest. */
 regs[R(CH2_ODMA_BUF_DONE)/4]=15;ch2_stuck=10;
 rgb_release(15);assert(free_written==5 && rgb_release_pending==10);
 ch2_stuck=0;rgb_held=2;
 dma_service();assert(free_written==13 && rgb_release_pending==2);
 rgb_held=0;dma_service();assert(free_written==15 && !rgb_release_pending);
 assert(!stats_reads && !printed); /* Service never drains stats or emits UART. */
 /* Sticky DMA errors count once; ACKed EARLY_SOF may recur on the next poll. */
 frames=646;dma_gap_tag=DMA_SITE_IQ;
 regs[R(DMA_ERR)/4]=4;regs[R(INPUT_STREAM_ERR)/4]=2;
 dma_service();assert(dma_metrics.wait_free_first_frame==646u && dma_metrics.wait_free_first_site==DMA_SITE_IQ);
 dma_service();assert(dma_metrics.wait_free_events==1 && dma_metrics.early_sof_events==1);
 regs[R(INPUT_STREAM_ERR)/4]=2;dma_service();assert(dma_metrics.early_sof_events==2);
 regs[R(DMA_ERR)/4]=0;dma_service();regs[R(DMA_ERR)/4]=4;dma_service();
 assert(dma_metrics.wait_free_events==2);
 dma_gap_tag=DMA_SITE_MAP;dma_metrics.have_cycle=false;ticks=0xFFFFF000u;dma_service();ticks+=50000u;dma_service();
 assert(dma_metrics.max_dma_gap_us>=500u && dma_metrics.max_dma_gap_us<1000u);
 assert(dma_metrics.max_dma_gap_site==DMA_SITE_MAP && dma_metrics.max_dma_gap_frame==646u);
 poll_delay=12300u;dma_service();assert(dma_metrics.max_poll_us>=123u && dma_gap_tag==DMA_SITE_MAP);poll_delay=0;
 assert(dma_metrics.wait_free_first_frame==646u && dma_metrics.wait_free_first_site==DMA_SITE_IQ);
 /* A framing event delivered by a worker's DMA callback quarantines the pair. */
 memset(&native,0,sizeof(native));fault=0;
 native.sensor.configured=native.sensor.have_commit=true;
 native.sensor.eligible_frame=0;native.have_ae=native.have_awb=true;
 native.pair[0].data.aec.identity.frame=native.pair[1].data.awb.identity.frame=50;
 native.pair[0].data.aec.identity.profile=native.pair[1].data.awb.identity.profile=3;
 native.retired[0]=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,
  .ingress_frame=50,.profile_id=3};
 regs[R(TUNE_NEXT_FRAME)/4]=50;inject_framing=true;
 native_worker();
 assert(!inject_framing && native.algorithm.held==5u && native.framing_held==1u && !native.processing && !native.pending);
 assert(!stats_reads); /* Worker callbacks cannot recursively drain leases. */
 unsigned p=printed;logging=false;mon_push(1,1,0);mon_emit();assert(printed==p && mon.ch1_cnt==1);
 logging=true;mon_push(2,1,0);mon_emit();assert(printed>p);logging=false;
 /* Snapshot copies must keep 3A paused and held slots pinned to completion. */
 void *memory=mmap((void *)(uintptr_t)OUTPUT_BASE,0x2000000u,PROT_READ|PROT_WRITE,
  MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(memory==(void *)(uintptr_t)OUTPUT_BASE);
 memset((void *)(uintptr_t)OUTPUT_BASE,0x35,FRAME_BYTES);
 memset((void *)(uintptr_t)RGB_OUTPUT_BASE,0x76,RGB_BYTES);
 use_tpg=true;work.profile.statistics.context=1;work.config.stats_capture_mask=3;
 regs[R(DMA_ERR)/4]=0;regs[R(INPUT_STREAM_ERR)/4]=0;fault=0;
 snapping=true;unsigned before=polls;
 assert(snapshot() && archive_valid && !held && !rgb_held && !native.dumping);
 assert(polls-before>=HEIGHT+HEIGHT/2u+RGB_HEIGHT);
 assert(!memcmp((void *)(uintptr_t)OUTPUT_BASE,(void *)(uintptr_t)ARCHIVE_BASE,FRAME_BYTES));
 assert(!memcmp((void *)(uintptr_t)RGB_OUTPUT_BASE,(void *)(uintptr_t)RGB_ARCHIVE_BASE,RGB_BYTES));
 /* Live capture must measure only after archives are copied and slots freed. */
 use_tpg=false;setup_scene();mipi_profile(&work.profile);assert(native_init(&native.algorithm,&work.profile));
 native.sensor.have_commit=true;native.sensor.uncertain=false;native.sensor.eligible_frame=0;
 native.sensor.committed=(sensor_controls_t){.exposure_lines=native.algorithm.initial.exposure_lines,
  .analog_gain_q8=native.algorithm.initial.analog_gain_q8,.shr=100,.pgc=200,.digital_code=1};
 native.sensor.status=SENSOR_OK;
 native_log_t expected=reference_metadata(),actual;
 watch_measure=check_archives=true;
 assert(snapshot() && !held && !rgb_held && !native.dumping);
 assert(measure_stage==3u && measure_polls==MEASURE_CHUNKS+5u);
 measure_active=false;
 native.dumping=true;
 assert(native_measure_capture(&scene_aec,&scene_awb,&actual));
 assert(!memcmp(&actual,&expected,sizeof(actual)));
 assert(measure_stage==3u && measure_polls==MEASURE_CHUNKS+5u);
 measure_active=false;watch_measure=false;native.dumping=false;
 assert(capture_meta.values.red==expected.red && capture_meta.values.blue==expected.blue && capture_meta.values.cct==expected.cct);
 assert(capture_meta.values.luma==expected.luma && capture_meta.values.target_q16==expected.target_q16 && capture_meta.values.lux==expected.lux);
 /* Invalid live metadata must still leave both slots released and 3A unpaused. */
 scene_aec.source=1;
 assert(!snapshot() && !held && !rgb_held && !native.dumping && !archive_valid);
 scene_aec.source=0;use_tpg=true;
 missing_stats=true;step=1000000u;
 assert(!snapshot() && !archive_valid && !held && !rgb_held && !native.dumping);
 assert(munmap(memory,0x2000000u)==0);
 snapping=false;measure_drain=true;native_drain();measure_drain=false;
 assert(dma_metrics.max_drain_us>=280u && dma_gap_tag==DMA_SITE_DRAIN);
 /* Exercise the actual worker validation + apply timing, without physical IIC. */
 step=100u;use_tpg=false;measure_apply=true;fault=0;
 native.framing_guard_valid=false;native.have_ae=native.have_awb=true;
 native.pair[0].data.aec=scene_aec;native.pair[1].data.awb=scene_awb;
 native.retired[0]=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,.ingress_frame=41,.profile_id=3};
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,.stats_capture_mask=3};
 native_worker();
 assert(apply_calls==1 && native.pending && dma_metrics.max_apply_us>=137u);
 measure_apply=false;
 test_stats_dma_cadence();
 puts("PASS DMA owner: partial W1C/retry/held slots, DMA-only service, event edges, cycle wrap, framing quarantine during worker callback, opt-in frame logs, snapshot copy/release-before-metadata, 16 KiB DMA copy cadence, map/AE/AWB service, identical metadata and failure/timeout cleanup");
 return 0;
}
