#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "native.h"
#include "image_layout.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
extern void fpga_profile(fx1_isp_profile_t *);
static native_state_t n;
static fx1_isp_profile_t p;
static neon_isp_aec_snapshot_t a;
static neon_isp_awb_snapshot_t w;
static bool test_native_init(native_state_t *state,fx1_isp_profile_t *profile)
{
 if(!native_init(state,profile))return false;
 state->feedback=state->initial;state->feedback_valid=true;return true;
}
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
  /* Current IMX274 5000 K reference: R/G=0.62, B/G=0.55. */
  w.zones[i]=(neon_isp_awb_zone_t){.cells=60*ch,.red=60*ch*992u,.green=60*ch*1600u,.blue=60*ch*880u};
  w.global.cells+=w.zones[i].cells;w.global.red+=w.zones[i].red;
  w.global.green+=w.zones[i].green;w.global.blue+=w.zones[i].blue;
 }
 a.histogram[12]=WIDTH*HEIGHT;
}
static neon_isp_session_config_t test_geometry(const fx1_isp_profile_t *profile)
{
 return (neon_isp_session_config_t){.width=WIDTH,.height=HEIGHT,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,
  .dma_alignment=16,.raw_depth=10,.source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,
  .stats_capture_mask=profile->statistics.engines};
}
static void assert_gain_mapping(const native_state_t *state,uint32_t gain,const fx1_isp_profile_t *profile)
{
 const fx1_isp_iq_payload_t *q=&profile->iq;
 isp_noise_setting_t nr;isp_sharpness_setting_t ee;isp_bpc_setting_t bpc;isp_cnf_setting_t cnf;
#define BLOCK(id) isp_pipeline_block_find(&state->package.pipeline,ISP_PIPELINE_##id)
 assert(isp_iq_noise_setting(BLOCK(NOISE_2D),gain,&nr)==ISP_OK);
 assert(isp_iq_sharpness_setting(BLOCK(EE),gain,WIDTH,HEIGHT,&ee)==ISP_OK);
 assert(isp_iq_bpc_setting(BLOCK(BPC),gain,WIDTH,HEIGHT,&bpc)==ISP_OK);
 assert(isp_iq_cnf_setting(BLOCK(CNF),gain,&cnf)==ISP_OK);
#undef BLOCK
 assert(q->noise.levels==nr.levels);
 assert(!memcmp(q->noise.subband_l2_scale_q8,nr.subband_l2_scale_q8,sizeof(q->noise.subband_l2_scale_q8)));
 assert(!memcmp(q->noise.subband_l3_scale_q8,nr.subband_l3_scale_q8,sizeof(q->noise.subband_l3_scale_q8)));
 assert(q->noise.enabled==nr.enabled && q->noise.mode==nr.mode && q->noise.median_enabled==nr.median_prefilter_enabled);
 assert(q->noise.manual_variance==nr.manual_variance && q->noise.variance_scale_q8==nr.variance_scale_q8);
 assert(q->noise.variance_min==nr.variance_min && q->noise.variance_max==nr.variance_max);
 assert(q->noise.blend_q8==nr.blend_q8 && q->noise.seed_variance==nr.seed_variance);
 assert(!memcmp(q->noise.subband_scale_q8,nr.subband_scale_q8,sizeof(q->noise.subband_scale_q8)));
 assert(!memcmp(q->noise.variance_curve,nr.variance_curve,sizeof(q->noise.variance_curve)));
 assert(q->ee.enabled==ee.enabled && q->ee.activity_enabled==ee.activity_enable && q->ee.contrast_enabled==ee.contrast_enable && q->ee.radial_enabled==ee.radial_enable);
 assert(q->ee.alpha_q15==ee.alpha_q15 && q->ee.beta_q15==ee.beta_q15 && q->ee.clamp_pos==ee.clamp_pos && q->ee.clamp_neg==ee.clamp_neg);
 assert(!memcmp(q->ee.center_x2,ee.radial_center_x2,sizeof(q->ee.center_x2)));
 assert(!memcmp(q->ee.radial_r2_thresholds,ee.radial_r2_thresholds,sizeof(q->ee.radial_r2_thresholds)));
 assert(!memcmp(q->ee.radial_gain_q15,ee.radial_gain_q15,sizeof(q->ee.radial_gain_q15)));
 assert(!memcmp(q->ee.activity_q15,ee.activity_lut_q15,sizeof(q->ee.activity_q15)));
 assert(!memcmp(q->ee.luma_q15,ee.luma_lut_q15,sizeof(q->ee.luma_q15)));
 assert(!memcmp(q->ee.contrast_pos_q15,ee.contrast_pos_lut_q15,sizeof(q->ee.contrast_pos_q15)));
 assert(!memcmp(q->ee.contrast_neg_q15,ee.contrast_neg_lut_q15,sizeof(q->ee.contrast_neg_q15)));
 assert(q->bpc.enabled==bpc.enabled && q->bpc.color_threshold_enabled==bpc.color_threshold_enable && q->bpc.factory_enabled==bpc.factory_enable);
 assert(!memcmp(q->bpc.threshold,bpc.threshold,sizeof(q->bpc.threshold)) && q->bpc.factory_count==bpc.factory_count);
 for(unsigned i=0;i<bpc.factory_count;++i) {
  const uint8_t *xy=bpc.factory_coordinates+4u*i;
  assert(q->bpc.points[i].x==(uint16_t)(xy[0]|((uint16_t)xy[1]<<8)));
  assert(q->bpc.points[i].y==(uint16_t)(xy[2]|((uint16_t)xy[3]<<8)));
 }
 assert(q->cnf.enabled==cnf.enabled);
 if(cnf.mas_valid)assert(q->cnf.mas_valid && q->cnf.gf_eps==cnf.epsilon &&
  q->cnf.gf_radius==cnf.radius && q->cnf.blend_q8==cnf.blend_weight_q8 && q->cnf.updated==cnf.enabled);
 assert(q->cnf.tuning_chroma_threshold==cnf.chroma_threshold);
 assert(q->cnf.tuning_luma_threshold==cnf.luma_threshold);
 assert(q->cnf.tuning_blend_q8==cnf.chroma_blend_q8);
 neon_isp_session_config_t config=test_geometry(profile);
 assert(fx1_isp_iq_valid(profile) && fx1_isp_iq_geometry(profile,&config));
}
static void put16(uint8_t *p,uint16_t v) {p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void put32(uint8_t *p,uint32_t v) {put16(p,(uint16_t)v);put16(p+2,(uint16_t)(v>>16));}
static isp_pipeline_block_view_t *mutable_block(native_state_t *state,unsigned id)
{
 for(unsigned i=0;i<state->package.pipeline.count;++i)
  if(state->package.pipeline.blocks[i].block_id==id)return &state->package.pipeline.blocks[i];
 assert(0);return 0;
}
/* Synthetic copies of valid wire blocks exercise actual gain gaps, enabled
 * features and factory coordinates absent from the default disabled tuning. */
static uint8_t nr_wire[676],ee_wire[3444],bpc_wire[200+4*(FX1_ISP_IQ_BPC_MAX_POINTS+1)],cnf_wire[164];
static void install_gain_fixture(native_state_t *state)
{
 isp_pipeline_block_view_t *nr=mutable_block(state,ISP_PIPELINE_NOISE_2D),*ee=mutable_block(state,ISP_PIPELINE_EE);
 isp_pipeline_block_view_t *bpc=mutable_block(state,ISP_PIPELINE_BPC),*cnf=mutable_block(state,ISP_PIPELINE_CNF);
 assert(nr->size==sizeof(nr_wire) && ee->size==sizeof(ee_wire) && bpc->size==200 && cnf->size==sizeof(cnf_wire));
 memcpy(nr_wire,nr->payload,nr->size);memcpy(ee_wire,ee->payload,ee->size);
 memcpy(bpc_wire,bpc->payload,bpc->size);memcpy(cnf_wire,cnf->payload,cnf->size);
 nr->payload=nr_wire;ee->payload=ee_wire;bpc->payload=bpc_wire;cnf->payload=cnf_wire;
 nr_wire[0]=1;nr_wire[1]=2;ee_wire[0]=1;
 bpc_wire[0]=bpc_wire[1]=bpc_wire[2]=1;put16(bpc_wire+4,2);bpc->size=208;
 put16(bpc_wire+200,2);put16(bpc_wire+202,3);put16(bpc_wire+204,4);put16(bpc_wire+206,5);
 for(unsigned i=0;i<8;++i) {
  uint8_t *r=nr_wire+4+84*i; r[12]=(uint8_t)(i&1u);r[13]=(uint8_t)(1u+i%3u);
  for(unsigned j=0;j<8;++j)put16(r+68+2*j,(uint16_t)(200+30*j+10*i));
  put16(r+14,(uint16_t)(400+100*i));put16(r+16,(uint16_t)(384+16*i));
  put16(r+18,(uint16_t)(100+i));put16(r+20,(uint16_t)(1000+i));
  for(unsigned j=0;j<4;++j)put16(r+22+2*j,(uint16_t)(128+20*j+i));
  put16(r+30,(uint16_t)(192+i));put16(r+32,(uint16_t)(80+i));
  for(unsigned j=0;j<17;++j)put16(r+34+2*j,(uint16_t)(100+25*j+10*i));
  r=ee_wire+4+430*i+12;r[1]=r[2]=r[3]=1;
  put16(r+4,(uint16_t)(16000+100*i));put16(r+6,(uint16_t)(8000+100*i));
  r[8]=(uint8_t)(16+i);r[9]=(uint8_t)(24+i);put16(r+10,600);put16(r+12,400);
  for(unsigned j=0;j<3;++j)put32(r+14+4*j,10000+10000*j+100*i);
  for(unsigned j=0;j<4;++j)put16(r+26+2*j,(uint16_t)(32768+10*i+10*j));
  for(unsigned j=0;j<192;++j)put16(r+34+2*j,(uint16_t)(1000+10*i+j));
  for(unsigned j=0;j<6;++j)put16(bpc_wire+8+24*i+12+2*j,(uint16_t)(50+10*i+j));
  put16(cnf_wire+4+20*i+12,91);put16(cnf_wire+4+20*i+14,3);put16(cnf_wire+4+20*i+16,128);
 }
}
static void gain_mapping_tests(void)
{
 const isp_pipeline_block_set_t saved=n.package.pipeline;
 fpga_profile(&p);assert(test_native_init(&n,&p));
 assert_gain_mapping(&n,n.input_gain,&p); /* startup uses package values, not csrw */
 assert(p.iq.noise.levels==3 && p.iq.noise.manual_variance==400);
 assert(p.iq.ee.enabled && p.iq.bpc.threshold[0]==256 && p.iq.bpc.threshold[1]==160);
 install_gain_fixture(&n);
 static const uint32_t gains[]={256,281,320,384,397,512,1024,65536};
 for(unsigned i=0;i<sizeof(gains)/sizeof(gains[0]);++i) {
  assert(native_gain_iq(&n,gains[i],&p));assert_gain_mapping(&n,gains[i],&p);
  if(gains[i]==384) {
   assert(p.iq.noise.manual_variance>400 && p.iq.noise.manual_variance<500);
   assert(p.iq.ee.alpha_q15>16000 && p.iq.ee.alpha_q15<16100);
   assert(p.iq.bpc.threshold[0]>50 && p.iq.bpc.threshold[0]<60);
  }
 }
 mutable_block(&n,ISP_PIPELINE_CNF)->schema_revision=2;
 p.iq.cnf.blend_q8=0;
 /* Enabled old-schema CNF must preserve authored MAS EPS, never infer it. */
 cnf_wire[0]=1;p.iq.cnf.enabled=1;p.iq.cnf.mas_valid=1;p.iq.cnf.updated=1;p.iq.cnf.gf_eps=321;
 assert(native_gain_iq(&n,384,&p));assert(p.iq.cnf.enabled && p.iq.cnf.gf_eps==321);
 assert(!p.iq.cnf.chroma_threshold && !p.iq.cnf.luma_threshold && !p.iq.cnf.blend_q8);
 p.iq.cnf.mas_valid=0;assert(!native_gain_iq(&n,384,&p));
 cnf_wire[0]=0;assert(native_gain_iq(&n,384,&p));assert(!p.iq.cnf.enabled && p.iq.cnf.gf_eps==321);
 isp_pipeline_block_view_t *bpc=mutable_block(&n,ISP_PIPELINE_BPC);
 put16(bpc_wire+204,2);put16(bpc_wire+206,3);assert(!native_gain_iq(&n,256,&p)); /* duplicate */
 put16(bpc_wire+204,1);put16(bpc_wire+206,2);assert(!native_gain_iq(&n,256,&p)); /* unsorted */
 put16(bpc_wire+204,WIDTH);assert(!native_gain_iq(&n,256,&p)); /* outside frame */
 put16(bpc_wire+4,FX1_ISP_IQ_BPC_MAX_POINTS);bpc->size=200+4*FX1_ISP_IQ_BPC_MAX_POINTS;
 for(unsigned i=0;i<FX1_ISP_IQ_BPC_MAX_POINTS;++i) {put16(bpc_wire+200+4*i,(uint16_t)i);put16(bpc_wire+202+4*i,0);}
 assert(native_gain_iq(&n,256,&p));assert_gain_mapping(&n,256,&p);
 put16(bpc_wire+4,FX1_ISP_IQ_BPC_MAX_POINTS+1);bpc->size+=4;assert(!native_gain_iq(&n,256,&p));
 n.package.pipeline=saved;fpga_profile(&p);assert(test_native_init(&n,&p));
 puts("PASS gain IQ: all NR/EE/BPC fields and LUTs, real gain-gap interpolation, CNF MAS fallback/off, factory ordering/bounds/max, profile valid+geometry");
}
static void package_startup_tests(void)
{
 isp_bin_view_t sensor,tuning;isp_package_t decoded;
 extern const unsigned char native_sensor[],native_sensor_end[],native_tuning[],native_tuning_end[];
 assert(isp_bin_open(native_sensor,(size_t)(native_sensor_end-native_sensor),&sensor)==ISP_OK);
 assert(isp_bin_open(native_tuning,(size_t)(native_tuning_end-native_tuning),&tuning)==ISP_OK);
 assert(isp_package_decode(&sensor,&tuning,&decoded)==ISP_OK);
 /* Compare the entire decoded tuning: init must not mutate any AEC policy. */
 assert(!memcmp(&n.package.tuning,&decoded.tuning,sizeof(decoded.tuning)));
 const isp_sensor_mode_t *m=&decoded.sensor_mode;const isp_tuning_t *q=&decoded.tuning;
 isp_controls_t expected={.exposure_lines=m->limits.min_exposure_lines,
  .analog_gain_q8=m->limits.min_analog_gain_q8,.wb_red_q8=256,.wb_blue_q8=256};
 assert(isp_ae_startup_controls(m,q,&expected)==ISP_OK);
 assert(isp_awb_startup_controls(q,&expected)==ISP_OK);
 assert(!memcmp(&expected,&n.initial,sizeof(expected)));
 assert(n.input_gain==expected.analog_gain_q8 && n.startup_native_gain==expected.analog_gain_q8);
 assert(n.target==(q->aec_extended.startup_enabled?q->aec_extended.startup_luma_target:q->ae_target_luma));
 assert(n.initial.exposure_lines>=m->limits.min_exposure_lines && n.initial.exposure_lines<=m->limits.max_exposure_lines);
 assert(n.initial.analog_gain_q8>=m->limits.min_analog_gain_q8 && n.initial.analog_gain_q8<=m->limits.max_analog_gain_q8);
 assert(p.statistics.ae_ue==q->awb.ue_threshold_raw12 && p.statistics.awb_ue==q->awb.ue_threshold_raw12);
 assert(p.statistics.ae_oe==q->awb.oe_threshold_raw12 && p.statistics.awb_oe==q->awb.oe_threshold_raw12);
 printf("TUNING target=%u histogram=%u startup=%u startup_EI_q16=%d startup_target=%u UE/OE=%u/%u Lux_targets=",
  q->ae_target_luma,q->aec_extended.histogram_enabled,q->aec_extended.startup_enabled,
  q->aec_extended.start_exposure_index_q16_16,q->aec_extended.startup_luma_target,q->awb.ue_threshold_raw12,q->awb.oe_threshold_raw12);
 for(unsigned i=0;i<q->aec_extended.lux_target_region_count;++i)printf("%s%u",i?"/":"",q->aec_extended.lux_target_regions[i].luma_target);
 puts("");
}
static void dynamic_target_tests(void)
{
 uint32_t base[2],final[2];
 for(unsigned i=0;i<2;++i) {
  fpga_profile(&p);assert(test_native_init(&n,&p));
  /* Exercise interpolation even when the authoring tuning uses a constant target. */
  for(unsigned j=0;j<n.package.tuning.aec_extended.lux_target_region_count;++j)
   n.package.tuning.aec_extended.lux_target_regions[j].luma_target=32u+4u*j;
  sample();
  uint32_t raw=i?3800u:80u;
  a.global.sum=(uint64_t)WIDTH*HEIGHT*raw;
  for(unsigned z=0;z<256;++z)a.zones[z].sum=a.zones[z].count*raw;
  memset(a.histogram,0,sizeof(a.histogram));a.histogram[raw/64u]=WIDTH*HEIGHT;
  assert(native_process(&n,&a,&w,&p));
  base[i]=n.ae.base_luma_target_q16_16;final[i]=n.target_q16;
  assert(n.target_q16==n.ae.final_luma_target_q16_16 && n.target==(n.target_q16+32768u)>>16);
 }
 assert(base[0]!=base[1] && final[0]!=final[1]);
 printf("DYNAMIC Lux base targets Q16=%u/%u final=%u/%u\n",base[0],base[1],final[0],final[1]);
 /* Same exposure, mean and Lux; only the bright histogram tail changes. */
 for(unsigned i=0;i<2;++i) {
  fpga_profile(&p);assert(test_native_init(&n,&p));
  /* Exercise interpolation even when the authoring tuning uses a constant target. */
  for(unsigned j=0;j<n.package.tuning.aec_extended.lux_target_region_count;++j)
   n.package.tuning.aec_extended.lux_target_regions[j].luma_target=32u+4u*j;
  sample();
  memset(a.histogram,0,sizeof(a.histogram));
  if(i) {a.histogram[6]=WIDTH*HEIGHT*9u/10u;a.histogram[62]=WIDTH*HEIGHT/10u;}
  else a.histogram[12]=WIDTH*HEIGHT;
  assert(native_process(&n,&a,&w,&p) && n.ae.histogram_used);
  base[i]=n.ae.base_luma_target_q16_16;final[i]=n.target_q16;
 }
 assert(base[0]==base[1] && final[0]!=final[1]);
 printf("DYNAMIC Histogram at same Lux: base Q16=%u final=%u/%u\n",base[0],final[0],final[1]);
 fpga_profile(&p);assert(test_native_init(&n,&p));
 puts("PASS package startup/thresholds unchanged; dynamic Lux curve + Histogram target, rounded and fractional target logs");
}
/* Golden values from the packaged imx274_demo, plus malformed wire checks.
 * Poison previous profile fields to catch accidental fallback to csrw defaults. */
static void complete_iq_tests(void)
{
 fpga_profile(&p);
 p.iq.dg.gain_q8=123;p.iq.csc.contrast_q8=2;p.iq.csc.full_range=0;
 p.iq.gtm.lwhite_q8=1;p.iq.gtm.ratio_q8[64]=99;
 p.iq.demosaic.green_margin=25;p.iq.demosaic.rb_margin=26;
 assert(test_native_init(&n,&p));
 assert(p.statistics.engines==3);
 assert(!p.iq.gtm.enabled && !p.iq.gtm.manual && p.iq.gtm.key_q8==46 &&
        p.iq.gtm.lwhite_q8==1024 && p.iq.gtm.roi_log2==11);
 for(unsigned i=0;i<65;++i)assert(p.iq.gtm.ratio_q8[i]==256);
 assert(!p.iq.dg.enabled && p.iq.dg.gain_q8==256);
 assert(!p.iq.csc.standard && p.iq.csc.full_range && !p.iq.csc.look_enabled &&
        p.iq.csc.contrast_q8==256 && !p.iq.csc.brightness);
 assert(p.iq.csc.chroma_matrix_q14[0]==16384 && p.iq.csc.chroma_matrix_q14[3]==16384 &&
        !p.iq.csc.chroma_matrix_q14[1] && !p.iq.csc.chroma_matrix_q14[2]);
 assert(!p.iq.demosaic.green_margin && !p.iq.demosaic.rb_margin);
 assert(!(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_DEMOSAIC_MASK));
 neon_isp_session_config_t config=test_geometry(&p);config.raw_depth=12;
 assert(!fx1_isp_iq_geometry(&p,&config));config.raw_depth=10;config.bayer_pattern=1;
 assert(!fx1_isp_iq_geometry(&p,&config));
 assert(p.iq.input.bpp==10 && p.iq.input.bayer_pattern==0);
 assert(p.iq.input.width==1920 && p.iq.input.height==1080 && !p.iq.input.packing &&
        !p.iq.input.rotation && !p.iq.input.flip && !p.iq.input.crop_left &&
        !p.iq.input.crop_right && !p.iq.input.crop_top && !p.iq.input.crop_bottom);
 assert(p.iq.cnf.enabled && p.iq.cnf.mas_valid && p.iq.cnf.gf_radius==2 && p.iq.cnf.blend_q8<=256);
#define DECODE_TEST(ID,TYPE,FN) do { \
 isp_pipeline_block_view_t b=*isp_pipeline_block_find(&n.package.pipeline,ISP_PIPELINE_##ID); \
 TYPE out,before;memset(&out,0xa5,sizeof(out));memcpy(&before,&out,sizeof(out)); \
 --b.size;assert(FN(&b,&out)==ISP_EINVAL && !memcmp(&out,&before,sizeof(out))); \
 ++b.size;++b.schema_revision;assert(FN(&b,&out)==ISP_EINVAL); \
 --b.schema_revision;assert(FN(&b,&out)==ISP_OK); \
 } while(0)
 DECODE_TEST(GTM,isp_gtm_setting_t,isp_iq_gtm_setting);
 DECODE_TEST(DG,isp_dg_setting_t,isp_iq_dg_setting);
 DECODE_TEST(CSC,isp_csc_setting_t,isp_iq_csc_setting);
 DECODE_TEST(DEMOSAIC,isp_demosaic_setting_t,isp_iq_demosaic_setting);
 DECODE_TEST(INPUT_FORMATTER,isp_input_setting_t,isp_iq_input_setting);
#undef DECODE_TEST
 isp_pipeline_block_view_t b=*isp_pipeline_block_find(&n.package.pipeline,ISP_PIPELINE_CSC);
 uint8_t wire[137];memcpy(wire,b.payload,b.size);b.payload=wire;
 isp_csc_setting_t c;put16(wire+6,(uint16_t)-512);put32(wire+8,(uint32_t)-131072);
 assert(isp_iq_csc_setting(&b,&c)==ISP_OK && c.brightness==-512 && c.chroma_matrix_q14[0]==-131072);
 put32(wire+8,131072);assert(isp_iq_csc_setting(&b,&c)==ISP_EINVAL);
 b=*isp_pipeline_block_find(&n.package.pipeline,ISP_PIPELINE_GTM);memcpy(wire,b.payload,b.size);b.payload=wire;
 isp_gtm_setting_t g;wire[0]=wire[1]=1;put16(wire+135,65535);
 assert(isp_iq_gtm_setting(&b,&g)==ISP_OK && g.enabled && g.manual && g.ratio_q8[64]==65535);
 put16(wire+4,0);assert(isp_iq_gtm_setting(&b,&g)==ISP_EINVAL);
 b=*isp_pipeline_block_find(&n.package.pipeline,ISP_PIPELINE_INPUT_FORMATTER);memcpy(wire,b.payload,b.size);b.payload=wire;
 isp_input_setting_t in;wire[1]=11;assert(isp_iq_input_setting(&b,&in)==ISP_EINVAL);
 wire[1]=10;put16(wire+16,1920);assert(isp_iq_input_setting(&b,&in)==ISP_EINVAL);
 puts("PASS six additional IQ blocks: golden package mapping, CNF metadata/MAS, exact schemas, bounds, signed fields");
}
int main(void)
{
 complete_iq_tests();
 fpga_profile(&p);p.iq.bpc.enabled=1;assert(test_native_init(&n,&p));
 assert(!p.iq.bpc.enabled);
 const isp_pipeline_block_view_t *bpc=isp_pipeline_block_find(&n.package.pipeline,ISP_PIPELINE_BPC);
 isp_bpc_setting_t bpc_setting;
 assert(isp_iq_bpc_setting(bpc,256,WIDTH,HEIGHT,&bpc_setting)==ISP_OK);
 assert(!bpc_setting.enabled && !bpc_setting.color_threshold_enable && !bpc_setting.factory_enable);
 printf("BPC enabled=%u thresholds=%u/%u color=%u factory=%u\n",p.iq.bpc.enabled,p.iq.bpc.threshold[0],p.iq.bpc.threshold[1],p.iq.bpc.color_threshold_enabled,p.iq.bpc.factory_enabled);

 printf("PACKAGE schema=%u AEC_rev=%u pipeline=%u struct=%zu\n",n.package.tuning.version,n.package.tuning.aec_extended.revision,n.package.pipeline.count,sizeof(isp_package_t));
 printf("STARTUP lines=%u native_gain=%u initial_gain=%u EI_q16=%d line_length=%u pclk=%llu\n",n.initial.exposure_lines,n.startup_native_gain,n.initial.analog_gain_q8,n.startup_ei,n.package.sensor_mode.line_length_pck,(unsigned long long)n.package.sensor_mode.pixel_clock_hz);
 package_startup_tests();
 assert(p.statistics.ae_source==0);
 assert(fx1_isp_iq_valid(&p));
 assert(IMX274_TIMING_MODE==0 && n.package.sensor_mode.line_length_pck==8640);
 assert(n.package.sensor_mode.frame_length_lines==2220);
 assert(n.package.sensor_mode.limits.max_exposure_lines==2212);
 assert(n.package.sensor_mode.limits.max_analog_gain_q8==23046);
 sensor_state_t quantizer={.configured=true,.numerator=1,.denominator=1};
 for(unsigned code=0;code<3;++code) {
  sensor_controls_t applied;
  assert(sensor_quantize(&quantizer,1026,4096u<<code,&applied));
  assert(applied.digital_code==code && applied.analog_gain_q8==(4096u<<code));
  assert(native_gain_iq(&n,applied.analog_gain_q8,&p));
  assert_gain_mapping(&n,applied.analog_gain_q8,&p);
 }
 gain_mapping_tests();
 dynamic_target_tests();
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
  p.iq.bpc.enabled=1; /* Live update must restore package-disabled BPC. */
  assert(native_process(&n,&a,&w,&p));
  assert_gain_mapping(&n,n.input_gain,&p);
  assert(n.proposed.exposure_lines!=initial.exposure_lines || n.proposed.analog_gain_q8!=256);
  assert(n.ae.have_previous_lux);
  assert(n.input_lines==initial.exposure_lines && n.input_gain==initial.analog_gain_q8);
  assert(n.target_q16==n.ae.final_luma_target_q16_16 && n.target_q16>0);
  assert(n.target==(n.target_q16+32768u)>>16);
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
 /* Feedback is the quantized sensor input, never the new proposal. */
 n.feedback.exposure_lines=600;n.feedback.analog_gain_q8=512;
 sample();a.identity.frame=w.identity.frame=8;
 assert(native_process(&n,&a,&w,&p));
 assert(n.input_lines==600 && n.input_gain==512);assert_gain_mapping(&n,512,&p);
 n.feedback_valid=false;calls=n.calls;
 a.identity.frame=w.identity.frame=16;assert(!native_process(&n,&a,&w,&p));
 assert(n.held==10 && n.calls==calls);
 puts("PASS real native SOURCE execution on host: package decode/CRC/schema, package controls/state, dynamic target, exact ROI counts, missing CCT, cadence/wrap; no FPGA execution");
 return 0;
}
