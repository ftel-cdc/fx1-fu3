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
static void sample(void)
{
 memset(&a,0,sizeof(a));memset(&w,0,sizeof(w));
 a.identity=(neon_isp_stats_identity_t){.valid=true,.width=WIDTH,.height=HEIGHT,.frame=8,.context=1,.profile=1};
 w.identity=a.identity;a.columns=a.rows=w.columns=w.rows=16;
 a.zone_width=120;a.zone_height=68;a.domain=a.native_depth=1;
 for(unsigned y=0;y<16;++y)for(unsigned x=0;x<16;++x) {
  unsigned i=y*16+x;uint32_t h=HEIGHT-y*68u;if(h>68)h=68;
  a.zones[i].count=120*h;a.zones[i].sum=a.zones[i].count*800u;
  a.global.count+=a.zones[i].count;a.global.sum+=a.zones[i].sum;
  uint32_t ch=(y+1u)*540u/16u-y*540u/16u;
  w.zones[i]=(neon_isp_awb_zone_t){.cells=60*ch,.red=60*ch*800u,.green=60*ch*1600u,.blue=60*ch*880u};
  w.global.cells+=w.zones[i].cells;w.global.red+=w.zones[i].red;
  w.global.green+=w.zones[i].green;w.global.blue+=w.zones[i].blue;
 }
 a.histogram[12]=WIDTH*HEIGHT;
}
int main(void)
{
 fpga_profile(&p);assert(native_init(&n,&p));
 printf("PACKAGE schema=%u AEC_rev=%u pipeline=%u struct=%zu\n",n.package.tuning.version,n.package.tuning.aec_extended.revision,n.package.pipeline.count,sizeof(isp_package_t));
 printf("STARTUP lines=%u native_gain=%u assumed_gain=%u EI_q16=%d line_length=%u pclk=%llu\n",n.initial.exposure_lines,n.startup_native_gain,n.initial.analog_gain_q8,n.startup_ei,n.package.sensor_mode.line_length_pck,(unsigned long long)n.package.sensor_mode.pixel_clock_hz);
 assert(n.initial.exposure_lines==1026 && n.startup_native_gain==256 && n.initial.analog_gain_q8==256);
 assert(n.package.tuning.aec_extended.start_exposure_index_q16_16==200*65536);
 assert(p.statistics.ae_oe==3744 && p.statistics.awb_oe==3744 && p.statistics.ae_source==0);
 assert(fx1_isp_iq_valid(&p));
 uint32_t anchor=0;bool have=false;
 assert(!native_due(100,&anchor,&have));
 for(unsigned i=101;i<108;++i)assert(!native_due(i,&anchor,&have));
 assert(native_due(108,&anchor,&have));assert(!native_due(108,&anchor,&have));
 assert(native_due(133,&anchor,&have));assert(!native_due(134,&anchor,&have));
 anchor=UINT32_MAX-3;assert(native_due(4,&anchor,&have));
 sample();assert(native_map(&n,&a,&w));
 for(unsigned x=0;x<16;++x) {
  assert(n.rgb[x].sample_count==120*1080);
  assert(n.rgb[x].red_count==60*540);
  assert(n.rgb[x].sample_count==4*n.rgb[x].red_count);
 }
 /* Strict scalar UE/OE independent of the qualified-cell count. */
 a.zones[0].ue=37;a.global.ue=37;assert(native_map(&n,&a,&w));assert(n.rgb[0].underexposed_count==37);
 a.zones[0].oe=13;a.global.oe=13;assert(native_map(&n,&a,&w));assert(n.rgb[0].saturated_count==13);
 w.identity.frame++;assert(!native_map(&n,&a,&w));w.identity.frame--;
 w.identity.profile++;assert(!native_map(&n,&a,&w));w.identity.profile--;
 w.identity.overflow=true;assert(!native_map(&n,&a,&w));w.identity.overflow=false;
 a.zone_height=67;assert(!native_map(&n,&a,&w));a.zone_height=68;
 a.zones[0].count--;assert(!native_map(&n,&a,&w));a.zones[0].count++;
 a.histogram[12]--;assert(!native_map(&n,&a,&w));a.histogram[12]++;
 w.zones[0].cells=UINT32_MAX;assert(!native_map(&n,&a,&w));sample();
 isp_controls_t initial=n.initial;
 for(unsigned i=0;i<4;++i) {
  a.identity.frame=w.identity.frame=8+i*8;
  uint32_t raw=(i&1u)?1200u:400u;
  a.global.sum=(uint64_t)WIDTH*HEIGHT*raw;
  for(unsigned z=0;z<256;++z)a.zones[z].sum=a.zones[z].count*raw;
  memset(a.histogram,0,sizeof(a.histogram));a.histogram[raw/64u]=WIDTH*HEIGHT;
  assert(native_process(&n,&a,&w,&p));
  assert(n.proposed.exposure_lines!=initial.exposure_lines || n.proposed.analog_gain_q8!=256);
  assert(n.ae.have_previous_lux);
  assert(n.input_lines==initial.exposure_lines && n.input_gain==256 && n.target==50);
  assert(n.ae.final_luma_target_q16_16==50*65536u);
  assert(!memcmp(&initial,&n.initial,sizeof(initial)));
  assert(n.debug.valid_mask&ISP_3A_DEBUG_VALID_CCT);
  assert(!(n.debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL));
  assert(fx1_isp_iq_valid(&p));
 }
 printf("NATIVE calls=%u AEC=%u AWB=%u IQ=%u CCT=%u Lux=%d target=%u\n",n.calls,n.ae_results,n.awb_results,n.iq_results,n.debug.cct_kelvin,n.debug.lux_index_q16_16,n.ae.final_luma_target_q16_16);
 /* Rejected snapshot must not mutate temporal histories or count a call. */
 isp_aec_state_t ae=n.ae;isp_awb_state_t awb=n.awb;uint32_t calls=n.calls;
 a.identity.overflow=true;assert(!native_process(&n,&a,&w,&p));
 assert(n.calls==calls && !memcmp(&ae,&n.ae,sizeof(ae)) && !memcmp(&awb,&n.awb,sizeof(awb)));
 /* No qualified RGB -> AWB/CCT held; no fabricated startup measurement. */
 sample();a.identity.frame=w.identity.frame=40;memset(w.zones,0,sizeof(w.zones));memset(&w.global,0,sizeof(w.global));
 assert(!native_process(&n,&a,&w,&p));assert(n.held==3 && !(n.debug.valid_mask&ISP_3A_DEBUG_VALID_CCT));
 sample();n.last_frame=UINT32_MAX-7u;n.frame_sequence=UINT32_MAX-7u;n.have_frame=true;
 a.identity.frame=w.identity.frame=0;assert(native_process(&n,&a,&w,&p));
 assert(n.stats.frame_id==UINT64_C(0x100000000));
 calls=n.calls;assert(!native_process(&n,&a,&w,&p));assert(n.calls==calls && n.held==8);
 puts("PASS real native SOURCE execution on host: package decode/CRC/schema, repeated test controls/state, target, exact ROI counts, missing CCT, cadence/wrap; no FPGA execution");
 return 0;
}
