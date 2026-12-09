#include "fx1_isp_iq_loader.h"
#include "fx1_isp/fx1_isp_csr.h"
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
static void wr(fx1_isp_backend_t *b,uint32_t r,uint32_t v) { b->port.io.write(b->port.io.user,r,v); }
static uint32_t rd(fx1_isp_backend_t *b,uint32_t r) { return b->port.io.read(b->port.io.user,r); }
static void barrier(fx1_isp_backend_t *b) { b->port.io.barrier(b->port.io.user); }
static void advance(fx1_isp_backend_t *b) { ++b->table_stage;b->table_index=0; }
/* At most 64 entries per owner turn. Hardware CHECK_BUSY is always observed
 * before interpreting validity/error, including after commands issued here. */
neon_camera_result_t fx1_isp_iq_tables(fx1_isp_backend_t *b)
{
    const fx1_isp_iq_payload_t *q=&((const fx1_isp_profile_t *)b->transaction.profile.data)->iq;
    if(!q->lsc.enabled && !q->gamma.enabled && !(q->bpc.enabled && q->bpc.factory_enabled) &&
       !(q->noise.enabled && q->noise.mode==2) && !(q->gtm.enabled && q->gtm.manual) && !q->ee.enabled) return NEON_CAMERA_OK;
    if((rd(b,R(TUNE_STATUS))&M(TUNE_STATUS_CHECK_BUSY)) ||
       (rd(b,R(LSC_PROFILE_STATUS))&M(LSC_PROFILE_STATUS_PREP_BUSY))) return NEON_CAMERA_PENDING;
    if(rd(b,R(TUNE_ERROR)) || rd(b,R(LSC_ERROR)) || (rd(b,R(EE_STATUS))&2u)) return NEON_CAMERA_HW_ERROR;
    unsigned count=(unsigned)q->lsc.nx*q->lsc.ny*4u;
    switch(b->table_stage) {
    case 0:
        if(q->lsc.enabled) {
            if(rd(b,R(LSC_LOAD_STATUS))&M(LSC_LOAD_STATUS_LOAD_BUSY)) return NEON_CAMERA_PENDING;
            wr(b,R(LSC_LOAD_CTRL),b->resident|M(LSC_LOAD_CTRL_LOAD_BEGIN));barrier(b);
            uint32_t status=rd(b,R(LSC_LOAD_STATUS));
            if(!(status&M(LSC_LOAD_STATUS_LOAD_BUSY)) || ((status>>18)&3u)!=b->resident) return NEON_CAMERA_HW_ERROR;
        }
        advance(b);break;
    case 1:
        if(q->lsc.enabled) {
            for(unsigned n=0;n<64 && b->table_index<count;++n,++b->table_index) wr(b,R(LSC_COEF_DATA),q->lsc.gain_q18[b->table_index]);
            barrier(b);
            if(b->table_index<count) break;
            uint32_t status=rd(b,R(LSC_LOAD_STATUS));
            if(!(status&M(LSC_LOAD_STATUS_LOAD_FULL)) || (status&65535u)!=count) return NEON_CAMERA_HW_ERROR;
            wr(b,R(LSC_LOAD_CTRL),b->resident|M(LSC_LOAD_CTRL_LOAD_VALIDATE));barrier(b);
        }
        advance(b);break;
    case 2:
        if(q->lsc.enabled) {
            if(rd(b,R(LSC_LOAD_STATUS))&M(LSC_LOAD_STATUS_LOAD_BUSY)) return NEON_CAMERA_PENDING;
            if(!(rd(b,R(LSC_PROFILE_STATUS))&(1u<<b->resident))) return NEON_CAMERA_HW_ERROR;
            /* A selection change to an invalid resident sets sticky
             * PROFILE_SEL_REJECT, even while LSC is disabled for programming. */
            wr(b,R(LSC_PROFILE_SEL),b->resident);barrier(b);
            if(rd(b,R(LSC_ERROR)))return NEON_CAMERA_HW_ERROR;
            wr(b,R(LSC_CTRL),1);
        }
        advance(b);break;
    case 3:
        if(q->gamma.enabled) {
            for(unsigned n=0;n<64 && b->table_index<256;++n,++b->table_index) {
                wr(b,R(TUNE_GAMMA_PORT),b->table_index);wr(b,R(TUNE_GAMMA_DATA),q->gamma.curve[b->table_index]);barrier(b);
                if(rd(b,R(TUNE_GAMMA_DATA))!=q->gamma.curve[b->table_index]) return NEON_CAMERA_HW_ERROR;
            }
            if(b->table_index<256) break;
            wr(b,R(TUNE_TABLE_CMD),M(TUNE_TABLE_CMD_GAMMA_CONFIRM));barrier(b);
        }
        advance(b);break;
    case 4:
        if(q->gamma.enabled && !(rd(b,R(TUNE_TABLE_STATUS))&M(TUNE_TABLE_STATUS_GAMMA))) return NEON_CAMERA_HW_ERROR;
        wr(b,R(GAMMA_CTRL),q->gamma.enabled);
        advance(b);break;
    case 5:
        if(q->bpc.enabled && q->bpc.factory_enabled) {
            for(unsigned n=0;n<64 && b->table_index<q->bpc.factory_count;++n,++b->table_index) {
                uint32_t value=q->bpc.points[b->table_index].x|((uint32_t)q->bpc.points[b->table_index].y<<16);
                wr(b,R(TUNE_BPC_ADDR),b->table_index);wr(b,R(TUNE_BPC_DATA),value);barrier(b);
                if(rd(b,R(TUNE_BPC_DATA))!=value) return NEON_CAMERA_HW_ERROR;
            }
            if(b->table_index<q->bpc.factory_count) break;
            wr(b,R(TUNE_TABLE_CMD),M(TUNE_TABLE_CMD_BPC_CONFIRM));barrier(b);
        }
        advance(b);break;
    case 6:
        if(q->bpc.enabled && q->bpc.factory_enabled && !(rd(b,R(TUNE_TABLE_STATUS))&M(TUNE_TABLE_STATUS_BPC))) return NEON_CAMERA_HW_ERROR;
        advance(b);break;
    case 7:
        if(q->noise.enabled && q->noise.mode==2) {
            for(unsigned i=0;i<17;++i) {
                wr(b,R(TUNE_NR_LUT_ADDR),i);wr(b,R(TUNE_NR_LUT_DATA),q->noise.variance_curve[i]);barrier(b);
                if(rd(b,R(TUNE_NR_LUT_DATA))!=q->noise.variance_curve[i]) return NEON_CAMERA_HW_ERROR;
            }
            wr(b,R(TUNE_TABLE_CMD),M(TUNE_TABLE_CMD_NR_CONFIRM));barrier(b);
        }
        advance(b);break;
    case 8:
        if(q->noise.enabled && q->noise.mode==2 && !(rd(b,R(TUNE_TABLE_STATUS))&M(TUNE_TABLE_STATUS_NR))) return NEON_CAMERA_HW_ERROR;
        advance(b);break;
    case 9:
        if(q->gtm.enabled && q->gtm.manual) {
            wr(b,R(GTM_LUT_ADDR),b->table_index);
            for(unsigned n=0;n<64 && b->table_index<65;++n,++b->table_index) wr(b,R(GTM_LUT_DATA),q->gtm.ratio_q8[b->table_index]);
            barrier(b);
            if(b->table_index<65) break;
            for(unsigned i=0;i<65;++i) {
                wr(b,R(GTM_LUT_ADDR),i);barrier(b);
                if(rd(b,R(GTM_LUT_RDATA))!=q->gtm.ratio_q8[i]) return NEON_CAMERA_HW_ERROR;
            }
        }
        wr(b,R(GTM_CTRL),q->gtm.enabled|((uint32_t)q->gtm.manual<<1));
        advance(b);break;
    case 10:
        wr(b,R(EE_CTRL),(uint32_t)b->resident<<4|((uint32_t)b->resident<<2));
        if(q->ee.enabled) {
            wr(b,R(EE_ALPHA),q->ee.alpha_q15);wr(b,R(EE_BETA),q->ee.beta_q15);
            wr(b,R(EE_CLAMP),q->ee.clamp_pos|((uint32_t)q->ee.clamp_neg<<8));
            wr(b,R(EE_FEATURE_EN),q->ee.activity_enabled|((uint32_t)q->ee.contrast_enabled<<1)|((uint32_t)q->ee.radial_enabled<<2));
            wr(b,R(EE_RADIAL_CENTER),q->ee.center_x2[0]|((uint32_t)q->ee.center_x2[1]<<16));
            for(unsigned i=0;i<3;++i) wr(b,R(EE_RADIAL_R2_TH0)+4*i,q->ee.radial_r2_thresholds[i]);
            wr(b,R(EE_RADIAL_GAIN_01),q->ee.radial_gain_q15[0]|((uint32_t)q->ee.radial_gain_q15[1]<<16));
            wr(b,R(EE_RADIAL_GAIN_23),q->ee.radial_gain_q15[2]|((uint32_t)q->ee.radial_gain_q15[3]<<16));
        }
        advance(b);break;
    case 11:
        if(q->ee.enabled) {
            for(unsigned n=0;n<64 && b->table_index<192;++n,++b->table_index) {
                unsigned index=b->table_index,table=index<64?0u:index<128?1u:index<160?2u:3u;
                unsigned address=index-(table==0?0u:table==1?64u:table==2?128u:160u);
                const uint16_t *values=table==0?q->ee.luma_q15:table==1?q->ee.activity_q15:table==2?q->ee.contrast_pos_q15:q->ee.contrast_neg_q15;
                wr(b,R(EE_LUT_CTRL),table<<1);wr(b,R(EE_LUT_ADDR),address);wr(b,R(EE_LUT_WDATA),values[address]);
                wr(b,R(EE_LUT_ADDR),address);barrier(b);
                if(rd(b,R(EE_LUT_RDATA))!=values[address]) return NEON_CAMERA_HW_ERROR;
            }
            if(b->table_index<192) break;
            wr(b,R(EE_LUT_CTRL),M(EE_LUT_CTRL_PROFILE_LOAD_CONFIRM));barrier(b);
        }
        advance(b);break;
    case 12:
        if(q->ee.enabled && !(rd(b,R(EE_STATUS))&(1u<<(4u+b->resident)))) return NEON_CAMERA_HW_ERROR;
        wr(b,R(EE_CTRL),(uint32_t)b->resident<<4|((uint32_t)b->resident<<2)|q->ee.enabled);
        b->bank_resident[b->bank]=b->resident;
        b->bank_resident_valid[b->bank]=(q->lsc.enabled || q->ee.enabled);
        return NEON_CAMERA_OK;
    default:return NEON_CAMERA_HW_ERROR;
    }
    return NEON_CAMERA_PENDING;
}
