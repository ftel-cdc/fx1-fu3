#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "native.h"
#include "image_layout.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
extern void fpga_profile(fx1_isp_profile_t *);
static native_state_t n;
static fx1_isp_profile_t p;
static neon_isp_aec_snapshot_t a;
static neon_isp_awb_snapshot_t w;
static void sample(unsigned frame,unsigned raw){
 memset(&a,0,sizeof(a));memset(&w,0,sizeof(w));
 a.identity=(neon_isp_stats_identity_t){.valid=true,.width=WIDTH,.height=HEIGHT,.frame=frame,.context=1,.profile=1};
 w.identity=a.identity;a.columns=a.rows=w.columns=w.rows=16;
 a.zone_width=168;a.zone_height=95;a.domain=a.native_depth=1;
 for(unsigned y=0;y<16;y++)for(unsigned x=0;x<16;x++){
  unsigned i=y*16+x;uint32_t rows=(y+1)*760/16-y*760/16,cells=84*rows;
  a.zones[i].count=168*95;a.zones[i].sum=a.zones[i].count*raw;
  a.global.count+=a.zones[i].count;a.global.sum+=a.zones[i].sum;
  w.zones[i]=(neon_isp_awb_zone_t){.cells=cells,.red=(uint64_t)cells*992,.green=(uint64_t)cells*1600,.blue=(uint64_t)cells*880};
  w.global.cells+=cells;w.global.red+=w.zones[i].red;w.global.green+=w.zones[i].green;w.global.blue+=w.zones[i].blue;
 }
 a.histogram[raw/64]=WIDTH*HEIGHT;
}
int main(void){
 fpga_profile(&p);assert(native_init(&n,&p));
 assert(p.iq.input.width==WIDTH && p.iq.input.height==HEIGHT && p.iq.input.bayer_pattern==3);
 neon_isp_session_config_t c={.width=WIDTH,.height=HEIGHT,.raw_stride=RAW_STRIDE,.y_stride=WIDTH,.uv_stride=WIDTH,.dma_alignment=16,.raw_depth=10,.bayer_pattern=3,.source=NEON_ISP_SOURCE_DDR,.input_policy=NEON_ISP_INPUT_PAD,.stats_capture_mask=3};
 assert(fx1_isp_iq_valid(&p)&&fx1_isp_iq_geometry(&p,&c));
 n.feedback=n.initial;n.feedback_valid=true;
 sample(1,800);assert(native_map(&n,&a,&w));
 for(unsigned x=0;x<16;x++){assert(n.rgb[x].sample_count==168*1520);assert(n.rgb[x].red_count==84*760);}
 w.identity.frame++;assert(!native_map(&n,&a,&w));w.identity.frame--;
 a.zones[0].count--;assert(!native_map(&n,&a,&w));a.zones[0].count++;
 a.histogram[12]--;assert(!native_map(&n,&a,&w));a.histogram[12]++;
 for(unsigned i=1;i<=12;i++){
  sample(i,(i&1)?400:1200);assert(native_process(&n,&a,&w,&p));
  assert(n.debug.valid_mask&ISP_3A_DEBUG_VALID_CCT);
  assert(n.debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX);
  assert(!(n.debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL));
  assert(n.input_gain==n.feedback.analog_gain_q8&&n.input_lines==n.feedback.exposure_lines);
  assert(fx1_isp_iq_valid(&p)&&fx1_isp_iq_geometry(&p,&c));
 }
 printf("Measured CCT=%u LUX_INDEX_Q16=%d IQ=%u\n",n.debug.cct_kelvin,n.debug.lux_index_q16_16,n.iq_results);
 uint32_t calls=n.calls;assert(!native_process(&n,&a,&w,&p));assert(n.calls==calls);
 sample(13,800);w.identity.overflow=true;assert(!native_process(&n,&a,&w,&p));assert(n.calls==calls);
 sample(14,800);memset(w.zones,0,sizeof(w.zones));memset(&w.global,0,sizeof(w.global));
 assert(!native_process(&n,&a,&w,&p));assert(n.held==3);
 printf("PASS native BGGR DDR: exact populations, invalid stats, AE/AWB/IQ; CCT=%u LUX_INDEX_Q16=%d IQ=%u\n",n.debug.cct_kelvin,n.debug.lux_index_q16_16,n.iq_results);
 return 0;
}
