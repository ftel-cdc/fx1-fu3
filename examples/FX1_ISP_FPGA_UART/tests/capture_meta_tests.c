#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "isp/platform/fx1/fx1_isp_backend.h"
#include "isp/neon_isp_stats.h"
#include "image_layout.h"
static struct {neon_isp_session_config_t config;fx1_isp_backend_t backend;} work;
static uint32_t fault,archive_frame,archive_profile;
static bool snapshot_found,archive_valid;
static char output[40000];static unsigned used;
static void uart_put(uint8_t c) {assert(used+1<sizeof(output));output[used++]=(char)c;output[used]=0;}
static void text(const char *s) {while(*s)uart_put((uint8_t)*s++);}
static void hex(uint32_t v) {char s[9];snprintf(s,sizeof(s),"%08x",v);text(s);}
#include "capture_meta.h"
static neon_isp_awb_snapshot_t incoming;
static bool available;
static unsigned reads;
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *b,unsigned e,
 neon_isp_stats_sample_t *s,fx1_isp_stats_select_fn select,void *u)
{
 (void)b;assert(e==1);if(!available)return NEON_CAMERA_NO_DATA;
 available=false;
 if(!select(u,e,incoming.identity.frame,incoming.identity.profile,incoming.identity.context))return NEON_CAMERA_CANCELLED;
 ++reads;s->data.awb=incoming;return NEON_CAMERA_OK;
}
static uint32_t crc_byte(uint32_t c,uint8_t b)
{c^=b;for(unsigned i=0;i<8;++i)c=(c>>1)^((c&1)?0xedb88320u:0);return c;}
static void receive(uint32_t frame,uint32_t profile,uint32_t context)
{
 incoming.identity=(neon_isp_stats_identity_t){.valid=true,.frame=frame,.profile=profile,.context=context,.width=WIDTH,.height=HEIGHT};
 incoming.columns=incoming.rows=16;incoming.global=(neon_isp_awb_zone_t){.red=20,.green=10,.blue=15,.cells=1};
 incoming.zones[0]=incoming.global;available=true;capture_drain();
}
int main(int argc,char **argv)
{
 (void)argv;
 work.config.stats_capture_mask=2;capture_meta.collecting=true;
 receive(0xffffffffu,2,7);assert(!capture_meta.matched);
 snapshot_found=true;archive_valid=true;archive_frame=0xffffffffu;archive_profile=2;archive_context=8;archive_identity_valid=5;
 capture_match();assert(!capture_meta.matched); /* same frame, different context */
 archive_context=7;archive_profile=3;capture_match();assert(!capture_meta.matched);
 archive_profile=2;archive_identity_valid=1;capture_match();assert(!capture_meta.matched);
 archive_identity_valid=5;capture_match();assert(capture_meta.matched);
 assert(capture_meta.archive.global.red==20);
 receive(0,2,7);assert(reads==1); /* archive immutable; do not read newer payload */
 /* First 15 records form a permanent prefix, never a ring buffer. */
 run_record_t record={.stats_frame=100,.stats_profile=2,.aec_lux_q16=0xffff8000u,
  .aec_target=38,.aec_target_q16=38u<<16,.aec_luma=50,.sensor_applied_lines=1000,
  .sensor_applied_gain_q8=512,.awb_measured_cct=5000,.awb_red_q8=384,.awb_blue_q8=256};
 for(unsigned i=0;i<8;++i) {record.stats_frame=100u+i;run_history_append(&record);}
 capture_meta.run_count=run_history.count;assert(capture_meta.run_count==8);
 for(unsigned i=8;i<15;++i) {record.stats_frame=100u+i;run_history_append(&record);}
 run_record_t saved[15];memcpy(saved,run_history.records,sizeof(saved));
 record.stats_frame=999;for(unsigned i=0;i<10;++i)run_history_append(&record);
 assert(run_history.count==15 && !memcmp(saved,run_history.records,sizeof(saved)));
 for(unsigned i=0;i<15;++i)assert(run_history.records[i].index==i+1u);
 dump_metadata();assert(strstr(output,"META 2\r\n"));
 assert(strstr(output,"WB_R_OVER_G_Q16=0x00020000\r\n"));
 assert(strstr(output,"WB_B_OVER_G_Q16=0x00018000\r\n"));
 assert(strstr(output,"WB_ROI_VALID=0x00000001\r\n"));
 assert(strstr(output,"WB_VALID_CELLS=0x00000001\r\n"));
 assert(strstr(output,"STATS_FRAME=0xffffffff\r\n"));
 assert(!strstr(output,"AWBZONE"));
 assert(strstr(output,"RUN_COUNT=0x00000008\r\n"));
 assert(strstr(output,"RUN INDEX=0x00000008 ") && !strstr(output,"RUN INDEX=0x00000009 "));
 char *footer=strstr(output,"META CRC32 0x");assert(footer);
 uint32_t crc=0xffffffffu;for(char *c=output;c<footer;++c)crc=crc_byte(crc,(uint8_t)*c);
 unsigned declared;assert(sscanf(footer,"META CRC32 0x%x",&declared)==1 && declared==~crc);
 assert(capture_ratio(1,0)==0 && capture_ratio(0x7ffffffffull,1)==UINT32_MAX);
 assert(capture_ratio(0x7ffffffffull,0x7ffffffffull)==65536u);
 if(argc>1) {fputs(output,stdout);return 0;}
 capture_meta.matched=false;used=0;dump_metadata();assert(strstr(output,"META FAIL"));
 memset(&capture_meta,0,sizeof(capture_meta));capture_meta.collecting=true;snapshot_found=false;
 receive(0,2,7);snapshot_found=true;archive_frame=0;capture_match();assert(capture_meta.matched); /* wrap */
 puts("PASS capture metadata: exact frame/profile/context, identity validity, wrap, immutable archive, missing stats and wire output");
 return 0;
}
