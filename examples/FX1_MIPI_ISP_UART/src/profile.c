#include <string.h>
#include "isp/platform/fx1/fx1_isp_profile.h"
#include "iq_tables.h"
#include "image_layout.h"
#include "fx1_isp/fx1_isp_csr.h"
void mipi_profile(fx1_isp_profile_t *p)
{
 memset(p,0,sizeof(*p));p->abi=FX1_ISP_PROFILE_ABI;
 fx1_isp_iq_payload_t *q=&p->iq;
 q->input.width=WIDTH;q->input.height=HEIGHT;
 q->blc.enabled=IQ_BLC_CTRL&1u;q->blc.range_scale_enabled=(IQ_BLC_GAIN_SEL>>8)&1u;q->blc.pedestal=IQ_BLC_OFS_G0_DFT;
 q->blc.scale_q16[0]=IQ_BLC_SCALE_G0_R;q->blc.scale_q16[1]=IQ_BLC_SCALE_G0_GR;
 q->blc.scale_q16[2]=IQ_BLC_SCALE_G0_GB;q->blc.scale_q16[3]=IQ_BLC_SCALE_G0_B;
 q->lsc.enabled=IQ_LSC_CTRL&1u;q->lsc.nx=IQ_LSC_NX;q->lsc.ny=IQ_LSC_NY;q->lsc.strength_q16=IQ_LSC_STRENGTH;
 memcpy(q->lsc.gain_q18,lsc_table,sizeof(lsc_table));
 q->bpc.enabled=IQ_BPC_CTRL&1u;q->bpc.threshold[0]=IQ_BPC_THRESH>>16;q->bpc.threshold[1]=IQ_BPC_THRESH&65535u;
 q->wb.enabled=IQ_WB_CTRL&1u;
 q->wb.gain_q8[0]=IQ_WB_GAIN_R;q->wb.gain_q8[1]=IQ_WB_GAIN_G;q->wb.gain_q8[2]=IQ_WB_GAIN_B;
 q->dg.enabled=IQ_DG_CTRL&1u;q->dg.gain_q8=IQ_DG_GAIN;
 q->demosaic.width=WIDTH;q->demosaic.height=HEIGHT;
 q->ccm.enabled=IQ_CCM_CTRL&1u;q->ccm.updated=(IQ_CCM_CTRL>>2)&1u;memcpy(q->ccm.matrix_q3_9,ccm_table,sizeof(ccm_table));
 q->gamma.enabled=IQ_GAMMA_CTRL&1u;memcpy(q->gamma.curve,gamma_table,sizeof(gamma_table));
 q->csc.standard=IQ_CSC_CTRL;q->csc.contrast_q8=256;
 q->csc.chroma_matrix_q14[0]=q->csc.chroma_matrix_q14[3]=16384;
 q->gtm.enabled=IQ_GTM_CTRL&1u;q->gtm.key_q8=IQ_GTM_KEY;q->gtm.lwhite_q8=IQ_GTM_LWHITE;q->gtm.roi_log2=IQ_GTM_ROI_LOG2;
 q->cnf.enabled=IQ_CNF_CTRL&1u;q->cnf.updated=(IQ_CNF_CTRL>>2)&1u;q->cnf.mas_valid=1;q->cnf.gf_eps=IQ_CNF_GF_EPS;q->cnf.blend_q8=FX1_ISP_TUNE_CNF_BLEND_RESET;
 q->noise.enabled=IQ_NR_2D_CTRL&1u;q->noise.mode=FX1_ISP_TUNE_NR_CTRL_MODE_RESET;q->noise.levels=FX1_ISP_TUNE_NR_CTRL_LEVELS_RESET;
 q->noise.median_enabled=FX1_ISP_TUNE_NR_CTRL_MEDIAN_EN_RESET;q->noise.variance_scale_q8=FX1_ISP_TUNE_NR_SCALE_RESET;
 q->noise.variance_max=FX1_ISP_TUNE_NR_LIMITS_MAX_RESET;q->noise.blend_q8=FX1_ISP_TUNE_NR_BLEND_RESET;q->noise.seed_variance=FX1_ISP_TUNE_NR_SEED_RESET;
 for(unsigned i=0;i<4;++i) q->noise.subband_scale_q8[i]=q->noise.subband_l2_scale_q8[i]=q->noise.subband_l3_scale_q8[i]=256;
 q->ee.enabled=IQ_EE_CTRL&1u;q->ee.alpha_q15=IQ_EE_ALPHA;q->ee.beta_q15=IQ_EE_BETA;
 q->ee.clamp_pos=IQ_EE_CLAMP&255u;q->ee.clamp_neg=(IQ_EE_CLAMP>>8)&255u;
 memcpy(q->ee.luma_q15,ee_table,64*sizeof(uint16_t));
 memcpy(q->ee.activity_q15,ee_table+64,64*sizeof(uint16_t));
 memcpy(q->ee.contrast_pos_q15,ee_table+128,32*sizeof(uint16_t));
 memcpy(q->ee.contrast_neg_q15,ee_table+160,32*sizeof(uint16_t));
 q->resizer.input_width=WIDTH;q->resizer.input_height=HEIGHT;
 q->output.width=WIDTH;q->output.height=HEIGHT;
 q->output.y_stride_bytes=q->output.uv_stride_bytes=DMA_STRIDE;
 /* Board baseline supplies explicit MAS controls and safe table defaults.
  * native_init replaces tuning values and enables only AEC/AWB statistics. */
 p->statistics=(fx1_isp_statistics_config_t){.engines=(IQ_AF_CTRL&1u)<<2,
  .context=IQ_AF_CONTEXT_ID};
}
