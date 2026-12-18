/* Execute the actual firmware pump/snap/dump with host DDR and UART fixtures. */
#define _GNU_SOURCE
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include <sys/mman.h>
#define FPGA_PORT_H
#define CPU_HZ 100000000u
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
static uint32_t fake_ticks,regs[0x9000/4];
static unsigned polls,released_ch1,stats_seen;
static bool produce,wrong_profile,wrong_stats,inject_poll_fault,inject_stats_error;
static bool wrong_rgb_profile,missing_rgb,stuck_rgb_done,stream_rgb;
static unsigned rgb_frees,rgb_clears;
static uint32_t test_stats_frame=100;
static uint32_t cycles(void) {fake_ticks+=1000000u;return fake_ticks;}
static void barrier(void) {}
static bool takeover_model,abort_stuck,clear_stuck;
static unsigned takeover_aborts,takeover_clears,takeover_prep_reads;
static uint32_t reg_read(uint32_t offset)
{
 assert(offset<sizeof(regs));
 if(takeover_model && offset==R(LSC_PROFILE_STATUS) && takeover_prep_reads) {
  if(!--takeover_prep_reads)regs[offset/4]&=~M(LSC_PROFILE_STATUS_PREP_BUSY);
 }
 return regs[offset/4];
}
static void reg_write(uint32_t offset,uint32_t value)
{
 assert(offset<sizeof(regs));
 if(takeover_model) {
  if(offset==R(COMMON_CTRL) && (value&M(COMMON_CTRL_SOFT_RST))) {
   ++regs[R(COMMON_RECOVERY_SEQUENCE)/4];
   regs[R(COMMON_RECOVERY_STATUS)/4]=M(COMMON_RECOVERY_STATUS_DONE);
  }
  /* Inject a late sticky error at mode exit to detect premature W1C. */
  if(offset==R(TUNE_MODE) && !value)regs[R(LSC_ERROR)/4]|=2u;
  if(offset==R(LSC_LOAD_CTRL) && (value&M(LSC_LOAD_CTRL_LOAD_ABORT))) {
   ++takeover_aborts;if(!abort_stuck)regs[R(LSC_LOAD_STATUS)/4]=0;
  }
  if(offset==R(LSC_ERROR)) {
   assert(!regs[R(TUNE_MODE)/4] && !regs[R(DMA_CTRL)/4] && !regs[R(LSC_CTRL)/4]);
   assert(!(regs[R(COMMON_CTRL)/4]&M(COMMON_CTRL_ISP_EN)));
   assert(!(regs[R(LSC_LOAD_STATUS)/4]&M(LSC_LOAD_STATUS_LOAD_BUSY)));
   assert(!(regs[R(LSC_PROFILE_STATUS)/4]&M(LSC_PROFILE_STATUS_PREP_BUSY)));
   ++takeover_clears;regs[offset/4]&=~value;
   if(clear_stuck)regs[offset/4]|=2u;
   return;
  }
  if(offset==R(TUNE_ERROR) || offset==R(DMA_ERR) || offset==R(EE_STATUS) ||
     offset==R(COMMON_RECOVERY_STATUS)) {regs[offset/4]&=~value;return;}
 }
 if(offset==R(CH2_ODMA_BUF_DONE)) {++rgb_clears;if(!stuck_rgb_done)regs[offset/4]&=~value;return;}
 if(offset==R(CH2_ODMA_BUF_FREE)) {
  ++rgb_frees;
  assert(!(regs[R(CH2_ODMA_BUF_DONE)/4]&value));
  regs[offset/4]|=value;return;
 }
 regs[offset/4]=value;
}
static int uart_get(void) {return -1;}
void (*uart_service)(void);
static char wire[FRAME_BYTES+4096];
static size_t wire_used;
static void (*on_uart)(void);
void uart_put(uint8_t c)
{
 if(on_uart) {void (*callback)(void)=on_uart;on_uart=0;callback();}
 assert(wire_used<sizeof(wire));wire[wire_used++]=(char)c;
}
void text(const char *s) {while(*s)uart_put((uint8_t)*s++);}
void hex(uint32_t v) {char s[9];snprintf(s,sizeof(s),"%08x",v);text(s);}
void dec(uint32_t v) {char s[11];snprintf(s,sizeof(s),"%u",v);text(s);}
void log_hex(const char *s,uint32_t v) {text(s);text("=0x");hex(v);text("\r\n");}
#define main firmware_entry_unused
#include "main.c"
#undef main
#include "sensor_mock.h"
static sensor_mock_t sensor_bus;
static unsigned submissions;
static neon_camera_result_t poll_fake(void *u,neon_isp_session_observation_t *o)
{
 (void)u;++polls;memset(o,0,sizeof(*o));
 if(inject_poll_fault)o->flags|=NEON_ISP_OBS_FAULT;
 if(produce) {
  produce=false;
  regs[R(CH1_ODMA_BUF_DONE)/4]=9u;
  regs[R(CH2_ODMA_BUF_DONE)/4]=missing_rgb?0:6u;
  regs[(R(TUNE_CH2_BUF0_FRAME)+4)/4]=99;regs[(R(TUNE_CH2_BUF0_PROFILE)+4)/4]=1;
  regs[(R(TUNE_CH2_BUF0_FRAME)+8)/4]=100;regs[(R(TUNE_CH2_BUF0_PROFILE)+8)/4]=wrong_rgb_profile?2:1;
  regs[R(TUNE_CH1_BUF0_FRAME)/4]=99;regs[R(TUNE_CH1_BUF0_PROFILE)/4]=1;
  regs[(R(TUNE_CH1_BUF0_FRAME)+12)/4]=100;regs[(R(TUNE_CH1_BUF0_PROFILE)+12)/4]=wrong_profile?2:1;
 }
 else if(stream_rgb) {
  /* Keep retiring other CH1/CH2 slots while a snapshot owns one DMA slot. */
  for(unsigned i=0;i<4;++i)if(!(held&(1u<<i)) && !(work.backend.published&(1u<<i))) {
   unsigned r=(i+3u)%4u;
   if(work.backend.rgb_published&(1u<<r))continue;
   regs[R(CH1_ODMA_BUF_DONE)/4]|=1u<<i;
   regs[R(CH2_ODMA_BUF_DONE)/4]|=1u<<r;
   regs[(R(TUNE_CH1_BUF0_FRAME)+4u*i)/4]=1000u+polls*4u+i;
   regs[(R(TUNE_CH1_BUF0_PROFILE)+4u*i)/4]=1;
   regs[(R(TUNE_CH2_BUF0_FRAME)+4u*r)/4]=1000u+polls*4u+i;
   regs[(R(TUNE_CH2_BUF0_PROFILE)+4u*r)/4]=1;
  }
 }
 uint32_t unseen=regs[R(CH1_ODMA_BUF_DONE)/4]&~work.backend.published;
 uint32_t rgb_unseen=regs[R(CH2_ODMA_BUF_DONE)/4]&~work.backend.rgb_published;
 for(unsigned i=0;i<4;++i)if(unseen&(1u<<i)) {
  uint32_t f=regs[(R(TUNE_CH1_BUF0_FRAME)+4u*i)/4];
  uint32_t p=regs[(R(TUNE_CH1_BUF0_PROFILE)+4u*i)/4];
  unsigned rgb_slot=4u;
  for(unsigned j=0;j<4;++j)if((rgb_unseen&(1u<<j)) &&
     regs[(R(TUNE_CH2_BUF0_FRAME)+4u*j)/4]==f &&
     regs[(R(TUNE_CH2_BUF0_PROFILE)+4u*j)/4]==p) {rgb_slot=j;break;}
  if(rgb_slot==4u) {
   unsigned k=o->output_count++;o->outputs[k].slot=i;
   o->outputs[k].identity=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,
    .ingress_frame=f,.profile_id=p};
   work.backend.rgb_slot[i]=4u;work.backend.published|=1u<<i;
   continue;
  }
  unsigned k=o->output_count++;o->outputs[k].slot=i;
  o->outputs[k].identity=(neon_isp_frame_identity_t){.valid=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE,
   .ingress_frame=f,.profile_id=p};
  o->outputs[k].rgb=(neon_isp_rgb_output_t){.valid=true,
   .address=RGB_OUTPUT_BASE+rgb_slot*RGB_SLOT_STRIDE,.bytes=RGB_BYTES,
   .width=RGB_WIDTH,.height=RGB_HEIGHT,.stride=RGB_STRIDE,.format=NEON_ISP_RGB_FORMAT_RGB888};
  work.backend.rgb_slot[i]=(uint8_t)rgb_slot;
  work.backend.published|=1u<<i;work.backend.rgb_published|=1u<<rgb_slot;
  rgb_unseen&=~(1u<<rgb_slot);
 }
 return NEON_CAMERA_OK;
}
static neon_camera_result_t release_fake(void *u,uint32_t slots)
{
 (void)u;
 uint32_t rgb_slots=0;
 for(unsigned i=0;i<4;++i)if((slots&(1u<<i)) && work.backend.rgb_slot[i]<4u)
  rgb_slots|=1u<<work.backend.rgb_slot[i];
 regs[R(CH1_ODMA_BUF_DONE)/4]&=~slots;
 if(rgb_slots) {
  reg_write(R(CH2_ODMA_BUF_DONE),rgb_slots);
  if(regs[R(CH2_ODMA_BUF_DONE)/4]&rgb_slots)return NEON_CAMERA_BUSY;
  if(!work.backend.stopping && !work.backend.faulted) reg_write(R(CH2_ODMA_BUF_FREE),rgb_slots);
 }
 released_ch1|=slots;work.backend.published&=~slots;work.backend.rgb_published&=~rgb_slots;
 for(unsigned i=0;i<4;++i)if(slots&(1u<<i))work.backend.rgb_slot[i]=4u;
 return NEON_CAMERA_OK;
}
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *b,unsigned e,
 neon_isp_stats_sample_t *s,fx1_isp_stats_select_fn select,void *user)
{
 (void)b;
 if(inject_stats_error)return NEON_CAMERA_HW_ERROR;
 if(e>1 || (stats_seen&(1u<<e)))return NEON_CAMERA_NO_DATA;
 stats_seen|=1u<<e;
 uint32_t frame=wrong_stats?101:test_stats_frame;
 if(!select(user,e,frame,1,1))return NEON_CAMERA_CANCELLED;
 if(e==0) {s->data.aec=a;s->data.aec.identity.frame=frame;}
 else {s->data.awb=w;s->data.awb.identity.frame=frame;}
 return NEON_CAMERA_OK;
}
static neon_camera_result_t apply_fake(void *u,const neon_isp_session_transaction_t *tx)
{(void)u;assert(tx->profile.data==&native.candidate);++submissions;return NEON_CAMERA_PENDING;}
static void setup(void)
{
 memset(&work,0,sizeof(work));memset(&native,0,sizeof(native));memset(regs,0,sizeof(regs));
 memset(&capture_meta,0,sizeof(capture_meta));memset(&run_history,0,sizeof(run_history));
 fpga_profile(&work.profile);assert(native_init(&native.algorithm,&work.profile));
 sample();
 work.config=test_geometry(&work.profile);
 work.backend.outputs_armed=true;work.backend.ch1_only=true;
 for(unsigned i=0;i<4;++i)work.backend.rgb_slot[i]=4u;
 regs[R(OUTPUT_ENABLE)/4]=6;
 native.sensor=(sensor_state_t){.have_commit=true,.eligible_frame=100,
  .committed={.exposure_lines=1000,.analog_gain_q8=512,.shr=8231,.pgc=1024,.digital_code=0}};
 static const neon_isp_session_backend_t fake={.poll=poll_fake,.release_outputs=release_fake,.apply=apply_fake};ops=&fake;
 started=true;returning=false;fault=0;held=0;rgb_snapshot_address=0;
 want_snapshot=snapshot_found=archive_valid=false;
 fake_ticks=0;polls=stats_seen=released_ch1=submissions=0;;
 wrong_rgb_profile=missing_rgb=stuck_rgb_done=stream_rgb=false;rgb_frees=rgb_clears=0;
 produce=true;wrong_profile=wrong_stats=inject_poll_fault=inject_stats_error=false;wire_used=0;frames=0;test_stats_frame=100;
}
static const struct {const char *name;uint32_t offset;} status_registers[] = {
 {"OUTPUT_ENABLE",R(OUTPUT_ENABLE)}, {"COMMON_STATUS",R(COMMON_STATUS)},
 {"DMA_STAT",R(DMA_STAT)}, {"INPUT_STREAM_FRAMES",R(INPUT_STREAM_FRAME_COUNT)},
 {"ODMA_FRAME_COUNT",R(ODMA_FRAME_COUNT)}, {"ODMA_BUF_FREE",R(ODMA_BUF_FREE)},
 {"ODMA_BUF_DONE",R(ODMA_BUF_DONE)}, {"CH1_ODMA_BUF_FREE",R(CH1_ODMA_BUF_FREE)},
 {"CH1_ODMA_BUF_DONE",R(CH1_ODMA_BUF_DONE)}, {"CH1_RESIZER_CTRL",R(CH1_RESIZER_CTRL)},
 {"CH1_CROP_CTRL",R(CH1_CROP_CTRL)}, {"CH1_CROP_ORIGIN",R(CH1_CROP_ORIGIN)},
 {"CH1_CROP_SIZE",R(CH1_CROP_SIZE)},
 {"CH1_GEOMETRY_STATUS",R(CH1_GEOMETRY_STATUS)}, {"CH1_RESIZER_OUT_W",R(CH1_RESIZER_OUT_W)},
 {"CH1_RESIZER_OUT_H",R(CH1_RESIZER_OUT_H)}, {"CH1_RESIZER_STATUS",R(CH1_RESIZER_STATUS)},
 {"CH1_ODMA_FRAME_COUNT",R(CH1_ODMA_FRAME_COUNT)},
 {"CH2_GEOMETRY_STATUS",R(CH2_GEOMETRY_STATUS)}, {"CH2_RESIZER_OUT_W",R(CH2_RESIZER_OUT_W)},
 {"CH2_RESIZER_OUT_H",R(CH2_RESIZER_OUT_H)}, {"CH2_RESIZER_STATUS",R(CH2_RESIZER_STATUS)},
 {"CH2_ODMA_BUF_FREE",R(CH2_ODMA_BUF_FREE)}, {"CH2_ODMA_BUF_DONE",R(CH2_ODMA_BUF_DONE)},
 {"CH2_FRAME_COUNT",R(CH2_ODMA_FRAME_COUNT)},
 {"LSC_MESH_NODES",R(LSC_MESH_NODES)}, {"LSC_PROFILE_STATUS",R(LSC_PROFILE_STATUS)},
 {"LSC_PROFILE_SEL",R(LSC_PROFILE_SEL)}, {"LSC_LOAD_STATUS",R(LSC_LOAD_STATUS)}
};
static void advance_status_registers(void)
{
 for(unsigned i=0;i<sizeof(status_registers)/sizeof(status_registers[0]);++i)
  regs[status_registers[i].offset/4]=0xffffffffu;
}
static void check_status_snapshot(void)
{
 for(unsigned i=0;i<sizeof(status_registers)/sizeof(status_registers[0]);++i)
  regs[status_registers[i].offset/4]=0x12340000u+i;
 wire_used=0;on_uart=advance_status_registers;status();wire[wire_used]=0;
 assert(!on_uart);
 for(unsigned i=0;i<sizeof(status_registers)/sizeof(status_registers[0]);++i) {
  char line[96];snprintf(line,sizeof(line),"%s=0x%08x\r\n",status_registers[i].name,0x12340000u+i);
  assert(strstr(wire,line));assert(regs[status_registers[i].offset/4]==0xffffffffu);
 }
 puts("PASS status: CH1+CH2 diagnostics frozen before UART advances ownership/counters");
}
static void check_takeover_cleanup(void)
{
 for(unsigned scenario=0;scenario<3;++scenario) {
  setup();takeover_model=true;abort_stuck=scenario==1;clear_stuck=scenario==2;
  takeover_aborts=takeover_clears=0;takeover_prep_reads=5;
  regs[R(COMMON_CTRL)/4]=M(COMMON_CTRL_ISP_EN);regs[R(DMA_CTRL)/4]=3;
  regs[R(TUNE_MODE)/4]=1;regs[R(LSC_CTRL)/4]=1;
  regs[R(LSC_MESH_NODES)/4]=17u|(9u<<8);regs[R(LSC_PROFILE_SEL)/4]=1;
  regs[R(LSC_PROFILE_STATUS)/4]=M(LSC_PROFILE_STATUS_PREP_BUSY);
  regs[R(LSC_LOAD_STATUS)/4]=M(LSC_LOAD_STATUS_LOAD_BUSY);
  regs[R(LSC_ERROR)/4]=2;regs[R(TUNE_ERROR)/4]=1;regs[R(DMA_ERR)/4]=8;
  regs[R(EE_STATUS)/4]=M(EE_STATUS_ERROR);regs[R(TUNE_ACTIVE_ID)/4]=0x220;
  assert(takeover()==(scenario==0));assert(takeover_aborts==1);
  assert(takeover_clears==(scenario==1?0u:1u));
  if(!scenario)assert(!regs[R(LSC_ERROR)/4] && !regs[R(TUNE_ERROR)/4] &&
   !regs[R(DMA_ERR)/4] && !(regs[R(EE_STATUS)/4]&M(EE_STATUS_ERROR)));
  takeover_model=false;
 }
 puts("PASS takeover: stopped legacy, abort, PREP wait, W1C/readback; stuck abort/clear rejected");
}
static void check_startup_fault_preserved(void)
{
 setup();produce=false;inject_poll_fault=inject_stats_error=true;wait_ingress_ready();
 assert(fault==0xf300u && polls==1u && !work.observation.hardware.ingress_ready);
 record_fault(0xf900u);assert(fault==0xf300u);
 setup();produce=false;fault=0xf123u;wait_ingress_ready();assert(fault==0xf123u && !polls);
 setup();produce=false;wait_ingress_ready();assert(fault==0xf900u && polls);
 puts("PASS startup: first poll fault F300 survives ingress timeout; F900 only on actual timeout");
}
static void check_rgb_release(void)
{
 setup();produce=false;
 regs[R(CH1_ODMA_BUF_DONE)/4]=15;regs[R(CH2_ODMA_BUF_DONE)/4]=15;
 for(unsigned i=0;i<4;++i) {
  regs[(R(TUNE_CH1_BUF0_FRAME)+4u*i)/4]=50u+i;regs[(R(TUNE_CH1_BUF0_PROFILE)+4u*i)/4]=1;
  regs[(R(TUNE_CH2_BUF0_FRAME)+4u*i)/4]=50u+i;regs[(R(TUNE_CH2_BUF0_PROFILE)+4u*i)/4]=1;
 }
 pump();assert(!regs[R(CH2_ODMA_BUF_DONE)/4] && regs[R(CH2_ODMA_BUF_FREE)/4]==15);
 assert(rgb_frees==1 && rgb_clears==1);
 /* A failed DONE readback must never grant FREE. A later pump retries. */
 regs[R(CH1_ODMA_BUF_DONE)/4]=15;regs[R(CH2_ODMA_BUF_DONE)/4]=15;regs[R(CH2_ODMA_BUF_FREE)/4]=0;stuck_rgb_done=true;
 pump();assert(rgb_frees==1 && regs[R(CH2_ODMA_BUF_DONE)/4]==15 && work.backend.published==15);
 stuck_rgb_done=false;pump();assert(rgb_frees==2 && !regs[R(CH2_ODMA_BUF_DONE)/4] && !work.backend.published);
 work.backend.stopping=true;
 regs[R(CH1_ODMA_BUF_DONE)/4]=15;regs[R(CH2_ODMA_BUF_DONE)/4]=15;regs[R(CH2_ODMA_BUF_FREE)/4]=0;
 pump();assert(ops->release_outputs(&work.backend,work.backend.published)==NEON_CAMERA_OK);
 assert(rgb_frees==2 && !regs[R(CH2_ODMA_BUF_DONE)/4] && !regs[R(CH2_ODMA_BUF_FREE)/4]);
 puts("PASS CH2 release: all slots, DONE W1C/readback before FREE, retry on stuck DONE, no rearm while stopping");
}
int main(void)
{
 check_takeover_cleanup();
 check_startup_fault_preserved();
 check_rgb_release();
 void *memory=mmap((void *)(uintptr_t)OUTPUT_BASE,0x01e00000u,PROT_READ|PROT_WRITE,
  MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(memory==(void *)(uintptr_t)OUTPUT_BASE);
 size_t rgb_pool_bytes=FX1_ISP_CH2_RGB_SLOT_COUNT*RGB_SLOT_STRIDE;
 void *rgb_memory=mmap((void *)(uintptr_t)RGB_OUTPUT_BASE,rgb_pool_bytes,PROT_READ|PROT_WRITE,
  MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 assert(rgb_memory==(void *)(uintptr_t)RGB_OUTPUT_BASE);
 setup();
 run_record_t history_record={.stats_frame=80,.stats_profile=1};
 for(unsigned i=0;i<8;++i)run_history_append(&history_record);
 memset((void *)(uintptr_t)(RGB_OUTPUT_BASE+2u*RGB_SLOT_STRIDE),0x68,RGB_BYTES);
 memset((void *)(uintptr_t)(OUTPUT_BASE+SLOT_BYTES),0x5a,FRAME_BYTES);
 memset((void *)(uintptr_t)(OUTPUT_BASE+3u*SLOT_BYTES),0x37,FRAME_BYTES);
 stream_rgb=true;
 assert(snapshot());assert(archive_frame==100 && archive_profile==1);
 assert(capture_meta.run_count==8);
 for(unsigned i=0;i<20;++i)run_history_append(&history_record);
 assert(run_history.count==15);
 assert(snapshot_slot==3 && (released_ch1&9u)==9u);
 assert(frames>=2 && archive_frame==100 && archive_profile==1 && native.retired_head>=2u);
 assert(!held && polls>=HEIGHT+HEIGHT/2u+RGB_HEIGHT);
 assert(rgb_frees>=HEIGHT+HEIGHT/2u+RGB_HEIGHT && !regs[R(CH2_ODMA_BUF_DONE)/4]);

 assert(!memcmp((void *)(uintptr_t)ARCHIVE_BASE,(void *)(uintptr_t)(OUTPUT_BASE+3u*SLOT_BYTES),FRAME_BYTES));
 assert(capture_meta.values.lines==1000 && capture_meta.values.gain==512 && capture_meta.values.target_q16);
 wire_used=0;unsigned before=polls;dump(false);
 size_t header=strlen(NV12_HEADER);assert(!memcmp(wire,NV12_HEADER,header));
 assert(!memcmp(wire+header,(void *)(uintptr_t)ARCHIVE_BASE,FRAME_BYTES));
 uint32_t crc=0xffffffffu;for(unsigned i=0;i<FRAME_BYTES;++i)crc=crc_byte(crc,0x37);
 char footer[64];snprintf(footer,sizeof(footer),"\r\nNV12 CRC32 0x%08x\r\n",~crc);
 assert(wire_used==header+FRAME_BYTES+strlen(footer));
 assert(!memcmp(wire+header+FRAME_BYTES,footer,strlen(footer)));
 assert(polls-before>=FRAME_BYTES/128u && !native.dumping);
 wire_used=0;dump_metadata();wire[wire_used]=0;assert(!memcmp(wire,"META 2\r\n",8));
 assert(strstr(wire,"RUN_COUNT=0x00000008\r\n") && !strstr(wire,"RUN INDEX=0x00000009 "));
 wire_used=0;dump(true);wire[wire_used]=0;
 size_t rgb_header=strlen(RGB_HEADER);
 assert(!memcmp(wire,RGB_HEADER,rgb_header));
 assert(!held && !work.backend.rgb_published && !regs[R(CH2_ODMA_BUF_DONE)/4]);
 assert(!memcmp((void *)(uintptr_t)RGB_ARCHIVE_BASE,(void *)(uintptr_t)(RGB_OUTPUT_BASE+2u*RGB_SLOT_STRIDE),RGB_BYTES));
 assert(!memcmp(wire+rgb_header,(void *)(uintptr_t)RGB_ARCHIVE_BASE,RGB_BYTES));
 uint32_t rgb_crc=0xffffffffu;for(unsigned i=0;i<RGB_BYTES;++i)rgb_crc=crc_byte(rgb_crc,0x68);
 snprintf(footer,sizeof(footer),"\r\nRGB CRC32 0x%08x\r\n",~rgb_crc);
 assert(wire_used==rgb_header+RGB_BYTES+strlen(footer));
 assert(!memcmp(wire+rgb_header+RGB_BYTES,footer,strlen(footer)) && !native.dumping);
 setup();wrong_rgb_profile=true;assert(!snapshot() && !archive_valid && !held);
 assert(released_ch1==9u && !(regs[R(CH2_ODMA_BUF_DONE)/4]&2u));
 setup();missing_rgb=true;assert(!snapshot() && !archive_valid && !held);
 assert(released_ch1==9u);
 setup();wrong_profile=true;assert(!snapshot() && !archive_valid && !held);
 assert(released_ch1==9u); /* failed pairing returns all slots */
 setup();wrong_stats=true;assert(!snapshot() && !archive_valid && !held);
 assert(released_ch1==9u);
 /* Feed exact CH1 retirement plus stats into the real closed-loop worker. */
 setup();produce=false;frames=0;native.have_anchor=true;native.anchor=100;
 sensor_mock_init(&sensor_bus);sensor_io_t io=sensor_mock_io(&sensor_bus);
 assert(native_sensor_boot(&io));native.sensor.eligible_frame=100;
 a.identity.frame=w.identity.frame=108;
 regs[R(CH1_ODMA_BUF_DONE)/4]=8;
 regs[(R(TUNE_CH1_BUF0_FRAME)+12)/4]=108;
 regs[(R(TUNE_CH1_BUF0_PROFILE)+12)/4]=1;
 /* The selected-stats mock supplies frame 100 by default; select frame 108. */
 test_stats_frame=108;
 pump();assert(frames==1 && last_frame==108 && native.retired_head==1);
 assert(native.algorithm.calls==1 && native.algorithm.ae_results==1 && native.pending && submissions==1);
 assert(native.sensor.writes_ok>=1 && released_ch1==8u);
 assert(run_history.count==1 && run_history.records[0].stats_frame==108);
 pump();assert(frames==1 && native.retired_head==1); /* no duplicate DONE evidence */
 for(unsigned step=1;step<20;++step) {
  native.pending=false;work.profile=native.candidate;
  uint32_t frame=108+8u*step;a.identity.frame=w.identity.frame=frame;
  sensor_bus.frame=frame+1;test_stats_frame=frame;stats_seen=0;
  regs[R(CH1_ODMA_BUF_DONE)/4]=8;
  regs[(R(TUNE_CH1_BUF0_FRAME)+12)/4]=frame;
  pump();assert(native.algorithm.ae_results==step+1u && native.pending);
  assert(run_history.count==(step<15?step+1u:15u));
 }
 assert(run_history.records[0].stats_frame==108 && run_history.records[14].stats_frame==220);
 puts("PASS first 15 live AEC+AWB runs: 20 closed-loop evaluations, frozen prefix, no startup/snapshot records");
 check_status_snapshot();
 assert(munmap(memory,0x01e00000u)==0);
 assert(munmap(rgb_memory,rgb_pool_bytes)==0);
 puts("PASS actual pump/snap/dump: CH1+CH2 retirement + closed-loop AEC, NV12 archive from CH1, per-row service, failed-pair/stats cleanup, NV12/RGB byte count/header/footer/CRC, continuous CH2 return while copying/dumping, silent 128-byte service");
 return 0;
}
