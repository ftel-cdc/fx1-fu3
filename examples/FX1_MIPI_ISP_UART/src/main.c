/* Standalone IMX274 -> CSI Stream -> ISP polling owner. */
#include <string.h>
#include "port.h"
#include "mipi_link.h"
#include "imx274_init.h"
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
extern void mipi_profile(fx1_isp_profile_t *);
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
static uint32_t rgb_pending_frame, rgb_pending_profile;
static bool rgb_snapshot_found;
static bool started, want_snapshot, snapshot_found, archive_valid, returning;
static uint32_t return_sequence;
static bool use_tpg,sensor_streaming,sensor_owned,logging;
static uint32_t rgb_release_pending;
static struct {
 uint32_t last_cycle,max_dma_gap_us,wait_free_events,early_sof_events;
 uint32_t dma_latched,stream_latched;
 uint32_t max_dma_gap_site,max_dma_gap_frame,wait_free_first_frame,wait_free_first_site;
 uint32_t max_poll_us,max_drain_us,max_apply_us;
 bool have_cycle;
} dma_metrics;
static void dma_service(void);
static uint32_t dma_gap_tag=1;
static void dma_site(uint32_t site) {dma_gap_tag=site;}
static volatile bool keep_resident=MIPI_KEEP_RESIDENT; /* Temporary live bring-up; retain normal path. */
#define SLOT_LOG_CAP 64u
typedef struct { uint32_t frame; uint8_t ch, slot; } slot_event_t;
static struct {
 slot_event_t q[SLOT_LOG_CAP];
 uint32_t head, tail;
 uint32_t ch1_cnt, ch2_cnt;
} mon __attribute__((section(".workspace")));
static void mon_push(uint8_t ch,uint32_t frame,uint8_t slot)
{
 if(ch==1u) ++mon.ch1_cnt; else ++mon.ch2_cnt;
 if(logging && mon.head-mon.tail<SLOT_LOG_CAP)
  mon.q[mon.head++&(SLOT_LOG_CAP-1u)]=(slot_event_t){.frame=frame,.ch=ch,.slot=slot};
}
static void mon_emit(void)
{
 if(!logging) {mon.tail=mon.head;return;}
 while(mon.tail!=mon.head) {
  slot_event_t e=mon.q[mon.tail++&(SLOT_LOG_CAP-1u)];
  uint32_t addr=(e.ch==1u)?(OUTPUT_BASE+(uint32_t)e.slot*SLOT_BYTES)
                          :(RGB_OUTPUT_BASE+(uint32_t)e.slot*RGB_SLOT_BYTES);
  text(e.ch==1u?"CH1 f=":"CH2 f=");dec(e.frame);
  text(" slot=");dec(e.slot);
  text(" @0x");hex(addr);text("\r\n");
 }
}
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
 if(use_tpg) {
  memset(&capture_meta.values,0,sizeof(capture_meta.values));
  capture_meta.values.status=SENSOR_NOT_ATTEMPTED;
  capture_meta.values.red=work.profile.iq.wb.gain_q8[0];capture_meta.values.blue=work.profile.iq.wb.gain_q8[2];
  return true; /* TPG has no sensor exposure/gain feedback or measured CCT. */
 }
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

