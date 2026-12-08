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
static uint32_t held, snapshot_slot;
static bool started, want_snapshot, snapshot_found, archive_valid, returning;
static uint32_t return_sequence;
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
#ifdef NATIVE_TEST
#include "native.h"
#include "native_owner.inc"
static void pump(void);
static uint32_t sensor_mmio_read(void *u,uint32_t o) {(void)u;return *(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o);}
static void sensor_mmio_write(void *u,uint32_t o,uint32_t v) {(void)u;*(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o)=v;barrier();}
static uint32_t sensor_cycles(void *u) {(void)u;return cycles();}
static uint32_t sensor_frame(void *u) {(void)u;return reg_read(R(TUNE_NEXT_FRAME));}
static void sensor_service(void *u) {(void)u;pump();}
#endif
static void pump(void)
{
 if(!started || returning) return;
 /* Never log here: pump is also called during binary UART transmission. */
 if(work.config.stats_capture_mask&4u) {
#ifdef NATIVE_TEST
  neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,2,&work.stats,native_accept_stats,0);
  if(r==NEON_CAMERA_CANCELLED) {++native.fast_discard[2];r=NEON_CAMERA_NO_DATA;}
#else
  neon_camera_result_t r=ops->read_stats(&work.backend,2,&work.stats);
#endif
  if(r==NEON_CAMERA_OK) ++af_reads;
  else if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY) fault=0xF100u+(uint32_t)r;
 }
 neon_camera_result_t r=ops->poll(&work.backend,&work.observation);
 if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_PENDING) fault=0xF200u+(uint32_t)r;
 const neon_isp_session_observation_t *o=&work.observation;
#ifdef NATIVE_TEST
 /* Check again after retired identities were read: a late sticky event must
  * be quarantined before running a candidate. Keep the backend's captured bits
  * as well, since poll may already have acknowledged those exact bits. */
 uint32_t framing=o->hardware.stream_error|reg_read(R(INPUT_STREAM_ERR));
 if(framing&0x1fu)native_framing_event(framing,reg_read(R(TUNE_NEXT_FRAME)));
 native_observe(o);
#endif
 last_errors=o->hardware.stream_error_seen;
 last_drops=o->hardware.stream_drops;
 if(o->flags&NEON_ISP_OBS_FAULT) fault=0xF300u;
 uint32_t release=0;
 for(unsigned i=0;i<o->output_count;++i) {
  uint32_t slot=o->outputs[i].slot;
  const neon_isp_frame_identity_t *id=&o->outputs[i].identity;
  ++frames;last_frame=id->ingress_frame;last_profile=id->profile_id;
  /* Debug capture accepts retired output with framing history. Hardware has
   * already performed MAS framing repair; metadata and fatal-fault checks stay.
   * stream_errors is cumulative history, not proof this particular frame failed. */
  bool capture_ready=(id->valid&(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE))==(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE) && !fault;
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
  if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_BUSY) fault=0xF400u+(uint32_t)r;
 }
#ifdef NATIVE_TEST
 if(capture_meta.collecting)capture_drain();
#else
 capture_drain();
#endif
 capture_match();
#ifdef NATIVE_TEST
 if(capture_meta.collecting)native_drain_engines(1u);else native_drain();
 native_worker();
