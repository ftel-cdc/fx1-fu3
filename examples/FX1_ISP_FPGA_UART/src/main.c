/* Standalone polling owner: fixed profile or native repeated-controls test. */
#include <string.h>
#include "port.h"
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "isp/neon_isp_stats.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "iq_tables.h"
#include "image_layout.h"
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
#define OUTPUT_BASE 0xD2000000u
#define SLOT_BYTES 0x00400000u
#define ARCHIVE_BASE 0xD3000000u
_Static_assert(Y_DMA_BYTES+UV_DMA_BYTES<=SLOT_BYTES,"NV12 exceeds DMA slot");
extern void fpga_profile(fx1_isp_profile_t *);
static struct {
 fx1_isp_backend_t backend;
 fx1_isp_profile_t profile;
 neon_isp_session_config_t config;
 neon_isp_stats_sample_t stats;
 neon_isp_session_observation_t observation;
} work __attribute__((section(".workspace")));
static const neon_isp_session_backend_t *ops;
static uint32_t frames, last_frame, last_profile, last_errors, last_drops;
static uint32_t af_reads, fault, archive_frame, archive_profile, archive_stream_errors;
static uint32_t held, snapshot_slot, rgb_held, rgb_snapshot_slot;
static bool rgb_snapshot_found;
static bool started, want_snapshot, snapshot_found, archive_valid, returning;
static uint32_t return_sequence;
/* Preserve the first failure, including a poll fault during startup wait. */
static void record_fault(uint32_t code) {if(!fault)fault=code;}

static uint32_t rd(void *u,uint32_t o) { (void)u;return reg_read(o); }
static void wr(void *u,uint32_t o,uint32_t v) { (void)u;reg_write(o,v); }
static void fence(void *u) { (void)u;barrier(); }
/* Camera PDI cv32a6_rtos_v1 has cache disabled. A cached platform requires real
 * clean/invalidate hooks and must not use this explicit no-cache port. */