static uint32_t sensor_mmio_read(void *u,uint32_t o) {(void)u;return *(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o);}
static void sensor_mmio_write(void *u,uint32_t o,uint32_t v) {(void)u;*(volatile uint32_t *)(uintptr_t)(IMX274_IIC_BASE+o)=v;barrier();}
static uint32_t sensor_cycles(void *u) {(void)u;return cycles();}
static uint32_t sensor_frame(void *u) {(void)u;return reg_read(R(TUNE_NEXT_FRAME));}
static void sensor_service(void *u) {(void)u;dma_service();}
static void rgb_release(uint32_t slots)
{
 if(!slots)return;
 reg_write(R(CH2_ODMA_BUF_DONE),slots);barrier();
 uint32_t remaining=reg_read(R(CH2_ODMA_BUF_DONE))&slots;
 uint32_t cleared=slots&~remaining;
 rgb_release_pending=(rgb_release_pending&~slots)|remaining;
 if(!work.backend.stopping && !work.backend.faulted) {
  if(cleared) {barrier();reg_write(R(CH2_ODMA_BUF_FREE),cleared);barrier();}
 }
}
static void dma_service(void)
{
 if(!started || returning) return;
 /* Never log here: dma_service is also called during binary UART transmission. */
 uint32_t now=cycles();
 if(!use_tpg) {
  if(dma_metrics.have_cycle) {
   uint32_t us=(now-dma_metrics.last_cycle)/100u;
   if(us>dma_metrics.max_dma_gap_us) {
    dma_metrics.max_dma_gap_us=us;dma_metrics.max_dma_gap_site=dma_gap_tag;dma_metrics.max_dma_gap_frame=frames;
   }
  }
  dma_metrics.last_cycle=now;dma_metrics.have_cycle=true;
 }
 /* Read before backend ACK/W1C; polling cannot count events hidden between samples. */
 uint32_t dma_before=reg_read(R(DMA_ERR)),stream_before=reg_read(R(INPUT_STREAM_ERR));
 uint32_t caller_site=dma_gap_tag;dma_gap_tag=DMA_SITE_POLL;
 uint32_t poll_start=cycles();
 neon_camera_result_t r=ops->poll(&work.backend,&work.observation);
 native_max_us(&dma_metrics.max_poll_us,cycles()-poll_start);
 if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_PENDING) record_fault(0xF200u+(uint32_t)r);
 const neon_isp_session_observation_t *o=&work.observation;
 uint32_t dma_after=reg_read(R(DMA_ERR)),stream_after=reg_read(R(INPUT_STREAM_ERR));
 if((dma_before|o->hardware.dma_error|dma_after)&4u&~dma_metrics.dma_latched) {
  if(!dma_metrics.wait_free_events) {
   dma_metrics.wait_free_first_frame=frames;
   dma_metrics.wait_free_first_site=(dma_before&4u)?caller_site:dma_gap_tag;
  }
  ++dma_metrics.wait_free_events;
 }
 if((stream_before|o->hardware.stream_error|stream_after)&2u&~dma_metrics.stream_latched)++dma_metrics.early_sof_events;
 dma_metrics.dma_latched=dma_after&4u;dma_metrics.stream_latched=stream_after&2u;
 /* Check again after retired identities were read: a late sticky event must
  * be quarantined before running a candidate. Keep the backend's captured bits
  * as well, since poll may already have acknowledged those exact bits. */
 uint32_t framing=stream_before|o->hardware.stream_error|stream_after;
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
  mon_push(1u,id->ingress_frame,(uint8_t)slot);
  /* Debug capture accepts retired output with framing history. Hardware has
   * already performed MAS framing repair; metadata and fatal-fault checks stay.
   * stream_errors is cumulative history, not proof this particular frame failed. */
  bool capture_ready=(id->valid&(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE))==(NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE) && !fault;
  if(!use_tpg) capture_ready=capture_ready && sensor_feedback(&native.sensor,id->ingress_frame,0);
  if(want_snapshot && !snapshot_found && capture_ready) {
   snapshot_slot=slot;snapshot_found=true;held|=1u<<slot;
   archive_frame=id->ingress_frame;archive_profile=id->profile_id;
   archive_stream_errors=id->stream_errors;
   archive_identity_valid=id->valid;
   if(rgb_held && rgb_pending_frame==archive_frame && rgb_pending_profile==archive_profile)
    rgb_snapshot_found=true;
  } else release|=1u<<slot;
 }
 release=(release|work.backend.published)&~held;
 if(release && !work.backend.stopping) {
  r=ops->release_outputs(&work.backend,release);
  if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_BUSY) record_fault(0xF400u+(uint32_t)r);
 }
 /* Retirement metadata is published with DONE for all enabled channels. Hold
  * at most one CH2 slot while snapping so CH2 finishing ahead of CH1 still pairs. */
 uint32_t rgb_done=reg_read(R(CH2_ODMA_BUF_DONE))&15u;
 if(!rgb_snapshot_found && !fault) {
  for(unsigned i=0;i<4;++i)if(rgb_done&(1u<<i)) {
   uint32_t frame=reg_read(R(TUNE_CH2_BUF0_FRAME)+4u*i);
   uint32_t profile=reg_read(R(TUNE_CH2_BUF0_PROFILE)+4u*i);
   if(snapshot_found && (want_snapshot || held)) {
    if(frame==archive_frame && profile==archive_profile) {
     rgb_snapshot_slot=i;rgb_snapshot_found=true;rgb_held=1u<<i;break;
    }
    if(want_snapshot && (int32_t)(frame-archive_frame)>0) {
     snapshot_found=false;held=0;
     capture_meta.matched=false;capture_meta.aec_matched=false;
     rgb_snapshot_slot=i;rgb_held=1u<<i;
     rgb_pending_frame=frame;rgb_pending_profile=profile;
    }
   } else if(want_snapshot) {
    if(!rgb_held || (int32_t)(frame-rgb_pending_frame)>0) {
     rgb_snapshot_slot=i;rgb_held=1u<<i;
     rgb_pending_frame=frame;rgb_pending_profile=profile;
    }
   }
  }
 }
 uint32_t rgb_retire=rgb_done&~rgb_held;
 for(unsigned i=0;i<4;++i)if((rgb_retire&~rgb_release_pending)&(1u<<i))
  mon_push(2u,reg_read(R(TUNE_CH2_BUF0_FRAME)+4u*i),(uint8_t)i);
 rgb_release((rgb_retire|rgb_release_pending)&~rgb_held);
 dma_gap_tag=caller_site;
}
static void uart_dma_service(void)
{
 uint32_t caller=dma_gap_tag;dma_gap_tag=DMA_SITE_UART;dma_service();dma_gap_tag=caller;
}
static void wait_ingress_ready(void)
{
 uint32_t t=cycles();
 while(!work.observation.hardware.ingress_ready && !fault && cycles()-t<2u*CPU_HZ)dma_service();
 if(!work.observation.hardware.ingress_ready && !fault)record_fault(0xF900u);
}
static void status(void)
{
 /* Freeze all pipeline diagnostics before the first UART byte. UART service
  * may call dma_service(), release buffers and advance frame/ownership registers. */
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
 /* Read before UART output can call dma_service() and advance the backend. */
 const native_timing_t timing=native.algorithm.timing;
 const uint32_t max_gap=dma_metrics.max_dma_gap_us,wait_free=dma_metrics.wait_free_events,early_sof=dma_metrics.early_sof_events;
 const uint32_t gap_site=dma_metrics.max_dma_gap_site,gap_frame=dma_metrics.max_dma_gap_frame;
 const uint32_t first_frame=dma_metrics.wait_free_first_frame,first_site=dma_metrics.wait_free_first_site;
 const uint32_t poll_us=dma_metrics.max_poll_us,drain_us=dma_metrics.max_drain_us,apply_us=dma_metrics.max_apply_us;
 const uint32_t pending_rgb=rgb_release_pending;
 const uint32_t dma_error=reg_read(R(DMA_ERR));
 const uint32_t lsc_error=reg_read(R(LSC_ERROR));
 const uint32_t ee_status=reg_read(R(EE_STATUS));
 const uint32_t tune_active_id=reg_read(R(TUNE_ACTIVE_ID));
 log_hex("MAX_DMA_GAP_SITE",gap_site);log_hex("MAX_DMA_GAP_FRAME",gap_frame);
 log_hex("WAIT_FREE_FIRST_FRAME",first_frame);log_hex("WAIT_FREE_FIRST_SITE",first_site);
 log_hex("MAX_POLL_US",poll_us);log_hex("MAX_DRAIN_US",drain_us);log_hex("MAX_APPLY_US",apply_us);
 log_hex("MAX_DMA_GAP_US",max_gap);log_hex("MAX_MAP_US",timing.max_map_us);
 log_hex("MAX_AE_US",timing.max_ae_us);log_hex("MAX_AWB_US",timing.max_awb_us);
 log_hex("MAX_IQ_US",timing.max_iq_us);log_hex("MAX_SENSOR_US",timing.max_sensor_us);
 log_hex("DMA_WAIT_FREE_EVENTS",wait_free);log_hex("EARLY_SOF_EVENTS",early_sof);
 log_hex("CH2_RELEASE_PENDING",pending_rgb);
 native_status();
 log_hex("APP_FRAMES",frames);log_hex("INGRESS_FRAME",last_frame);
 log_hex("ACTIVE_PROFILE",last_profile);log_hex("STREAM_ERROR_SEEN",last_errors);
 log_hex("STREAM_DROPS",last_drops);log_hex("AF_LEASES_READ",af_reads);
 log_hex("FAULT",fault);
 for(unsigned i=0;i<sizeof(values)/sizeof(values[0]);++i)log_hex(diagnostic[i].name,values[i]);
 log_hex("PROFILE_LOAD_STAGE",work.observation.hardware.profile_load_stage);
 log_hex("DMA_ERR",dma_error);log_hex("LSC_ERROR",lsc_error);
 log_hex("EE_STATUS",ee_status);log_hex("TUNE_ACTIVE_ID",tune_active_id);
 log_hex("IMX274_HMAX",IMX274_HMAX);log_hex("IMX274_VMAX",IMX274_VMAX);log_hex("IMX274_SVR",IMX274_SVR);
 text(use_tpg?"SOURCE TPG (sensor controls held)\r\n":"SOURCE LIVE\r\n");mipi_log_status();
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
 native.dumping=true;uart_service=0;
 /* Stop the producer before cutting CSI, then drain/recover the ISP owner. */
 if(sensor_owned || sensor_streaming) {
  if(!imx274_stream_off()) {text("IMX274_STREAM_OFF FAIL\r\n");return false;}
  sensor_owned=sensor_streaming=false;text("IMX274_STREAM_OFF OK\r\n");
 }
 if(mipi_stop()!=NEON_OK) {mipi_log_status();return false;}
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
 dma_gap_tag=DMA_SITE_SNAP;
 if(fault || !started || work.backend.stopping) return false;
 archive_valid=false;snapshot_found=false;rgb_snapshot_found=false;rgb_held=0;
 rgb_pending_frame=0;rgb_pending_profile=0;want_snapshot=false;
 native_dump_begin(); /* Pause 3A before clearing histories and servicing DMA. */
 capture_meta.collecting=false;
 /* Release any previous failed capture before asking for another. */
 held=0;
 memset(capture_meta.recent,0,sizeof(capture_meta.recent));
 dma_service();
 capture_meta.aec_head=0;capture_meta.head=0;capture_meta.matched=false;capture_meta.aec_matched=false;
 memset(capture_meta.aec_recent,0,sizeof(capture_meta.aec_recent));
 dma_service();
 capture_meta.collecting=true;want_snapshot=true;
 archive_context=work.profile.statistics.context;
 uint32_t t=cycles();
 while((!snapshot_found || !rgb_snapshot_found) && !fault && cycles()-t<2u*CPU_HZ) {dma_service();capture_drain();capture_match();}
 want_snapshot=false;
 if(snapshot_found && !fault && (work.config.stats_capture_mask&2u)) {
  uint32_t stats_start=cycles();
  while((!capture_meta.matched || !capture_meta.aec_matched) && !fault && cycles()-stats_start<CPU_HZ/2u) {dma_service();capture_drain();capture_match();}
 }
 capture_meta.collecting=false;
 if(!snapshot_found || !rgb_snapshot_found || !capture_meta.matched || !capture_meta.aec_matched || fault) {
  held=0;rgb_held=0;dma_service();native_dump_end();return false;
 }
 uint32_t src=OUTPUT_BASE+snapshot_slot*SLOT_BYTES;
 volatile uint32_t *dst=(volatile uint32_t *)(uintptr_t)ARCHIVE_BASE;
 const volatile uint32_t *yp=(const volatile uint32_t *)(uintptr_t)src;
 const volatile uint32_t *uv=(const volatile uint32_t *)(uintptr_t)(src+Y_DMA_BYTES);
 /* Preserve DONE ownership until the complete archive has been copied. Service
  * other retired slots between chunks; no source/IDMA disable during a dump. */
 copy_active_plane(dst,yp,HEIGHT,dma_service);
 copy_active_plane(dst+Y_BYTES/4u,uv,HEIGHT/2u,dma_service);
 copy_rgb((volatile uint32_t *)(uintptr_t)RGB_ARCHIVE_BASE,
  (const volatile uint32_t *)(uintptr_t)(RGB_OUTPUT_BASE+rgb_snapshot_slot*RGB_SLOT_BYTES),dma_service);
 barrier();
 rgb_held=0;
 held=0;
 dma_service();
 /* Measure from retained stats only after both image slots are returned.
  * Keep live 3A paused until the private metadata measurement is complete. */
 if(!capture_native_metadata()) {native_dump_end();return false;}
 capture_meta.run_count=run_history.count;
 native_dump_end();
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
  if(!(i&127u)) dma_service(); /* <=11.2 ms UART spacing at 115200, four output slots */
 }
 text(rgb?"\r\nRGB CRC32 0x":"\r\nNV12 CRC32 0x");hex(~crc);text("\r\n");
 native_dump_end();
}
static const char *skip_spaces(const char *s) {while(*s==' ' || *s=='\t')++s;return s;}
static bool command_number(const char **s,unsigned base,uint32_t limit,uint32_t *value)
{
 const char *p=skip_spaces(*s);uint32_t n=0;bool have=false;
 if(base==16u && p[0]=='0' && (p[1]=='x' || p[1]=='X'))p+=2;
 for(;;++p) {
  unsigned d;
  if(*p>='0' && *p<='9')d=(unsigned)(*p-'0');
  else if(base==16u && *p>='a' && *p<='f')d=(unsigned)(*p-'a')+10u;
  else if(base==16u && *p>='A' && *p<='F')d=(unsigned)(*p-'A')+10u;
  else break;
  if(d>=base || d>limit || n>(limit-d)/base)return false;
  n=n*base+d;have=true;
 }
 *s=p;*value=n;return have;
}
static bool diagnostic_command(const char *command)
{
 if(!memcmp(command,"hssettle",8) && (!command[8] || command[8]==' ' || command[8]=='\t')) {
  const char *p=skip_spaces(command+8);uint32_t value;
  if(!*p)log_hex("XPHY_TIMING0",*(volatile uint32_t *)(uintptr_t)XPHY_TIMING0);
  else if(command_number(&p,10,255,&value) && value && !*skip_spaces(p)) {
   if(!use_tpg && keep_resident) {
    text("HS_SETTLE refused: MIPI_KEEP_RESIDENT preserves the running link\r\n");return true;
   }
   bool resume=!use_tpg && sensor_streaming;
   if(resume) {
    if(!imx274_stream_off()) {text("IMX274_STREAM_OFF FAIL\r\n");return true;}
    sensor_streaming=false;text("IMX274_STREAM_OFF OK\r\n");
   }
   if(!mipi_set_hs_settle(value)) {record_fault(0xFD07u);return true;}
   if(resume) {
    sensor_streaming=true; /* A failed partial sequence must also be stopped. */
    bool on=imx274_stream_on();text(on?"IMX274_STREAM_ON OK\r\n":"IMX274_STREAM_ON FAIL\r\n");
    if(!on)record_fault(0xFD05u);
    else if(!mipi_confirm_link(2000))record_fault(0xFD06u);
   }
  }
  else text("Usage: hssettle [1..255 decimal]\r\n");
  return true;
 }
 if(!strcmp(command,"dly") || !memcmp(command,"dly ",4) || !memcmp(command,"dly\t",4)) {
  const char *p=command+3;uint32_t lane,tap=0;
  if(command_number(&p,10,3,&lane) && (*p==' ' || *p=='\t')) {
   p=skip_spaces(p);bool automatic=p[0]=='a' && p[1]=='u' && p[2]=='t' && p[3]=='o' && !*skip_spaces(p+4);
   if(automatic || (command_number(&p,16,0x1FFu,&tap) && !*skip_spaces(p))) {
    mipi_set_xphy_dly(lane,!automatic,tap);return true;
   }
  }
  text("Usage: dly <0..3> <0..1ff hex|auto>\r\n");return true;
 }
 return false;
}
static void help(void)
{
 text("CAMERA READY: snap | dump nv12 | dump rgb | dump meta | status | hssettle [1..255] | dly <0..3> <hex|auto> | tpg | live | log on | log off | exit | help\r\n");
}
static bool start_pipeline(bool tpg)
{
 const bool inherit=!tpg && keep_resident;
 use_tpg=tpg;fault=0;archive_valid=false;want_snapshot=snapshot_found=rgb_snapshot_found=false;
 memset(&work,0,sizeof(work));memset(&native,0,sizeof(native));memset(&capture_meta,0,sizeof(capture_meta));
 memset(&run_history,0,sizeof(run_history));memset(&mon,0,sizeof(mon));
 memset(&dma_metrics,0,sizeof(dma_metrics));rgb_release_pending=0;
 frames=last_frame=last_profile=last_errors=last_drops=af_reads=held=rgb_held=0;
 log_hex("MIPI_IP_VERSION",mipi_version());
 if(mipi_version()!=0x00010200u) {record_fault(0xFD01u);goto failed;}
 sensor_io_t io={.read=sensor_mmio_read,.write=sensor_mmio_write,.cycles=sensor_cycles,
  .frame=sensor_frame,.cpu_hz=CPU_HZ};
 if(inherit) {text("MIPI_KEEP_RESIDENT=1; sensor/MIPI init skipped; sensor 3A enabled\r\n");mipi_log_status();}
 if(!use_tpg && !inherit) {
  /* Phase 1 primes T_INIT in non-continuous mode before ISP startup. */
  sensor_owned=true; /* Also quiesce a failed/partial prepare on exit or re-init. */
  text("IMX274_PREPARE BEGIN\r\n");
  bool ready=imx274_prepare(&io);
  text(ready?"IMX274_PREPARE OK\r\n":"IMX274_PREPARE FAIL\r\n");
  if(ready)mipi_log_phy_status();
  log_hex("IMX274_HMAX",IMX274_HMAX);log_hex("IMX274_VMAX",IMX274_VMAX);log_hex("IMX274_SVR",IMX274_SVR);
  if(!ready) {record_fault(0xFD02u);goto failed;}
  if(mipi_configure(false)!=NEON_OK) {record_fault(0xFD03u);goto failed;}
  if(mipi_start()!=NEON_OK) {record_fault(0xFD04u);goto failed;}
  sensor_streaming=true; /* A partial stream-on must also be quiesced. */
  if(!imx274_stream_on()) {record_fault(0xFD05u);goto failed;}
  if(!mipi_confirm_link(2000)) {record_fault(0xFD06u);goto failed;}
  text("MIPI_PHASE1_NONCONT OK\r\n");
  uint8_t readback=0xFFu;
  bool warm=imx274_warm_continuous(&readback);
  log_hex("IMX274_REG3A43",readback);
  if(!warm) {record_fault(0xFD08u);goto failed;}
  sensor_streaming=false;
  /* Phase 2 preserves initialized RX/PHY; ISP starts while sensor is stopped. */
  mipi_clear_irqs();
 }
 mipi_profile(&work.profile);
 if(!native_init(&native.algorithm,&work.profile)) {record_fault(0xF400u);goto failed;}
 native.next_id=1;logging=false;
 work.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,
  .y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,.dma_alignment=16,.raw_depth=10,.bayer_pattern=0,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.stream_drop=true,
  .stats_capture_mask=work.profile.statistics.engines};
 for(unsigned i=0;i<4;++i) {
  work.config.outputs[i].y=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES,Y_DMA_BYTES};
  work.config.outputs[i].uv=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES+Y_DMA_BYTES,UV_DMA_BYTES};
 }
 if(!fx1_isp_iq_valid(&work.profile) || !fx1_isp_iq_geometry(&work.profile,&work.config)) {record_fault(0xF401u);goto failed;}
 /* Reject an incompatible PDI before issuing takeover recovery. */
 if(reg_read(R(COMMON_VER_ID))!=FX1_ISP_COMMON_VER_ID_RESET || reg_read(R(TUNE_ID))!=FX1_ISP_TUNE_ID_RESET) {record_fault(0xF402u);goto failed;}
 text("ISP_START\r\n");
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
   if(r==NEON_CAMERA_PENDING || r==NEON_CAMERA_OK) {started=true;uart_service=uart_dma_service;}
   else { record_fault(0xF700u+(uint32_t)r);ops->release(&work.backend,&work); }
  } else record_fault(0xF800u+(uint32_t)r);
 }
 if(!fault) {text("ISP_INGRESS_READY WAIT\r\n");wait_ingress_ready();}
 text(!fault?"ISP_INGRESS_READY OK\r\n":"ISP_INGRESS_READY FAIL\r\n");
 /* TPG retains its driver path; live RX was enabled during phase 1. */
 if(!fault && use_tpg && mipi_configure(true)!=NEON_OK)record_fault(0xFD03u);
 if(!fault && use_tpg && mipi_start()!=NEON_OK)record_fault(0xFD04u);
 if(!fault && !use_tpg && !inherit) {
  /* Phase 2: Continuous Clock starts only after ISP ingress is ready. */
  sensor_streaming=true; /* A failed partial sequence must also be stopped. */
  bool on=imx274_stream_on();text(on?"IMX274_STREAM_ON OK\r\n":"IMX274_STREAM_ON FAIL\r\n");
  if(!on)record_fault(0xFD05u);
 }
 if(!fault && !(inherit?mipi_resident_ready():mipi_confirm_link(2000)))record_fault(0xFD06u);
 if(!fault && !use_tpg && !inherit)text("MIPI_PHASE2_CONTINUOUS OK\r\n");
 if(!fault && !use_tpg) {
  io.service=sensor_service;
  if(!native_sensor_boot(&io))record_fault(0xFC10u);
  else text("NATIVE_3A READY; AEC/AWB/IQ await retired same-frame stats\r\n");
 }
 if(fault)goto failed;
 help();return true;
