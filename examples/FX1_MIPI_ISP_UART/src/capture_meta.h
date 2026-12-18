/* Snapshot-only AWB collection. No UART or numerical worker in this path. */
#include "run_history.h"
#define CAPTURE_ZONES 256u
#define CAPTURE_HISTORY 4u
typedef struct {
 neon_isp_stats_identity_t identity;
 uint32_t columns,rows;
 neon_isp_awb_zone_t global,zones[CAPTURE_ZONES];
} capture_awb_t;
static struct {
 neon_isp_stats_sample_t scratch;
 capture_awb_t recent[CAPTURE_HISTORY],archive;
 neon_isp_aec_snapshot_t aec_recent[CAPTURE_HISTORY],aec_archive;
 uint32_t head,aec_head,run_count;
 bool collecting,matched,aec_matched;
 struct {
  uint32_t red,blue,cct,luma,target,target_q16,lux,lines,gain,shr,pgc,dgain,status;
 } values;
} capture_meta __attribute__((section(".workspace")));
static uint32_t archive_context,archive_identity_valid;
static uint32_t crc_byte(uint32_t c,uint8_t b);
static bool capture_select(void *u,unsigned e,uint32_t frame,uint32_t profile,uint32_t context)
{
 (void)u;
 return capture_meta.collecting && !(e==0?capture_meta.aec_matched:capture_meta.matched) &&
  (!snapshot_found || (frame==archive_frame && profile==archive_profile && context==archive_context));
}
static bool capture_identity_matches(const neon_isp_stats_identity_t *id)
{
 /* Output CSRs export frame/profile, not statistics context. Compare leased
  * stats context to the profile configuration frozen when snap began. Native
  * live profiles preserve this context (candidate starts as work.profile). */
 const uint32_t required=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE;
 return snapshot_found && (archive_identity_valid&required)==required && id->valid && !id->overflow &&
  id->frame==archive_frame && id->profile==archive_profile && id->context==archive_context &&
  id->width==WIDTH && id->height==HEIGHT;
}
static void capture_match(void)
{
 if(!capture_meta.collecting)return;
 for(unsigned i=0;i<CAPTURE_HISTORY && !capture_meta.aec_matched;++i)
  if(capture_identity_matches(&capture_meta.aec_recent[i].identity)) {
   capture_meta.aec_archive=capture_meta.aec_recent[i];capture_meta.aec_matched=true;
  }
 if(capture_meta.matched)return;
 for(unsigned i=0;i<CAPTURE_HISTORY;++i)
  if(capture_identity_matches(&capture_meta.recent[i].identity)) {
   capture_meta.archive=capture_meta.recent[i];capture_meta.matched=true;return;
  }
}
static void capture_read_engine(unsigned e)
{
 neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,e,&capture_meta.scratch,capture_select,0);
 if(r!=NEON_CAMERA_OK) {
  if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY && r!=NEON_CAMERA_CANCELLED && r!=NEON_CAMERA_INVALID)
   fault=0xFC00u+(uint32_t)r;
  return;
 }
 if(e==0) {
  capture_meta.aec_recent[capture_meta.aec_head++%CAPTURE_HISTORY]=capture_meta.scratch.data.aec;
  capture_match();return;
 }
 const neon_isp_awb_snapshot_t *s=&capture_meta.scratch.data.awb;
 if(!s->identity.valid || s->identity.overflow || !s->columns || !s->rows || s->columns*s->rows>CAPTURE_ZONES)return;
 capture_awb_t *dst=&capture_meta.recent[capture_meta.head++%CAPTURE_HISTORY];
 dst->identity=s->identity;dst->columns=s->columns;dst->rows=s->rows;dst->global=s->global;
 memcpy(dst->zones,s->zones,s->columns*s->rows*sizeof(s->zones[0]));
 capture_match();
}
static void capture_drain(void)
{
 if(!(work.config.stats_capture_mask&2u))return;
 for(unsigned i=0;i<2;++i)for(unsigned e=0;e<2;++e) {
  if(!(work.config.stats_capture_mask&(1u<<e)))continue;
  capture_read_engine(e);
  /* Complete the selected read/copy, then return DMA slots before any next engine. */
  dma_service();
 }
}
/* META v2: CRC includes header and each key/value CRLF; excludes footer. */
static uint32_t meta_crc;
static void meta_text(const char *s)
{ while(*s) {uint8_t c=(uint8_t)*s++;meta_crc=crc_byte(meta_crc,c);uart_put(c);} }
static void meta_value(const char *key,uint32_t v)
{
 const char *digits="0123456789abcdef";char out[11];out[0]='0';out[1]='x';
 for(unsigned i=0;i<8;++i)out[i+2]=digits[(v>>(28u-4u*i))&15u];
 out[10]=0;meta_text(key);meta_text("=");meta_text(out);meta_text("\r\n");
}
static uint32_t capture_ratio(uint64_t value,uint64_t green) {return run_ratio(value,green);}
static void meta_run_value(const char *key,uint32_t v)
{
 const char *digits="0123456789abcdef";char out[11];out[0]='0';out[1]='x';
 for(unsigned i=0;i<8;++i)out[i+2]=digits[(v>>(28u-4u*i))&15u];
 out[10]=0;meta_text(" ");meta_text(key);meta_text("=");meta_text(out);
}
static void dump_metadata(void)
{
 if(!archive_valid || fault || !capture_meta.matched) {text("META FAIL no valid app archive; use snap\r\n");return;}
 const capture_awb_t *s=&capture_meta.archive;
 uint32_t rois=0,cells=0;
 for(unsigned i=0;i<s->columns*s->rows;++i) {rois+=s->zones[i].cells>0;cells+=s->zones[i].cells;}
 meta_crc=0xffffffffu;meta_text("META 2\r\n");
 meta_value("WB_R_OVER_G_Q16",capture_ratio(s->global.red,s->global.green));
 meta_value("WB_B_OVER_G_Q16",capture_ratio(s->global.blue,s->global.green));
 meta_value("WB_ROI_VALID",rois);meta_value("WB_VALID_CELLS",cells);
 meta_value("AWB_RED_Q8",capture_meta.values.red);meta_value("AWB_BLUE_Q8",capture_meta.values.blue);
 meta_value("AWB_MEASURED_CCT",capture_meta.values.cct);
 meta_value("STATS_FRAME",archive_frame);meta_value("STATS_PROFILE",archive_profile);
 meta_value("AEC_LUMA",capture_meta.values.luma);meta_value("AEC_TARGET",capture_meta.values.target);
 meta_value("AEC_TARGET_Q16",capture_meta.values.target_q16);meta_value("AEC_LUX_Q16",capture_meta.values.lux);
 meta_value("AEC_APPLIED_LINES",capture_meta.values.lines);meta_value("AEC_APPLIED_GAIN_Q8",capture_meta.values.gain);
 meta_value("SENSOR_SHR",capture_meta.values.shr);meta_value("SENSOR_PGC",capture_meta.values.pgc);
 meta_value("SENSOR_DGAIN",capture_meta.values.dgain);meta_value("SENSOR_WRITE_STATUS",capture_meta.values.status);
 /* Count is frozen with snap. Appends after snap cannot change its prefix. */
 meta_value("RUN_COUNT",capture_meta.run_count);
 for(unsigned i=0;i<capture_meta.run_count;++i) {
  const run_record_t *r=&run_history.records[i];meta_text("RUN");
#define RUN_WRITE(member,key) meta_run_value(#key,r->member);
  RUN_FIELDS(RUN_WRITE)
#undef RUN_WRITE
  meta_text("\r\n");
 }
 uint32_t checksum=~meta_crc;
 text("META CRC32 0x");hex(checksum);text("\r\n");
}