static void prepare(void *u,uint32_t a,uint32_t n,bool out) { (void)u;(void)a;(void)n;(void)out;barrier(); }
static void complete(void *u,uint32_t a,uint32_t n) { (void)u;(void)a;(void)n;barrier(); }
static bool attach(void *u) { (void)u;return true; } /* polling; MIE saved/disabled by startup */
static void detach(void *u) { (void)u; }
#include "capture_meta.h"
#include "native.h"
#include "native_owner.inc"
static neon_isp_awb_snapshot_t capture_awb_full __attribute__((section(".workspace")));
static bool capture_native_metadata(void)
{
 capture_awb_full.identity=capture_meta.archive.identity;
 capture_awb_full.columns=capture_meta.archive.columns;capture_awb_full.rows=capture_meta.archive.rows;
 capture_awb_full.global=capture_meta.archive.global;
 memcpy(capture_awb_full.zones,capture_meta.archive.zones,sizeof(capture_meta.archive.zones));
 native_log_t r;
 if(!native_measure_capture(&capture_meta.aec_archive,&capture_awb_full,&r))return false;
 capture_meta.values.red=r.red;capture_meta.values.blue=r.blue;capture_meta.values.cct=r.cct;
 capture_meta.values.luma=r.luma;capture_meta.values.target_q16=r.target_q16;
 capture_meta.values.target=r.target;capture_meta.values.lux=r.lux;
 capture_meta.values.lines=r.applied_lines;capture_meta.values.gain=r.applied_gain;
 capture_meta.values.shr=r.shr;capture_meta.values.pgc=r.pgc;capture_meta.values.dgain=r.dgain;
 capture_meta.values.status=r.status;
 return true;
}
static void pump(void);
static uint32_t sensor_mmio_read(void *u,uint32_t o) {(void)u;return *(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o);}
static void sensor_mmio_write(void *u,uint32_t o,uint32_t v) {(void)u;*(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o)=v;barrier();}
static uint32_t sensor_cycles(void *u) {(void)u;return cycles();}
static uint32_t sensor_frame(void *u) {(void)u;return reg_read(R(TUNE_NEXT_FRAME));}
static void sensor_service(void *u) {(void)u;pump();}
static void rgb_release(uint32_t slots)
{
 if(!slots)return;
 reg_write(R(CH2_ODMA_BUF_DONE),slots);barrier();
 if(reg_read(R(CH2_ODMA_BUF_DONE))&slots)return;
 if(!work.backend.stopping && !work.backend.faulted) {
  barrier();reg_write(R(CH2_ODMA_BUF_FREE),slots);barrier();
 }
}
static void pump(void)
{
 if(!started || returning) return;
 /* Never log here: pump is also called during binary UART transmission. */
 if(work.config.stats_capture_mask&4u) {
  neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,2,&work.stats,native_accept_stats,0);
  if(r==NEON_CAMERA_CANCELLED) {++native.fast_discard[2];r=NEON_CAMERA_NO_DATA;}
  if(r==NEON_CAMERA_OK) ++af_reads;
  else if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY) record_fault(0xF100u+(uint32_t)r);
 }
 neon_camera_result_t r=ops->poll(&work.backend,&work.observation);
 if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_PENDING) record_fault(0xF200u+(uint32_t)r);
 const neon_isp_session_observation_t *o=&work.observation;
 /* Check again after retired identities were read: a late sticky event must
  * be quarantined before running a candidate. Keep the backend's captured bits
  * as well, since poll may already have acknowledged those exact bits. */
 uint32_t framing=o->hardware.stream_error|reg_read(R(INPUT_STREAM_ERR));
 if(framing&0x1fu)native_framing_event(framing,reg_read(R(TUNE_NEXT_FRAME)));
 native_observe(o);
 last_errors=o->hardware.stream_error_seen;
 last_drops=o->hardware.stream_drops;
 if(o->flags&NEON_ISP_OBS_FAULT) record_fault(0xF300u);
 uint32_t release=0;
 for(unsigned i=0;i<o->output_count;++i) {
  uint32_t slot=o->outputs[i].slot;
  const neon_isp_frame_identity_t *id=&o->outputs[i].identity;
  ++frames;last_frame=id->ingress_frame;last_profile=id->profile_id;
  /* Debug capture accepts retired output with framing history. Hardware has
   * already performed MAS framing repair; metadata and fatal-fault checks stay.
   * stream_errors is cumulative history, not proof this particular frame failed. */
  bool capture_ready=(id->valid&(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE))==(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE) && !fault;
  capture_ready=capture_ready && sensor_feedback(&native.sensor,id->ingress_frame,0);
  if(want_snapshot && !snapshot_found && capture_ready) {
   snapshot_slot=slot;snapshot_found=true;held|=1u<<slot;
   archive_frame=id->ingress_frame;archive_profile=id->profile_id;
   archive_stream_errors=id->stream_errors;
   archive_identity_valid=id->valid;
  } else release|=1u<<slot;
 }
 release|=work.backend.published&~held;
 if(release && !work.backend.stopping) {
  r=ops->release_outputs(&work.backend,release);
  if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_BUSY) record_fault(0xF400u+(uint32_t)r);
 }
 /* Retirement metadata is published with DONE for all enabled channels. Keep
  * only the matching RGB slot; all other CH2 slots remain available to DMA. */
 uint32_t rgb_done=reg_read(R(CH2_ODMA_BUF_DONE))&15u;
 for(unsigned i=0;i<4;++i)if((rgb_done&~rgb_held)&(1u<<i)) {
  uint32_t frame=reg_read(R(TUNE_CH2_BUF0_FRAME)+4u*i);
  uint32_t profile=reg_read(R(TUNE_CH2_BUF0_PROFILE)+4u*i);
  if(snapshot_found && !rgb_snapshot_found && (want_snapshot || held) &&
     frame==archive_frame && profile==archive_profile && !fault) {
   rgb_snapshot_slot=i;rgb_snapshot_found=true;rgb_held=1u<<i;
  }
 }
 rgb_release(rgb_done&~rgb_held);
 if(capture_meta.collecting)capture_drain();
 capture_match();
 if(!capture_meta.collecting)native_drain();
 native_worker();
}
static void wait_ingress_ready(void)
{
 uint32_t t=cycles();
 while(!work.observation.hardware.ingress_ready && !fault && cycles()-t<2u*CPU_HZ)pump();
 if(!work.observation.hardware.ingress_ready && !fault)record_fault(0xF900u);
}
static void status(void)
{
 /* Freeze all pipeline diagnostics before the first UART byte. UART service
  * may call pump(), release buffers and advance frame/ownership registers. */
 static const struct {const char *name;uint32_t offset;} diagnostic[] = {
  {"OUTPUT_ENABLE",R(OUTPUT_ENABLE)},
  {"COMMON_STATUS",R(COMMON_STATUS)},
  {"DMA_STAT",R(DMA_STAT)},
  {"INPUT_STREAM_FRAMES",R(INPUT_STREAM_FRAME_COUNT)},
  {"ODMA_FRAME_COUNT",R(ODMA_FRAME_COUNT)},
  {"ODMA_BUF_FREE",R(ODMA_BUF_FREE)},
  {"ODMA_BUF_DONE",R(ODMA_BUF_DONE)},
  {"CH2_ODMA_BUF_FREE",R(CH2_ODMA_BUF_FREE)},
  {"CH2_ODMA_BUF_DONE",R(CH2_ODMA_BUF_DONE)},
  {"CH2_RESIZER_CTRL",R(CH2_RESIZER_CTRL)},
  {"CH2_CROP_CTRL",R(CH2_CROP_CTRL)},
  {"CH2_CROP_ORIGIN",R(CH2_CROP_ORIGIN)},
  {"CH2_CROP_SIZE",R(CH2_CROP_SIZE)},
  {"DMA_CTRL",R(DMA_CTRL)},
  {"CH1_RESIZER_CTRL",R(CH1_RESIZER_CTRL)},
  {"CH1_CROP_CTRL",R(CH1_CROP_CTRL)},
  {"CH1_CROP_ORIGIN",R(CH1_CROP_ORIGIN)},
  {"CH1_CROP_SIZE",R(CH1_CROP_SIZE)},
  {"CH1_GEOMETRY_STATUS",R(CH1_GEOMETRY_STATUS)},
  {"CH1_RESIZER_OUT_W",R(CH1_RESIZER_OUT_W)},
  {"CH1_RESIZER_OUT_H",R(CH1_RESIZER_OUT_H)},
  {"CH1_RESIZER_STATUS",R(CH1_RESIZER_STATUS)},
  {"CH1_ODMA_BUF_FREE",R(CH1_ODMA_BUF_FREE)},
  {"CH1_ODMA_BUF_DONE",R(CH1_ODMA_BUF_DONE)},
  {"CH1_ODMA_FRAME_COUNT",R(CH1_ODMA_FRAME_COUNT)},
  {"CH2_GEOMETRY_STATUS",R(CH2_GEOMETRY_STATUS)},
  {"CH2_RESIZER_OUT_W",R(CH2_RESIZER_OUT_W)},
  {"CH2_RESIZER_OUT_H",R(CH2_RESIZER_OUT_H)},
  {"CH2_RESIZER_STATUS",R(CH2_RESIZER_STATUS)},
  {"CH2_FRAME_COUNT",R(CH2_ODMA_FRAME_COUNT)},
  {"TUNE_STATUS",R(TUNE_STATUS)},
  {"TUNE_ERROR",R(TUNE_ERROR)},
  {"TUNE_CAPS",R(TUNE_CAPS)},
  {"RECOVERY",R(COMMON_RECOVERY_STATUS)},
  {"BPC_CTRL",R(BPC_CTRL)},
  {"LSC_MESH_NODES",R(LSC_MESH_NODES)},
  {"LSC_PROFILE_STATUS",R(LSC_PROFILE_STATUS)},
  {"LSC_PROFILE_SEL",R(LSC_PROFILE_SEL)},
  {"LSC_LOAD_STATUS",R(LSC_LOAD_STATUS)},
 };
 uint32_t values[sizeof(diagnostic)/sizeof(diagnostic[0])];
 for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i)values[i]=reg_read(diagnostic[i].offset);
 /* Read before UART output can call pump() and advance the backend. */
 const uint32_t dma_error=reg_read(R(DMA_ERR));
 const uint32_t lsc_error=reg_read(R(LSC_ERROR));
 const uint32_t ee_status=reg_read(R(EE_STATUS));
 const uint32_t tune_active_id=reg_read(R(TUNE_ACTIVE_ID));
 native_status();
 log_hex("APP_FRAMES",frames);log_hex("INGRESS_FRAME",last_frame);
 log_hex("ACTIVE_PROFILE",last_profile);log_hex("STREAM_ERROR_SEEN",last_errors);
 log_hex("STREAM_DROPS",last_drops);log_hex("AF_LEASES_READ",af_reads);
 log_hex("FAULT",fault);
 for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i)log_hex(diagnostic[i].name,values[i]);
 log_hex("PROFILE_LOAD_STAGE",work.observation.hardware.profile_load_stage);
 log_hex("DMA_ERR",dma_error);log_hex("LSC_ERROR",lsc_error);
 log_hex("EE_STATUS",ee_status);log_hex("TUNE_ACTIVE_ID",tune_active_id);
}
static bool wait_recovery(uint32_t previous,bool new_request)
{
 uint32_t t=cycles();
 do {
  uint32_t s=reg_read(R(COMMON_RECOVERY_STATUS));
  if(!(s&M(COMMON_RECOVERY_STATUS_BUSY)) && (!new_request ||
     ((s&M(COMMON_RECOVERY_STATUS_DONE)) && reg_read(R(COMMON_RECOVERY_SEQUENCE))==previous+1u))) return true;
 } while(cycles()-t<2u*CPU_HZ);
 return false;
}
static bool takeover(void)
{
 /* run app synchronously suspends the resident owner. Common-scope recovery
  * is explicit at this ownership handoff, never a timeout escalation. MAS 9.9.8
  * requires BUSY=0 and a new sequence/DONE before touching input-domain CSRs. */
 if(!wait_recovery(0,false)) return false;
 uint32_t seq=reg_read(R(COMMON_RECOVERY_SEQUENCE));
 reg_write(R(COMMON_CTRL),M(COMMON_CTRL_SOFT_RST));
 if(!wait_recovery(seq,true)) return false;
 reg_write(R(COMMON_RECOVERY_STATUS),M(COMMON_RECOVERY_STATUS_DONE));
 reg_write(R(DMA_CTRL),0);reg_write(R(COMMON_CTRL),0);
 reg_write(R(TUNE_MODE),0);reg_write(R(LSC_CTRL),0);
 barrier();
 if(reg_read(R(LSC_LOAD_STATUS))&M(LSC_LOAD_STATUS_LOAD_BUSY))
  reg_write(R(LSC_LOAD_CTRL),M(LSC_LOAD_CTRL_LOAD_ABORT));
 uint32_t t=cycles();
 while((reg_read(R(LSC_LOAD_STATUS))&M(LSC_LOAD_STATUS_LOAD_BUSY)) ||
       (reg_read(R(LSC_PROFILE_STATUS))&M(LSC_PROFILE_STATUS_PREP_BUSY)))
  if(cycles()-t>=2u*CPU_HZ)return false;
 if(reg_read(R(TUNE_MODE)) || reg_read(R(DMA_CTRL)) ||
    (reg_read(R(COMMON_CTRL))&M(COMMON_CTRL_ISP_EN)) || reg_read(R(LSC_CTRL)))return false;
 const uint32_t regs[]={R(TUNE_ERROR),R(DMA_ERR),R(LSC_ERROR),R(EE_STATUS)};
 const uint32_t masks[]={FX1_ISP_TUNE_ERROR_W1C_MASK,FX1_ISP_DMA_ERR_W1C_MASK,
  FX1_ISP_LSC_ERROR_W1C_MASK,FX1_ISP_EE_STATUS_W1C_MASK};
 for(unsigned i=0;i<4;++i) {
  uint32_t flags=reg_read(regs[i])&masks[i];if(flags)reg_write(regs[i],flags);
 }
 barrier();
 for(unsigned i=0;i<4;++i)if(reg_read(regs[i])&masks[i])return false;
 return true;
}
static bool finish_return(void)
{
 if(!wait_recovery(return_sequence,true)) return false;
 reg_write(R(COMMON_RECOVERY_STATUS),M(COMMON_RECOVERY_STATUS_DONE));
 reg_write(R(TUNE_MODE),0);reg_write(R(DMA_CTRL),0);reg_write(R(COMMON_CTRL),0);
 if(started) ops->release(&work.backend,&work);
 started=false;held=rgb_held=0;returning=false;uart_service=0;return true;
}
static bool stop(void)
{
 if(returning) return finish_return();
 if(!started) {
  if(!wait_recovery(0,false)) return false;
  return_sequence=reg_read(R(COMMON_RECOVERY_SEQUENCE));returning=true;
  reg_write(R(COMMON_CTRL),M(COMMON_CTRL_SOFT_RST));
  return finish_return();
 }
 (void)ops->stop(&work.backend);
 uint32_t t=cycles();
 do {
  (void)ops->poll(&work.backend,&work.observation);
  rgb_held=0;rgb_release(reg_read(R(CH2_ODMA_BUF_DONE))&15u);
  uint32_t p=work.backend.published;
  if(p) (void)ops->release_outputs(&work.backend,p);
  if((work.observation.flags&NEON_ISP_OBS_DRAINED) && !work.backend.published &&
     !(reg_read(R(CH2_ODMA_BUF_DONE))&15u)) {
   /* Release profile/table pins before the resident reprograms legacy CSRs. */
   return_sequence=reg_read(R(COMMON_RECOVERY_SEQUENCE));returning=true;
   reg_write(R(COMMON_CTRL),M(COMMON_CTRL_SOFT_RST));
   return finish_return();
  }
 } while(cycles()-t<2u*CPU_HZ);
 return false; /* retain ownership; caller can retry, never resume resident */
}
static bool snapshot(void)
{
 if(fault || !started || work.backend.stopping) return false;
 archive_valid=false;snapshot_found=false;rgb_snapshot_found=false;rgb_held=0;want_snapshot=true;
 /* Release any previous failed capture before asking for another. */
 held=0;
 memset(capture_meta.recent,0,sizeof(capture_meta.recent));
 capture_meta.aec_head=0;capture_meta.head=0;capture_meta.matched=false;capture_meta.aec_matched=false;
 memset(capture_meta.aec_recent,0,sizeof(capture_meta.aec_recent));capture_meta.collecting=true;
 archive_context=work.profile.statistics.context;
 native_dump_begin(); /* serialize capture stats independently of the cadence/pending profile */
 uint32_t t=cycles();
 while((!snapshot_found || !rgb_snapshot_found) && !fault && cycles()-t<2u*CPU_HZ) pump();
 want_snapshot=false;
 if(snapshot_found && !fault && (work.config.stats_capture_mask&2u)) {
  uint32_t stats_start=cycles();
  while((!capture_meta.matched || !capture_meta.aec_matched) && !fault && cycles()-stats_start<CPU_HZ/2u)pump();
 }
 capture_meta.collecting=false;
 native_dump_end();
 if(!snapshot_found || !rgb_snapshot_found || !capture_meta.matched || !capture_meta.aec_matched || fault) {
  held=0;rgb_held=0;pump();return false;
 }
 if(!capture_native_metadata()) {held=0;rgb_held=0;pump();return false;}
 capture_meta.run_count=run_history.count;
 uint32_t src=OUTPUT_BASE+snapshot_slot*SLOT_BYTES;
 volatile uint32_t *dst=(volatile uint32_t *)(uintptr_t)ARCHIVE_BASE;
 const volatile uint32_t *yp=(const volatile uint32_t *)(uintptr_t)src;
 const volatile uint32_t *uv=(const volatile uint32_t *)(uintptr_t)(src+Y_DMA_BYTES);
 /* Preserve DONE ownership until the complete archive has been copied. Service
  * other retired slots between chunks; no source/IDMA disable during a dump. */
 copy_active_plane(dst,yp,HEIGHT,pump);
 copy_active_plane(dst+Y_BYTES/4u,uv,HEIGHT/2u,pump);
 copy_rgb((volatile uint32_t *)(uintptr_t)RGB_ARCHIVE_BASE,
  (const volatile uint32_t *)(uintptr_t)(RGB_OUTPUT_BASE+rgb_snapshot_slot*RGB_SLOT_BYTES),pump);
 barrier();
 rgb_held=0;
 held&=~(1u<<snapshot_slot);
 pump();
 if(fault) return false;
 archive_valid=true;
 text("ISP frame done size=" IMAGE_LABEL " NV12 frame=0x");hex(archive_frame);
 text(" profile=0x");hex(archive_profile);text(" archive=0x");hex(ARCHIVE_BASE);
 text(" framing_history=0x");hex(archive_stream_errors);
 if(archive_stream_errors) text(" warning=FRAMING_HISTORY");
 text("\r\n");
 return true;
}
static uint32_t crc_byte(uint32_t c,uint8_t b)
{
 c^=b;for(unsigned i=0;i<8;++i)c=(c>>1)^((c&1u)?0xEDB88320u:0u);return c;
}
static void dump(bool rgb)
{
 if(!archive_valid || fault) { text("IMAGE FAIL no valid app archive; use snap\r\n");return; }
 native_dump_begin();
 text(rgb?RGB_HEADER:NV12_HEADER);
 const volatile uint8_t *p=(const volatile uint8_t *)(uintptr_t)(rgb?RGB_ARCHIVE_BASE:ARCHIVE_BASE);
 uint32_t count=rgb?RGB_BYTES:FRAME_BYTES,crc=0xFFFFFFFFu;
 for(uint32_t i=0;i<count;++i) {
  uint8_t value=p[i];uart_put(value);crc=crc_byte(crc,value);
  if(!(i&127u)) pump(); /* <=11.2 ms UART spacing at 115200, four output slots */
 }
 text(rgb?"\r\nRGB CRC32 0x":"\r\nNV12 CRC32 0x");hex(~crc);text("\r\n");
 native_dump_end();
}
static void help(void)
{
 text("CAMERA READY: snap | dump nv12 | dump rgb | dump meta | status | log on | log off | exit | help\r\n");
}
int main(void)
{
 text("FX1 ISP NATIVE SENSOR AEC UART APP\r\n");
 text(IMAGE_LABEL " RAW10 RGGB STREAM INPUT_PAD; cadence=8; IMX274 AXI IIC feedback, delay >=2 ingress frames\r\n");
 text("IQ SHA256 ");text(IQ_SOURCE_SHA);text("\r\n");
 text("Sensor exposure/gain writes only; no CSI/PHY/GPIO/stream-start configuration.\r\n");
 log_hex("ISP_VERSION",reg_read(R(COMMON_VER_ID)));
 fpga_profile(&work.profile);
 if(!native_init(&native.algorithm,&work.profile)) {text("NATIVE PACKAGE CONTRACT FAIL\r\n");return 4;}
 native.next_id=1;logging=false;
 text("AEC uses package Lux curve, histogram and startup controls\r\n");
 log_hex("AEC_TUNING_TARGET",native.algorithm.package.tuning.ae_target_luma);
 log_hex("AEC_HISTOGRAM_ENABLED",native.algorithm.package.tuning.aec_extended.histogram_enabled);
 log_hex("AEC_STARTUP_ENABLED",native.algorithm.package.tuning.aec_extended.startup_enabled);
 log_hex("AEC_STARTUP_EI_Q16",(uint32_t)native.algorithm.package.tuning.aec_extended.start_exposure_index_q16_16);
 log_hex("AEC_STARTUP_TARGET",native.algorithm.target);
 log_hex("TEST_STARTUP_LINES",native.algorithm.initial.exposure_lines);
 log_hex("STARTUP_NATIVE_GAIN_Q8",native.algorithm.startup_native_gain);
 log_hex("TEST_STARTUP_EI_Q16",(uint32_t)native.algorithm.startup_ei);
 text("AWB ROI=16x1 whole-zone strips; AEC scalar thresholds strict; AWB cell limits inclusive\r\n");
 log_hex("AEC_UE",work.profile.statistics.ae_ue);log_hex("AEC_OE",work.profile.statistics.ae_oe);
 log_hex("AWB_UE",work.profile.statistics.awb_ue);log_hex("AWB_OE",work.profile.statistics.awb_oe);
 text("IQ native BLC/WB/CCM/LSC/Gamma/NR2D/EE/BPC; gain-only NR2D/EE/BPC loaded at startup\r\n");
 text("IQ=compiled tuning; gain=delayed sensor feedback; CNF legacy parameters=metadata, GF_EPS=explicit MAS; RAW10 RGGB 1920x1080\r\n");
 text("CCT startup is not measured; IIC ACK + delay model is not sensor readback proof\r\n");
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,
  .y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.dma_alignment=16,.raw_depth=10,.bayer_pattern=0,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.stream_drop=true,
  .stats_capture_mask=work.profile.statistics.engines};
 for(unsigned i=0;i<4;++i) {
  work.config.outputs[i].y=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES,Y_DMA_BYTES};
  work.config.outputs[i].uv=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES+Y_DMA_BYTES,UV_DMA_BYTES};
 }
 if(!fx1_isp_iq_valid(&work.profile) || !fx1_isp_iq_geometry(&work.profile,&work.config)) { text("Invalid fixed profile\r\n");return 1; }
 /* Reject an incompatible PDI before issuing takeover recovery. */
 if(reg_read(R(COMMON_VER_ID))!=FX1_ISP_COMMON_VER_ID_RESET || reg_read(R(TUNE_ID))!=FX1_ISP_TUNE_ID_RESET) {
  text("Unsupported ISP/TUNE revision\r\n");return 2;
 }
 bool took=takeover();
 if(!took) record_fault(0xF500u);
 ops=fx1_isp_backend_ops();
 fx1_isp_backend_port_t port={.io={0,rd,wr,fence},.prepare=prepare,.complete=complete,.attach=attach,.detach=detach};
 if(fx1_isp_backend_init(&work.backend,&port)!=NEON_CAMERA_OK) record_fault(0xF600u);
 work.backend.ch1_only=true;work.backend.ch2_rgb=true;
 if(took && !fault) {
  neon_camera_result_t r=ops->claim(&work.backend,&work);
  if(r==NEON_CAMERA_OK) {
   neon_isp_session_profile_t profile={&work.profile,sizeof(work.profile),1};
   r=ops->begin(&work.backend,&work.config,&profile);
   if(r==NEON_CAMERA_PENDING || r==NEON_CAMERA_OK) {started=true;uart_service=pump;}
   else { record_fault(0xF700u+(uint32_t)r);ops->release(&work.backend,&work); }
  } else record_fault(0xF800u+(uint32_t)r);
 }
 if(!fault) wait_ingress_ready();
 if(!fault) {
  sensor_io_t io={.read=sensor_mmio_read,.write=sensor_mmio_write,.cycles=sensor_cycles,
   .frame=sensor_frame,.service=sensor_service,.cpu_hz=CPU_HZ};
  if(!native_sensor_boot(&io)) {text("SENSOR TIMING CONTRACT FAIL\r\n");record_fault(0xFC10u);}
  else {
   log_hex("SENSOR_TIMING_MODE",IMX274_TIMING_MODE);log_hex("SENSOR_HMAX",IMX274_HMAX);log_hex("SENSOR_VMAX",IMX274_VMAX);
   log_hex("SENSOR_SVR",IMX274_SVR);log_hex("SENSOR_HMAX_CLK_HZ",IMX274_HMAX_CLK_HZ);
   native_log_t startup=native.latest;
   text("SENSOR_STARTUP_SYNC (no AEC stats yet)\r\n");native_print_record(&startup);
  }
 }
 if(fault) { text("APP INIT FAILED; use status or exit (drain required)\r\n");status(); }
 else help();
 char command[40];unsigned n=0;bool overflow=false;
 uint32_t last_log=cycles(),reported_fault=fault;
 for(;;) {
  pump();
  native_emit_log();
  int ch=uart_get();
  if(ch=='\r' || ch=='\n') {
   if(overflow) text("Command too long\r\n");
   else if(n) {
    command[n]=0;
    if(!strcmp(command,"help")) { if(fault)text("APP FAULT; use status or exit\r\n");else help(); }
    else if(!strcmp(command,"status")) status();
    else if(!strcmp(command,"snap")) { if(!snapshot()) {text("SNAP FAIL timeout or stream fault\r\n");status();} }
    else if(!strcmp(command,"dump rgb")) dump(true);
    else if(!strcmp(command,"dump nv12")) dump(false);
    else if(!strcmp(command,"dump meta")) {
     native_dump_begin();
     dump_metadata();
     native_dump_end();
    }
    else if(!strcmp(command,"log on")) { logging=true;text("LOG ON\r\n"); }
    else if(!strcmp(command,"log off")) { logging=false;text("LOG OFF\r\n"); }
    else if(!strcmp(command,"exit")) {
     if(stop()) {text("APP STOPPED; returning to resident\r\n");return fault?3:0;}
     text("STOP TIMEOUT; ownership retained; retry exit after DDR responds\r\n");
    } else text("Unknown command; use help\r\n");
   }
   n=0;overflow=false;
  } else if(ch>=0) {
   if(ch==8 || ch==127) { if(n)--n; }
   else if(n<sizeof(command)-1u) command[n++]=(char)ch;
   else overflow=true;
  }
  if(fault!=reported_fault) {log_hex("APP FAULT",fault);reported_fault=fault;}
  if(logging && cycles()-last_log>=CPU_HZ) {status();last_log=cycles();}
 }
}
