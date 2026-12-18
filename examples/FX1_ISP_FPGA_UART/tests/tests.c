#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "iq_tables.h"
#include "image_layout.h"
extern void fpga_profile(fx1_isp_profile_t *);
static uint32_t regs[0x9000/4];
static uint32_t rd(void *u,uint32_t o) { (void)u;assert(o<sizeof(regs));return regs[o/4]; }
static void wr(void *u,uint32_t o,uint32_t v) { (void)u;assert(o<sizeof(regs));regs[o/4]=v; }
static void barrier(void *u) { (void)u; }
static unsigned serviced;
static void service(void) { ++serviced; }
static void check_padding_copy(void)
{
 /* Dirty padding must never become a pixel or shift the next packed row. */
 static uint32_t src[DMA_STRIDE/4u*3u], dst[WIDTH/4u*3u+2u];
 for(unsigned i=0;i<sizeof(src)/sizeof(src[0]);++i) src[i]=0xBAD0BAD0u;
 for(unsigned y=0;y<3;++y) for(unsigned x=0;x<WIDTH/4u;++x)
  src[y*(DMA_STRIDE/4u)+x]=(y<<16)|x;
 dst[0]=0x11223344;dst[WIDTH/4u*3u+1u]=0x55667788;
 copy_active_plane(dst+1,src,3,service);
 assert(serviced==3 && dst[0]==0x11223344 && dst[WIDTH/4u*3u+1u]==0x55667788);
 for(unsigned y=0;y<3;++y) for(unsigned x=0;x<WIDTH/4u;++x)
  assert(dst[1+y*(WIDTH/4u)+x]==((y<<16)|x));
 assert(Y_DMA_BYTES==2073600u && UV_DMA_BYTES==1036800u);
 assert(FRAME_BYTES==3110400u && Y_BYTES==2073600u);
 assert(RGB_BYTES==1228800u && RGB_STRIDE==1920u);
 static uint32_t rgb_src[RGB_BYTES/4u],rgb_dst[RGB_BYTES/4u];
 for(unsigned i=0;i<RGB_BYTES/4u;++i)rgb_src[i]=i;
 serviced=0;copy_rgb(rgb_dst,rgb_src,service);
 assert(serviced==640u && !memcmp(rgb_src,rgb_dst,RGB_BYTES));
}
int main(void)
{
 check_padding_copy();
 static fx1_isp_profile_t p;
 fpga_profile(&p);
 assert(fx1_isp_iq_valid(&p));
 neon_isp_session_config_t c={.width=WIDTH,.height=HEIGHT,.y_stride=DMA_STRIDE,.uv_stride=DMA_STRIDE,
 .source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,.raw_depth=10,
 .bayer_pattern=0,.stats_capture_mask=4};
 assert(fx1_isp_iq_geometry(&p,&c));
 assert(p.iq.output.y_stride_bytes==1920 && p.iq.output.uv_stride_bytes==1920);
 c.y_stride=1904;assert(!fx1_isp_iq_geometry(&p,&c));c.y_stride=DMA_STRIDE;
 assert(p.statistics.engines==4); /* AF only, no AWB/AEC */
 assert(!memcmp(p.iq.lsc.gain_q18,lsc_table,sizeof(lsc_table)));
 assert(!memcmp(p.iq.gamma.curve,gamma_table,sizeof(gamma_table)));
 assert(!memcmp(p.iq.ccm.matrix_q3_9,ccm_table,sizeof(ccm_table)));
 assert(p.iq.wb.gain_q8[0]==IQ_WB_GAIN_R && p.iq.wb.gain_q8[2]==IQ_WB_GAIN_B);
 assert(p.iq.ee.alpha_q15==IQ_EE_ALPHA && p.iq.ee.beta_q15==IQ_EE_BETA);
 assert(!p.iq.resizer.enabled && p.iq.cnf.enabled && p.iq.cnf.mas_valid);
 p.iq.cnf.mas_valid=0;assert(!fx1_isp_iq_valid(&p));p.iq.cnf.mas_valid=1;
 p.iq.cnf.chroma_threshold=1;assert(!fx1_isp_iq_valid(&p));p.iq.cnf.chroma_threshold=0;
 c.width=1280;assert(!fx1_isp_iq_geometry(&p,&c));c.width=WIDTH;
 fx1_isp_backend_t b={.config=c,.transaction={.profile={&p,sizeof(p),1}},
 .port={.io={0,rd,wr,barrier}}};
 regs[FX1_ISP_LSC_MESH_NODES_OFFSET/4]=IQ_LSC_MESH_NODES;
 assert(fx1_isp_iq_load(&b)==NEON_CAMERA_OK);
 assert(regs[FX1_ISP_AEC_CTRL_OFFSET/4]==0);
 assert(regs[FX1_ISP_AWB_CTRL_OFFSET/4]==0);
 assert(regs[FX1_ISP_AF_CTRL_OFFSET/4]==1);
 assert(regs[FX1_ISP_CNF_CTRL_OFFSET/4]==IQ_CNF_CTRL);
 assert(regs[FX1_ISP_CNF_GF_EPS_OFFSET/4]==IQ_CNF_GF_EPS);
 assert(regs[FX1_ISP_CCM_CTRL_OFFSET/4]==IQ_CCM_CTRL);
 assert(regs[FX1_ISP_WB_GAIN_R_OFFSET/4]==IQ_WB_GAIN_R);
 assert(regs[FX1_ISP_TUNE_WB_GB_OFFSET/4]==IQ_WB_GAIN_G);
 assert(regs[FX1_ISP_BPC_THRESH_OFFSET/4]==IQ_BPC_THRESH);
 /* v1.08 SEAL rejects LEVELS=0, including bypassed NR profiles. */
 for(unsigned levels=0;levels<4;++levels) for(unsigned mode=0;mode<3;++mode) for(unsigned median=0;median<2;++median) {
  p.iq.noise.enabled=1;p.iq.noise.levels=(uint8_t)levels;p.iq.noise.mode=(uint8_t)mode;p.iq.noise.median_enabled=(uint8_t)median;
  assert(fx1_isp_iq_load(&b)==NEON_CAMERA_OK);
  assert(regs[FX1_ISP_TUNE_NR_CTRL_OFFSET/4]==(((levels?levels:3u)<<3)|mode|(median<<2)));
  assert((fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK) || (!mode && median && (levels==0 || levels==3)));
 }
 p.iq.noise.enabled=0;
 assert(fx1_isp_iq_load(&b)==NEON_CAMERA_OK);
 assert(regs[FX1_ISP_NR_2D_CTRL_OFFSET/4]==0);
 assert(regs[FX1_ISP_TUNE_NR_CTRL_OFFSET/4]==0x1Cu);
 p.iq.noise.manual_variance=0;p.iq.noise.variance_scale_q8=256;
 p.iq.noise.variance_min=0;p.iq.noise.variance_max=65535;
 p.iq.noise.blend_q8=256;p.iq.noise.seed_variance=0;
 for(unsigned i=0;i<4;++i)p.iq.noise.subband_scale_q8[i]=256;
 assert(!(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK));
 p.iq.noise.blend_q8=255;
 assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 p.iq.noise.blend_q8=256;p.iq.noise.subband_scale_q8[3]=255;
 assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 p.iq.noise.subband_scale_q8[3]=256;
 p.iq.noise.enabled=1;p.iq.noise.mode=0;p.iq.noise.median_enabled=1;p.iq.noise.levels=3;
 assert(!(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK));
 p.iq.noise.levels=1;assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 p.iq.noise.levels=3;p.iq.noise.subband_l2_scale_q8[0]=257;
 assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 p.iq.noise.subband_l2_scale_q8[0]=256;p.iq.noise.subband_l3_scale_q8[3]=257;
 assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 p.iq.noise.enabled=0;
 for(unsigned i=0;i<4;++i) {
  p.iq.noise.subband_l2_scale_q8[i]=(uint16_t)(300+i);
  p.iq.noise.subband_l3_scale_q8[i]=(uint16_t)(400+i);
 }
 p.iq.cnf.gf_eps=65535;p.iq.cnf.gf_radius=7;p.iq.cnf.blend_q8=128;
 assert(fx1_isp_iq_valid(&p) && (fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_CNF_BLEND_MASK));
 assert(fx1_isp_iq_caps(&p)&FX1_ISP_TUNE_CAPS_NR_MASK);
 assert(fx1_isp_iq_load(&b)==NEON_CAMERA_OK);
 for(unsigned i=0;i<4;++i) {
  assert(regs[(FX1_ISP_TUNE_NR_L2_LL_SCALE_OFFSET+4*i)/4]==300+i);
  assert(regs[(FX1_ISP_TUNE_NR_L3_LL_SCALE_OFFSET+4*i)/4]==400+i);
 }
 assert(regs[FX1_ISP_CNF_GF_EPS_OFFSET/4]==0x7FFFFu);
 assert(regs[FX1_ISP_TUNE_CNF_BLEND_OFFSET/4]==128u);
 p.iq.cnf.blend_q8=257;assert(!fx1_isp_iq_valid(&p));p.iq.cnf.blend_q8=256;
 p.iq.cnf.gf_radius=8;assert(!fx1_isp_iq_valid(&p));p.iq.cnf.gf_radius=0;
 p.iq.noise.levels=4;assert(!fx1_isp_iq_valid(&p));
 puts("PASS board baseline profile, geometry, CNF MAS controls, AE/AWB off and scalar MMIO mapping");
 return 0;
}
