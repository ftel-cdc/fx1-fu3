/* Single polling owner; no sensor/MIPI access. DDR is uncached on camera PDI. */
#include <string.h>
#include "port.h"
#include "image_layout.h"
#include "native.h"
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "fx1_isp/fx1_isp_csr.h"
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
extern void fpga_profile(fx1_isp_profile_t *);
static struct {
 fx1_isp_backend_t backend;
 fx1_isp_profile_t active,candidate;
 native_state_t native;
 neon_isp_session_config_t config;
 neon_isp_session_observation_t obs;
 neon_isp_stats_sample_t sample;
 neon_isp_aec_snapshot_t ae;
 neon_isp_awb_snapshot_t awb;
} w __attribute__((section(".workspace")));
static const neon_isp_session_backend_t *ops;
static const unsigned lux_label[5]={1000,500,250,100,20};
/* Acquisition metadata, not measured lux/CCT or a request to a physical sensor. */
static const unsigned gain_q8[5]={256,406,908,1144,2872};
static const unsigned exposure_den[5]={120,120,120,61,61};
static uint32_t crc_slot[5],frames,fps10,selected,profile_id=1,flight,pending_id;
static bool loaded[5],claimed,running,fault,have_ae,have_awb,archive;
static uint64_t serial;
static uint32_t rd(void *u,uint32_t o){(void)u;return reg_read(o);}
static void wr(void *u,uint32_t o,uint32_t v){(void)u;reg_write(o,v);}
static void fence(void *u){(void)u;barrier();}
static void prepare(void *u,uint32_t a,uint32_t n,bool out){(void)u;(void)a;(void)n;(void)out;barrier();}
static void complete(void *u,uint32_t a,uint32_t n){(void)u;(void)a;(void)n;barrier();}
static bool attach(void *u){(void)u;return true;}
static void detach(void *u){(void)u;}
static uint32_t crc_update(uint32_t c,const volatile uint8_t *p,uint32_t n){
 while(n--){c^=*p++;for(unsigned j=0;j<8;j++)c=(c>>1)^((c&1)?0xedb88320u:0);}return c;
}
static bool ok(neon_camera_result_t r){return r==NEON_CAMERA_OK||r==NEON_CAMERA_PENDING||r==NEON_CAMERA_NO_DATA||r==NEON_CAMERA_BUSY;}
static void service(void){
 if(!claimed)return;
 /* Drain both engines on every pass, including during stop. */
 for(unsigned e=0;e<2;e++){
  neon_camera_result_t r=ops->read_stats(&w.backend,e,&w.sample);
  if(r==NEON_CAMERA_OK){if(e==0){w.ae=w.sample.data.aec;have_ae=true;}else{w.awb=w.sample.data.awb;have_awb=true;}}
  else if(!ok(r))fault=true;
 }
 if(!ok(ops->poll(&w.backend,&w.obs)) || (w.obs.flags&NEON_ISP_OBS_FAULT))fault=true;
 if(pending_id && (w.obs.flags&NEON_ISP_OBS_APPLIED) && w.obs.applied_id==pending_id){w.active=w.candidate;pending_id=0;}
 for(unsigned i=0;i<w.obs.output_count;i++){
  ++frames;flight=0;
  if(!ok(ops->release_outputs(&w.backend,1u<<w.obs.outputs[i].slot)))fault=true;
 }
 if(!running||fault)return;
 /* One request in flight, four rotating hardware slots alias ONE selected RAW.
  * Never submit another image while stats/profile of this image are pending. */
 if(have_ae&&have_awb&&w.ae.identity.frame==w.awb.identity.frame){
  if(!pending_id){
   w.candidate=w.active;
   if(native_process(&w.native,&w.ae,&w.awb,&w.candidate)){
    neon_isp_session_transaction_t t={.profile={&w.candidate,sizeof(w.candidate),++profile_id},.mode=NEON_ISP_APPLY_NEXT};
    neon_camera_result_t r=ops->apply(&w.backend,&t);
    if(r==NEON_CAMERA_OK||r==NEON_CAMERA_PENDING)pending_id=profile_id;
    else if(!ok(r))fault=true;
   }
  }
  have_ae=have_awb=false;
 }
 if(!flight){
  neon_isp_session_request_t q={.serial=++serial,.input={.slot=w.backend.head,.tag=selected}};
  neon_camera_result_t r=ops->submit(&w.backend,&q,1);
  if(r==NEON_CAMERA_OK||r==NEON_CAMERA_PENDING)flight=1;
  else if(!ok(r))fault=true;
 }
}
static bool recovery(void){
 uint32_t t=cycles();while(reg_read(R(COMMON_RECOVERY_STATUS))&M(COMMON_RECOVERY_STATUS_BUSY))if(cycles()-t>2u*CPU_HZ)return false;
 uint32_t seq=reg_read(R(COMMON_RECOVERY_SEQUENCE));reg_write(R(COMMON_CTRL),M(COMMON_CTRL_SOFT_RST));t=cycles();
 while((reg_read(R(COMMON_RECOVERY_STATUS))&M(COMMON_RECOVERY_STATUS_BUSY))||!(reg_read(R(COMMON_RECOVERY_STATUS))&M(COMMON_RECOVERY_STATUS_DONE))||reg_read(R(COMMON_RECOVERY_SEQUENCE))!=seq+1u)if(cycles()-t>2u*CPU_HZ)return false;
 reg_write(R(COMMON_RECOVERY_STATUS),M(COMMON_RECOVERY_STATUS_DONE));
 reg_write(R(TUNE_MODE),0);reg_write(R(DMA_CTRL),0);reg_write(R(COMMON_CTRL),0);return true;
}
static bool stop(void){
 running=false;if(!claimed)return true;
 (void)ops->stop(&w.backend);uint32_t t=cycles();
 do{service();if(w.backend.published)(void)ops->release_outputs(&w.backend,w.backend.published);
  if((w.obs.flags&NEON_ISP_OBS_DRAINED)&&!w.backend.published){
   if(!recovery())return false;
   ops->release(&w.backend,&w);claimed=false;flight=0;pending_id=0;return true;
  }
 }while(cycles()-t<3u*CPU_HZ);return false;
}
static bool start(void){
 if(running)return true;
 if(!loaded[selected]){text("ERR slot not uploaded\r\n");return false;}
 if(!stop()||!recovery())return false;
 fault=false;archive=false;have_ae=have_awb=false;
 fpga_profile(&w.active);if(!native_init(&w.native,&w.active))return false;
 /* Fixed RAW feedback is the exposure/gain that produced the stored samples.
  * AE proposals must never be fed back as if they changed the fixed image. */
 isp_sensor_mode_t *m=&w.native.package.sensor_mode;
 uint64_t denom=(uint64_t)m->line_length_pck*exposure_den[selected];
 w.native.feedback=w.native.initial;
 w.native.feedback.exposure_lines=denom?(uint32_t)(m->pixel_clock_hz/denom):1;
 w.native.feedback.analog_gain_q8=gain_q8[selected];w.native.feedback_valid=true;
 w.config=(neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,.raw_stride=RAW_STRIDE,.y_stride=WIDTH,.uv_stride=WIDTH,.dma_alignment=16,.raw_depth=10,.bayer_pattern=3,.source=NEON_ISP_SOURCE_DDR,.input_policy=NEON_ISP_INPUT_PAD,.stats_capture_mask=3};
 for(unsigned i=0;i<4;i++){
  w.config.inputs[i]=(neon_isp_session_span_t){INPUT_ADDR(selected),RAW_BYTES};
  w.config.outputs[i].y=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES,Y_DMA_BYTES};
  w.config.outputs[i].uv=(neon_isp_session_span_t){OUTPUT_BASE+i*SLOT_BYTES+Y_DMA_BYTES,UV_DMA_BYTES};
 }
 if(ops->claim(&w.backend,&w)!=NEON_CAMERA_OK)return false;
 claimed=true;
 neon_isp_session_profile_t p={&w.active,sizeof(w.active),++profile_id};
 if(!ok(ops->begin(&w.backend,&w.config,&p))){fault=true;return false;}
 running=true;return true;
}
static void status(void){
 text("STATUS slot=");dec(selected);text(" source_lux_label=");dec(lux_label[selected]);text(" frames=");dec(frames);text(" FPS=");dec(fps10/10);text(".");dec(fps10%10);
 text(" running=");dec(running);text(" fault=");dec(fault);
 text(" AWB_CCT=");if(w.native.debug.valid_mask&ISP_3A_DEBUG_VALID_CCT)dec(w.native.debug.cct_kelvin);else text("unavailable");
 text(" AEC_LUX_INDEX=");
 if(w.native.debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX){
  int32_t value=w.native.debug.lux_index_q16_16;
  uint32_t magnitude=value<0?0u-(uint32_t)value:(uint32_t)value;
  if(value<0)text("-");
  dec(magnitude>>16);text(".");uint32_t frac=((magnitude&65535u)*100u)>>16;
  if(frac<10)text("0");
  dec(frac);
 }else text("unavailable");
 text(" AEC_LUX_INDEX_Q16_16=0x");hex((uint32_t)w.native.debug.lux_index_q16_16);
 text(" valid_mask=0x");hex(w.native.debug.valid_mask);
 text(" WB_R_Q8=");dec(w.active.iq.wb.gain_q8[0]);text(" WB_B_Q8=");dec(w.active.iq.wb.gain_q8[2]);
 text(" source_exposure_lines=");dec(w.native.feedback.exposure_lines);text(" source_gain_Q8=");dec(w.native.feedback.analog_gain_q8);
 text(" AE_proposed_lines=");dec(w.native.proposed.exposure_lines);text(" AE_proposed_gain_Q8=");dec(w.native.proposed.analog_gain_q8);text(" IQ_updates=");dec(w.native.iq_results);text(" held=");dec(w.native.held);text("\r\n");
 for(unsigned i=0;i<5;i++){text("SLOT ");dec(i);text(loaded[i]?" loaded CRC32 0x":" empty CRC32 0x");hex(crc_slot[i]);text("\r\n");}
}
static bool byte(uint8_t *v){uint32_t t=cycles();int c;do{c=uart_get();if(c>=0){*v=(uint8_t)c;return true;}}while(cycles()-t<2u*CPU_HZ);return false;}
static bool word(uint32_t *v){*v=0;for(unsigned i=0;i<4;i++){uint8_t b;if(!byte(&b))return false;*v|=(uint32_t)b<<(8*i);}return true;}
static uint8_t packet[1024];
static void upload(unsigned s,uint32_t size,uint32_t expected){
 if(s>=5||size!=RAW_BYTES){text("ERR upload arguments\r\n");return;}
 if(!stop()){text("ERR drain\r\n");return;}loaded[s]=false;archive=false;text("READY 1024\r\n");
 uint32_t off=0,whole=0xffffffffu,last_off=0,last_crc=0,last_len=0;
 while(off<size){
  uint32_t pos,n,crc;if(!word(&pos)||!word(&n)||!word(&crc)){text("ERR upload timeout\r\n");return;}
  if(!n||n>sizeof(packet)){text("ERR packet length\r\n");return;}
  for(unsigned i=0;i<n;i++)if(!byte(&packet[i])){text("ERR packet timeout\r\n");return;}
  if(~crc_update(0xffffffffu,packet,n)!=crc){text("NAK ");dec(off);text("\r\n");continue;}
  if(off&&pos==last_off&&n==last_len&&crc==last_crc){text("ACK ");dec(off);text("\r\n");continue;}
  if(pos!=off||n>size-off){text("NAK ");dec(off);text("\r\n");continue;}
  volatile uint8_t *dst=(volatile uint8_t *)(uintptr_t)(INPUT_ADDR(s)+off);
  for(unsigned i=0;i<n;i++)dst[i]=packet[i];
  whole=crc_update(whole,packet,n);last_off=off;last_len=n;last_crc=crc;off+=n;barrier();text("ACK ");dec(off);text("\r\n");
 }
 uint32_t actual=~crc_update(0xffffffffu,(const volatile uint8_t *)(uintptr_t)INPUT_ADDR(s),size);
 if(actual!=expected||actual!=~whole){text("ERR whole CRC32 0x");hex(actual);text("\r\n");return;}
 crc_slot[s]=actual;loaded[s]=true;text("DONE ");dec(s);text(" CRC32 0x");hex(actual);text("\r\n");
}
static void snap(void){
 if(!running||fault){text("ERR start first\r\n");return;}
 /* Temporarily withhold next request; copy a freshly retired buffer while DONE
  * is owned. Releasing only after copy prevents DMA/archive tearing. */
 uint32_t before=frames;running=false;uint32_t t=cycles();bool found=false;
 while(cycles()-t<3u*CPU_HZ){
  for(unsigned e=0;e<2;e++)(void)ops->read_stats(&w.backend,e,&w.sample);
  if(!ok(ops->poll(&w.backend,&w.obs))||(w.obs.flags&NEON_ISP_OBS_FAULT)){fault=true;break;}
  if(w.obs.flags&NEON_ISP_OBS_APPLIED){if(w.obs.applied_id==pending_id){w.active=w.candidate;pending_id=0;}}
  if(w.obs.output_count){
   unsigned s=w.obs.outputs[0].slot;
   volatile uint32_t *d=(volatile uint32_t *)(uintptr_t)ARCHIVE_BASE;
   const volatile uint32_t *p=(const volatile uint32_t *)(uintptr_t)(OUTPUT_BASE+s*SLOT_BYTES);
   for(unsigned i=0;i<FRAME_BYTES/4;i++)d[i]=p[i];
   barrier();
   for(unsigned i=0;i<w.obs.output_count;i++)(void)ops->release_outputs(&w.backend,1u<<w.obs.outputs[i].slot);
   frames+=w.obs.output_count;flight=0;found=true;archive=true;break;
  }
  if(!flight){running=true;service();running=false;}
 }
 running=!fault;
 if(!found||frames==before){text("ERR snap timeout\r\n");return;}
 text("FRAME I420 2688 1520 6128640\r\n");
 const volatile uint8_t *p=(const volatile uint8_t *)(uintptr_t)ARCHIVE_BASE;
 uint32_t crc=0xffffffffu;for(unsigned i=0;i<FRAME_BYTES;i++){uint8_t b=p[i];uart_put(b);crc=crc_update(crc,&b,1);}
 text("\r\nFRAME CRC32 0x");hex(~crc);text("\r\n");
}
static bool number(const char **p,uint32_t *v){
 while(**p==' ')(*p)++;
 unsigned base=10,n=0;*v=0;
 if((*p)[0]=='0'&&(*p)[1]=='x'){base=16;*p+=2;}
 while(**p){unsigned c=(unsigned char)**p,d=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:99;
  if(d>=base)break;
  if(*v>(UINT32_MAX-d)/base)return false;
  *v=*v*base+d;(*p)++;n++;
 }return n>0;
}
static bool prefix(const char *s,const char *p){while(*p)if(*s++!=*p++)return false;return true;}
static void help(void){text("help | status | img 0..4 | slot 0..4 | start | stop | upload <slot> <size> <0xcrc32> | snap | exit\r\n");}
int main(void){
 if(reg_read(R(COMMON_VER_ID))!=FX1_ISP_COMMON_VER_ID_RESET||reg_read(R(TUNE_ID))!=FX1_ISP_TUNE_ID_RESET)return 2;
 if(!recovery())return 3;
 ops=fx1_isp_backend_ops();fx1_isp_backend_port_t p={.io={0,rd,wr,fence},.prepare=prepare,.complete=complete,.attach=attach,.detach=detach};
 if(fx1_isp_backend_init(&w.backend,&p)!=NEON_CAMERA_OK)return 4;
 w.backend.ch1_only=true;
 help();text("LOWLIGHT READY (slots empty)\r\n");
 char line[96];unsigned n=0;bool overflow=false;uint32_t ts=cycles(),prev=frames;
 for(;;){
  service();uint32_t dt=cycles()-ts;
  if(dt>=CPU_HZ){fps10=(uint32_t)((uint64_t)(frames-prev)*10u*CPU_HZ/dt);prev=frames;ts+=dt;status();}
  int c=uart_get();if(c<0)continue;
  if(c=='\r'||c=='\n'){
   if(n&&!overflow){line[n]=0;const char *a;uint32_t s,z,crc;
    if(!strcmp(line,"help"))help();else if(!strcmp(line,"status"))status();
    else if(!strcmp(line,"start")){text(start()?"OK start\r\n":"ERR start\r\n");}
    else if(!strcmp(line,"stop")){text(stop()?"OK stop\r\n":"ERR drain; ownership retained\r\n");}
    else if(!strcmp(line,"exit")){if(stop()&&recovery()){text("APP STOPPED; returning to Resident\r\n");return 0;}text("ERR drain; retry exit\r\n");}
    else if(!strcmp(line,"snap"))snap();
    else if(prefix(line,"img ")||prefix(line,"slot ")){a=line+(line[0]=='i'?4:5);if(number(&a,&s)&&!*a&&s<5&&loaded[s]){if(stop()){selected=s;text(start()?"OK slot\r\n":"ERR start\r\n");}}else text("ERR slot invalid/not uploaded\r\n");}
    else if(prefix(line,"upload ")){a=line+7;if(number(&a,&s)&&number(&a,&z)&&number(&a,&crc)&&!*a)upload(s,z,crc);else text("ERR upload syntax\r\n");}
    else text("ERR command\r\n");
   }else if(overflow)text("ERR line too long\r\n");n=0;overflow=false;
  }else if(c==8||c==127){if(n)n--;}else if(n<sizeof(line)-1)line[n++]=(char)c;else overflow=true;
 }
}