failed:
 if(sensor_owned && imx274_stream_off())sensor_streaming=false;
 log_hex("FAULT",fault);mipi_log_status();return false;
}
int main(void)
{
 text("APP FX1_MIPI_ISP_UART CMD_RX_DIAG=1\r\n");
 (void)start_pipeline(false);
 char command[40];unsigned n=0;bool overflow=false;
 uint32_t fps_ts=cycles(),reported_fault=fault,reported_mipi=0;
 for(;;) {
  dma_gap_tag=DMA_SITE_MAIN;dma_service();
  native_drain();dma_service();
  native_worker();
  native_emit_log();
  mon_emit();
  uint32_t errors=mipi_error_flags();
  if(errors!=reported_mipi) {
   if(errors) {log_hex("MIPI_LINK_ERROR",errors);mipi_log_status();}
   reported_mipi=errors;
  }
  uint32_t dt=cycles()-fps_ts;
  if(!started || fault)fps_ts=cycles();
  else if(dt>=CPU_HZ) {
   uint32_t ms=dt/(CPU_HZ/1000u);
   uint32_t c1=mon.ch1_cnt,c2=mon.ch2_cnt;
   mon.ch1_cnt=0;mon.ch2_cnt=0;fps_ts+=dt;
   uint32_t f1=ms?(c1*10000u)/ms:0u;
   uint32_t f2=ms?(c2*10000u)/ms:0u;
   text("FPS ch1=");dec(f1/10u);uart_put('.');dec(f1%10u);
   text(" ch2=");dec(f2/10u);uart_put('.');dec(f2%10u);text("\r\n");
  }
  int ch=uart_get();
  if(ch=='\r' || ch=='\n') {
   if(overflow) text("Command too long\r\n");
   else if(n) {
    command[n]=0;
    if(!strcmp(command,"help")) { if(fault)text("APP FAULT; use status or exit\r\n");else help(); }
    else if(!strcmp(command,"status")) status();
    else if(diagnostic_command(command)) {}
    else if(!strcmp(command,"snap")) { if(!snapshot()) {text("SNAP FAIL timeout or stream fault\r\n");status();} }
    else if(!strcmp(command,"dump rgb")) dump(true);
    else if(!strcmp(command,"dump nv12")) dump(false);
    else if(!strcmp(command,"dump meta")) {
     native_dump_begin();
     dump_metadata();
     native_dump_end();
    }
    else if(!strcmp(command,"tpg") || !strcmp(command,"live")) {
     bool tpg=!strcmp(command,"tpg");
     if(stop()) {(void)start_pipeline(tpg);fps_ts=cycles();reported_fault=fault;reported_mipi=0;}
     else text("SOURCE SWITCH FAIL: stop incomplete; retry exit\r\n");
    }
    else if(!strcmp(command,"log on")) { logging=true;text("LOG ON\r\n"); }
    else if(!strcmp(command,"log off")) { logging=false;text("LOG OFF\r\n"); }
    else if(!strcmp(command,"exit")) {
     if(stop()) {text("APP STOPPED; returning to resident\r\n");return fault?3:0;}
     text("STOP TIMEOUT; ownership retained; retry exit after DDR responds\r\n");
    } else {
     text("Unknown command; use help\r\n");log_hex("CMD_RX_LEN",n);
     text("CMD_RX_HEX=");
     for(unsigned i=0;i<n;++i) {
      const char *digits="0123456789abcdef";uint8_t c=(uint8_t)command[i];
      uart_put((uint8_t)digits[c>>4]);uart_put((uint8_t)digits[c&15u]);uart_put(' ');
     }
     text("\r\n");
    }
   }
   n=0;overflow=false;
  } else if(ch>=0) {
   if(ch==8 || ch==127) { if(n)--n; }
   else if(n<sizeof(command)-1u) command[n++]=(char)ch;
   else overflow=true;
  }
  if(fault!=reported_fault) {log_hex("FAULT",fault);mipi_log_status();reported_fault=fault;}
 }
}