#endif
}
static void status(void)
{
#ifdef NATIVE_TEST
 /* Read before UART output can call pump() and advance the backend. */
 const uint32_t dma_error=reg_read(R(DMA_ERR));
 const uint32_t lsc_error=reg_read(R(LSC_ERROR));
 const uint32_t ee_status=reg_read(R(EE_STATUS));
 const uint32_t tune_active_id=reg_read(R(TUNE_ACTIVE_ID));
 native_status();
#endif
 log_hex("APP_FRAMES",frames);log_hex("INGRESS_FRAME",last_frame);
 log_hex("ACTIVE_PROFILE",last_profile);log_hex("STREAM_ERROR_SEEN",last_errors);
 log_hex("STREAM_DROPS",last_drops);log_hex("AF_LEASES_READ",af_reads);
 log_hex("FAULT",fault);log_hex("DMA_CTRL",reg_read(R(DMA_CTRL)));
 log_hex("TUNE_STATUS",reg_read(R(TUNE_STATUS)));log_hex("TUNE_ERROR",reg_read(R(TUNE_ERROR)));
 log_hex("TUNE_CAPS",reg_read(R(TUNE_CAPS)));log_hex("RECOVERY",reg_read(R(COMMON_RECOVERY_STATUS)));
 log_hex("PROFILE_LOAD_STAGE",work.observation.hardware.profile_load_stage);
#ifdef NATIVE_TEST
 log_hex("DMA_ERR",dma_error);log_hex("LSC_ERROR",lsc_error);
 log_hex("EE_STATUS",ee_status);log_hex("TUNE_ACTIVE_ID",tune_active_id);
 log_hex("BPC_CTRL",reg_read(R(BPC_CTRL)));
#endif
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
 reg_write(R(TUNE_MODE),0);
 return true;
}
static bool finish_return(void)
{
 if(!wait_recovery(return_sequence,true)) return false;
 reg_write(R(COMMON_RECOVERY_STATUS),M(COMMON_RECOVERY_STATUS_DONE));
 reg_write(R(TUNE_MODE),0);reg_write(R(DMA_CTRL),0);reg_write(R(COMMON_CTRL),0);
 if(started) ops->release(&work.backend,&work);
 started=false;held=0;returning=false;uart_service=0;return true;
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
  uint32_t p=work.backend.published;
  if(p) (void)ops->release_outputs(&work.backend,p);
  if((work.observation.flags&NEON_ISP_OBS_DRAINED) && !work.backend.published) {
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
 archive_valid=false;snapshot_found=false;want_snapshot=true;
 memset(capture_meta.recent,0,sizeof(capture_meta.recent));
 capture_meta.head=0;capture_meta.matched=false;capture_meta.collecting=true;
 archive_context=work.profile.statistics.context;
#ifdef NATIVE_TEST
 native_dump_begin(); /* serialize capture stats independently of the cadence/pending profile */
#endif
 uint32_t t=cycles();
 while(!snapshot_found && !fault && cycles()-t<2u*CPU_HZ) pump();
 want_snapshot=false;
 if(snapshot_found && !fault && (work.config.stats_capture_mask&2u)) {
  uint32_t stats_start=cycles();
  while(!capture_meta.matched && !fault && cycles()-stats_start<CPU_HZ/2u)pump();
 }
 capture_meta.collecting=false;
#ifdef NATIVE_TEST
 native_dump_end();
#endif
 if(!snapshot_found || fault) return false;
 uint32_t src=OUTPUT_BASE+snapshot_slot*SLOT_BYTES;
 volatile uint32_t *dst=(volatile uint32_t *)(uintptr_t)ARCHIVE_BASE;
 const volatile uint32_t *yp=(const volatile uint32_t *)(uintptr_t)src;
 const volatile uint32_t *uv=(const volatile uint32_t *)(uintptr_t)(src+Y_DMA_BYTES);
 /* Preserve DONE ownership until the complete archive has been copied. Service
  * other retired slots between chunks; no source/IDMA disable during a dump. */
 copy_active_plane(dst,yp,HEIGHT,pump);
 copy_active_plane(dst+Y_BYTES/4u,uv,HEIGHT/2u,pump);
 barrier();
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
static void dump(bool thumb)
{
 if(!archive_valid || fault) { text("THUMB FAIL no valid app archive; use snap\r\n");return; }
#ifdef NATIVE_TEST
 native_dump_begin();
#endif
 text(thumb?"THUMB 320 180 57600\r\n":NV12_HEADER);
 const volatile uint8_t *p=(const volatile uint8_t *)(uintptr_t)ARCHIVE_BASE;
 uint32_t count=thumb?57600u:FRAME_BYTES,crc=0xFFFFFFFFu;
 for(uint32_t i=0;i<count;++i) {
  uint32_t at=thumb?thumbnail_offset(i):i;
  uint8_t value=p[at];uart_put(value);crc=crc_byte(crc,value);
  if(!(i&127u)) pump(); /* <=11.2 ms UART spacing at 115200, four output slots */
 }
 text(thumb?"\r\nTHUMB CRC32 0x":"\r\nNV12 CRC32 0x");hex(~crc);text("\r\n");
#ifdef NATIVE_TEST
 native_dump_end();
#endif
}
static void help(void)
{
 text("CAMERA READY: snap | dump thumb | dump nv12 | dump meta | status | log on | log off | exit | help\r\n");
}
int main(void)
{
#ifdef NATIVE_TEST
 text("FX1 ISP NATIVE SENSOR AEC UART APP\r\n");
 text(IMAGE_LABEL " RAW10 RGGB STREAM INPUT_PAD; cadence=8; IMX274 AXI IIC feedback, delay >=2 ingress frames\r\n");
#else
 text("FX1 ISP FIXED PROFILE UART APP\r\n");
 text(IMAGE_LABEL " RAW10 RGGB STREAM INPUT_PAD -> NV12; AEC=OFF AWB=OFF IQ_INTERPOLATION=OFF\r\n");
#endif
 text("IQ SHA256 ");text(IQ_SOURCE_SHA);text("\r\n");
#ifdef NATIVE_TEST
 text("Sensor exposure/gain writes only; no CSI/PHY/GPIO/stream-start configuration.\r\n");
#else
 text("No CSI/PHY/sensor MMIO; upstream must already supply MAS-compliant stream.\r\n");
#endif
 log_hex("ISP_VERSION",reg_read(R(COMMON_VER_ID)));
 fpga_profile(&work.profile);
#ifdef NATIVE_TEST
 if(!native_init(&native.algorithm,&work.profile)) {text("NATIVE PACKAGE CONTRACT FAIL\r\n");return 4;}
 native.next_id=1;logging=false;
 text("AEC startup EI=200 target=50; initial controls will be written once to IMX274\r\n");
 log_hex("TEST_STARTUP_LINES",native.algorithm.initial.exposure_lines);
 log_hex("STARTUP_NATIVE_GAIN_Q8",native.algorithm.startup_native_gain);
 log_hex("TEST_STARTUP_EI_Q16",(uint32_t)native.algorithm.startup_ei);
 if(native.algorithm.startup_native_gain!=256)text("WARNING native EI conversion gain differs from ASSUMED 1x\r\n");
 text("AWB ROI=16x1 whole-zone strips; AEC scalar thresholds=96/3744 strict; AWB cell limits=96/3744 inclusive\r\n");
 text("IQ native BLC/WB/CCM/LSC/Gamma/NR2D/EE/BPC; gain-only NR2D/EE/BPC loaded at startup\r\n");
 text("IQ gain=delay-gated sensor feedback; CNF SDK off -> off, legacy enabled -> csrw MAS; DG/GTM/CSC=csrw/defaults; geometry=board\r\n");
 text("CCT startup is not measured; IIC ACK + delay model is not sensor readback proof\r\n");
#endif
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
 if(!took) fault=0xF500u;
 ops=fx1_isp_backend_ops();
 fx1_isp_backend_port_t port={.io={0,rd,wr,fence},.prepare=prepare,.complete=complete,.attach=attach,.detach=detach};
 if(fx1_isp_backend_init(&work.backend,&port)!=NEON_CAMERA_OK) fault=0xF600u;
 if(took && !fault) {
  neon_camera_result_t r=ops->claim(&work.backend,&work);
  if(r==NEON_CAMERA_OK) {
   neon_isp_session_profile_t profile={&work.profile,sizeof(work.profile),1};
   r=ops->begin(&work.backend,&work.config,&profile);
   if(r==NEON_CAMERA_PENDING || r==NEON_CAMERA_OK) {started=true;uart_service=pump;}
   else { fault=0xF700u+(uint32_t)r;ops->release(&work.backend,&work); }
  } else fault=0xF800u+(uint32_t)r;
 }
 if(!fault) {
  uint32_t t=cycles();
  while(!work.observation.hardware.ingress_ready && !fault && cycles()-t<2u*CPU_HZ) pump();
  if(!work.observation.hardware.ingress_ready) fault=0xF900u;
 }
#ifdef NATIVE_TEST
 if(!fault) {
  sensor_io_t io={.read=sensor_mmio_read,.write=sensor_mmio_write,.cycles=sensor_cycles,
   .frame=sensor_frame,.service=sensor_service,.cpu_hz=CPU_HZ};
  if(!native_sensor_boot(&io)) {text("SENSOR TIMING CONTRACT FAIL\r\n");fault=0xFC10u;}
  else {
   log_hex("SENSOR_TIMING_MODE",IMX274_TIMING_MODE);log_hex("SENSOR_HMAX",IMX274_HMAX);log_hex("SENSOR_VMAX",IMX274_VMAX);
   log_hex("SENSOR_SVR",IMX274_SVR);log_hex("SENSOR_HMAX_CLK_HZ",IMX274_HMAX_CLK_HZ);
   native_log_t startup=native.latest;
   text("SENSOR_STARTUP_SYNC (no AEC stats yet)\r\n");native_print_record(&startup);
  }
 }
#endif
 if(fault) { text("APP INIT FAILED; use status or exit (drain required)\r\n");status(); }
 else help();
 char command[40];unsigned n=0;bool overflow=false;
#ifndef NATIVE_TEST
 bool logging=false;
#endif
 uint32_t last_log=cycles(),reported_fault=fault;
 for(;;) {
  pump();
#ifdef NATIVE_TEST
  native_emit_log();
#endif
  int ch=uart_get();
  if(ch=='\r' || ch=='\n') {
   if(overflow) text("Command too long\r\n");
   else if(n) {
    command[n]=0;
    if(!strcmp(command,"help")) { if(fault)text("APP FAULT; use status or exit\r\n");else help(); }
    else if(!strcmp(command,"status")) status();
    else if(!strcmp(command,"snap")) { if(!snapshot()) {text("SNAP FAIL timeout or stream fault\r\n");status();} }
    else if(!strcmp(command,"dump thumb")) dump(true);
    else if(!strcmp(command,"dump nv12")) dump(false);
    else if(!strcmp(command,"dump meta")) {
#ifdef NATIVE_TEST
     native_dump_begin();
#endif
     dump_metadata();
#ifdef NATIVE_TEST
     native_dump_end();
#endif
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
