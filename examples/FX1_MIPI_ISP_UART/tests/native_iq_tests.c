/* Real package selectors -> MIPI profile -> v1.08 scalar registers (host only). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "native.h"
#include "image_layout.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "fx1_isp/fx1_isp_csr.h"
#define R(n) FX1_ISP_##n##_OFFSET
extern void mipi_profile(fx1_isp_profile_t *);
static native_state_t native;
static fx1_isp_profile_t profile;
static uint32_t regs[0x9000/4];
static uint32_t rd(void *u,uint32_t offset) {(void)u;return regs[offset/4];}
static void wr(void *u,uint32_t offset,uint32_t value) {(void)u;regs[offset/4]=value;}
static void barrier(void *u) {(void)u;}
int main(void)
{
 mipi_profile(&profile);assert(native_init(&native,&profile));
 const isp_pipeline_block_view_t *nr=isp_pipeline_block_find(&native.package.pipeline,ISP_PIPELINE_NOISE_2D);
 const isp_pipeline_block_view_t *cnf=isp_pipeline_block_find(&native.package.pipeline,ISP_PIPELINE_CNF);
 assert(nr->schema_revision==3 && nr->size==676 && cnf->schema_revision==3);
 neon_isp_session_config_t config={.width=WIDTH,.height=HEIGHT,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,
  .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,.stats_capture_mask=3};
 fx1_isp_backend_t backend={.config=config,.transaction={.profile={&profile,sizeof(profile),1}},
  .port={.io={0,rd,wr,barrier}}};
 regs[R(LSC_MESH_NODES)/4]=profile.iq.lsc.nx|((uint32_t)profile.iq.lsc.ny<<8);
 const isp_pipeline_block_view_t *ee=isp_pipeline_block_find(&native.package.pipeline,ISP_PIPELINE_EE);
 const uint32_t gains[]={256,384,512,4096,32768,65536};
 for(unsigned g=0;g<sizeof(gains)/sizeof(gains[0]);++g) {
  isp_noise_setting_t n;isp_cnf_setting_t c;isp_sharpness_setting_t e;
  assert(isp_iq_noise_setting(nr,gains[g],&n)==ISP_OK && isp_iq_cnf_setting(cnf,gains[g],&c)==ISP_OK);
  assert(native_gain_iq(&native,gains[g],&profile) && fx1_isp_iq_valid(&profile));
  assert(isp_iq_sharpness_setting(ee,gains[g],WIDTH,HEIGHT,&e)==ISP_OK);
  assert(profile.iq.noise.enabled==n.enabled && profile.iq.ee.enabled==e.enabled &&
   profile.iq.cnf.enabled==c.enabled && c.mas_valid);
  assert(profile.iq.noise.levels==n.levels && profile.iq.cnf.updated==c.enabled);
  assert(fx1_isp_iq_load(&backend)==NEON_CAMERA_OK);
  assert(regs[R(TUNE_NR_CTRL)/4]==(n.enabled?(n.mode|((uint32_t)n.median_prefilter_enabled<<2)|((uint32_t)n.levels<<3)):FX1_ISP_TUNE_NR_CTRL_RESET));
  for(unsigned i=0;i<4;++i) {
   assert(regs[(R(TUNE_NR_LL_SCALE)+4*i)/4]==n.subband_scale_q8[i]);
   assert(regs[(R(TUNE_NR_L2_LL_SCALE)+4*i)/4]==n.subband_l2_scale_q8[i]);
   assert(regs[(R(TUNE_NR_L3_LL_SCALE)+4*i)/4]==n.subband_l3_scale_q8[i]);
  }
  assert(regs[R(CNF_CTRL)/4]==(uint32_t)c.enabled*5u && regs[R(CNF_GF_EPS)/4]==(c.epsilon|((uint32_t)c.radius<<16)));
  assert(regs[R(TUNE_CNF_BLEND)/4]==c.blend_weight_q8);
  assert(!!(fx1_isp_iq_caps(&profile)&FX1_ISP_TUNE_CAPS_CNF_BLEND_MASK)==(c.blend_weight_q8!=256));
 }
 profile.iq.noise.enabled=1;profile.iq.noise.levels=0;assert(fx1_isp_iq_load(&backend)==NEON_CAMERA_OK);
 assert((regs[R(TUNE_NR_CTRL)/4]&0x18u)==0x18u);
 profile.iq.noise.enabled=0;assert(fx1_isp_iq_load(&backend)==NEON_CAMERA_OK);
 assert(regs[R(TUNE_NR_CTRL)/4]==0x1cu);
 puts("PASS MIPI v1.08 IQ: real rev3 packages, gain-gap mapping, package NR/CNF/EE enables, 12 NR scales, LEVELS fallback, CNF EPS/radius/blend and caps");
 return 0;
}
