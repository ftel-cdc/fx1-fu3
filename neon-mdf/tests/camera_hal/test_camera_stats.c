#include "test_common.h"
#include "neon_camera_stats.h"
#include "isp/platform/fx1/fx1_isp_stats.h"
#include "fx1_isp/fx1_isp_csr.h"
#include <string.h>
#define R(n) FX1_ISP_##n##_OFFSET
/* Indexed-port model checks access order independently from payload values. */
static struct {
    uint32_t reg[0x9000 / 4], index[2], lo[2], acquire, releases, bad_order;
    uint32_t reads,payload_reads,payload_writes;
    bool fail_release;
} hw;
static uint32_t rd(void *u, uint32_t r)
{
    (void)u;++hw.reads;
    if(r==R(TUNE_AEC_DATA_LO) || r==R(TUNE_AEC_DATA_HI) || r==R(TUNE_AF_DATA_LO) || r==R(TUNE_AF_DATA_HI) ||
       r==R(AWB_GLOBAL_SUM_R_L) || r==R(AWB_GLOBAL_SUM_G_L) || r==R(AWB_ZONE_SUM_R_L) || r==R(AWB_ZONE_SUM_G_L))++hw.payload_reads;
    for (unsigned e = 0; e < 2; ++e) {
        uint32_t low = e ? R(TUNE_AF_DATA_LO) : R(TUNE_AEC_DATA_LO);
        uint32_t high = e ? R(TUNE_AF_DATA_HI) : R(TUNE_AEC_DATA_HI);
        uint32_t n = hw.index[e];
        uint64_t value = 0;
        if (!e) {
            if (n == 0 || n == 0x200) value = UINT64_C(33965568000);
            else if (n == 1 || n == 0x201 || (n >= 0x100 && n < 0x140)) value = 8294400;
            else if (n == 4 || n == 5) value = 4095;
        } else {
            if (n == 0x10) value = 3840;
            else if (n == 0x11) value = 2160;
            else if (n == 0x12) value = 65535;
            else if (n >= 0x100 && n < 0x140) value = UINT64_C(0x100000005);
            else if (n >= 0x200 && n < 0x220) value = (n & 1u) ? (2160u << 16) | 3840u : 0;
        }
        if (r == low) { hw.lo[e] = 1; return (uint32_t)value; }
        if (r == high) { if (!hw.lo[e]) ++hw.bad_order; hw.lo[e] = 0; return (uint32_t)(value >> 32); }
    }
    return hw.reg[r / 4];
}
static void wr(void *u, uint32_t r, uint32_t v)
{
    (void)u;
    if(r==R(TUNE_AEC_INDEX) || r==R(TUNE_AF_INDEX) || r==R(AWB_ZONE_ADDR))++hw.payload_writes;
    if (r == R(TUNE_AEC_INDEX) || r == R(TUNE_AF_INDEX)) {
        unsigned e = r == R(TUNE_AF_INDEX); hw.index[e] = v; hw.lo[e] = 0; return;
    }
    const uint32_t cmd[] = {R(TUNE_AEC_CMD),R(AWB_RESULT_CTRL),R(TUNE_AF_CMD)};
    const uint32_t stat[] = {R(TUNE_AEC_STATUS),R(AWB_RESULT_STATUS),R(TUNE_AF_STATUS)};
    for (unsigned e = 0; e < 3; ++e) if (r == cmd[e]) {
        uint32_t lease = e == 1 ? 4u : 1u;
        if (v == 1) { ++hw.acquire; hw.reg[stat[e]/4] |= lease | (e == 1 ? 8u : 0); }
        if (v == 2) { ++hw.releases; if (!hw.fail_release) hw.reg[stat[e]/4] &= ~(e == 1 ? 12u : 1u); }
        return;
    }
    hw.reg[r / 4] = v;
}
static void barrier(void *u) { (void)u; }
static const fx1_isp_io_t io = {NULL, rd, wr, barrier};
static neon_isp_aec_snapshot_t aec;
static neon_isp_awb_snapshot_t awb;
static neon_isp_af_snapshot_t af;
static void setup(void)
{
    memset(&hw, 0, sizeof(hw));
    hw.reg[R(TUNE_CAPS)/4]=FX1_ISP_TUNE_CAPS_RO_MASK;
    hw.reg[R(TUNE_AEC_STATUS)/4] = 2;
    hw.reg[R(TUNE_AEC_RESULT_META)/4] = 0x80000010u;
    hw.reg[R(TUNE_AE_FRAME_SIZE)/4] = (2160u << 16) | 3840u;
    hw.reg[R(TUNE_AE_GRID)/4] = (1u << 16) | 1u;
    hw.reg[R(TUNE_AE_ZONE_SIZE)/4] = (2160u << 16) | 3840u;
    hw.reg[R(TUNE_AEC_FRAME)/4] = UINT32_MAX;
    hw.reg[R(TUNE_AEC_PROFILE)/4] = 7;
    hw.reg[R(AEC_GLOBAL_OE_UE_PERCENT)/4] = 0x64000000u;
}
static void wide_aec_and_ownership(void)
{
    setup();
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec), NEON_CAMERA_OK);
    CHECK(aec.identity.valid); CHECK_EQ(aec.identity.frame, UINT32_MAX);
    CHECK_EQ(aec.global.sum, UINT64_C(33965568000)); CHECK_EQ(aec.zones[0].sum,aec.global.sum);
    CHECK_EQ(aec.global.count,8294400); CHECK_EQ(aec.histogram[63],8294400);
    CHECK_EQ(aec.percent_q8,0x64000000u); CHECK_EQ(aec.domain,1);
    CHECK_EQ(hw.bad_order,0); CHECK_EQ(hw.releases,1); CHECK_EQ(hw.acquire,1);
    hw.reg[R(TUNE_AEC_STATUS)/4]=8; /* FILLING/FILLED cannot be acquired. */
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec),NEON_CAMERA_NO_DATA); CHECK(!aec.identity.valid); CHECK_EQ(hw.acquire,1);
    hw.reg[R(TUNE_AEC_STATUS)/4]=1;
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec),NEON_CAMERA_BUSY); CHECK_EQ(hw.releases,1);
    setup(); hw.reg[R(TUNE_AE_GRID)/4]=0;
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec),NEON_CAMERA_INVALID); CHECK(!aec.identity.valid); CHECK_EQ(hw.releases,1);
    setup(); hw.reg[R(TUNE_CAPS)/4]=0;
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec),NEON_CAMERA_UNSUPPORTED); CHECK_EQ(hw.acquire,0);
    setup(); hw.fail_release=true;
    CHECK_EQ(fx1_isp_stats_aec(&io,&aec),NEON_CAMERA_HW_ERROR); CHECK(!aec.identity.valid);
}
static void awb_and_af_payload(void)
{
    setup(); hw.reg[R(AWB_RESULT_STATUS)/4]=(1u<<16)|(1u<<8)|1u;
    hw.reg[R(TUNE_AWB_FRAME_SIZE)/4]=(2160u<<16)|3840u;
    hw.reg[R(AWB_GLOBAL_SUM_R_L)/4]=0xfffffffeu; hw.reg[R(AWB_GLOBAL_SUM_R_H)/4]=1;
    hw.reg[R(AWB_ZONE_SUM_G_L)/4]=123; hw.reg[R(AWB_ZONE_COUNT)/4]=2;
    CHECK_EQ(fx1_isp_stats_awb(&io,&awb),NEON_CAMERA_OK); CHECK(awb.identity.valid);
    CHECK_EQ(awb.global.red,UINT64_C(0x1fffffffe)); CHECK_EQ(awb.zones[0].green,123); CHECK_EQ(awb.zones[0].cells,2);
    CHECK_EQ(hw.releases,1);
    hw.reg[R(TUNE_AF_STATUS)/4]=2; hw.reg[R(TUNE_AF_FRAME)/4]=0;
    CHECK_EQ(fx1_isp_stats_af(&io,&af),NEON_CAMERA_OK); CHECK(af.identity.valid);
    CHECK_EQ(af.identity.width,3840); CHECK_EQ(af.identity.height,2160);
    CHECK_EQ(af.windows[15].focus,UINT64_C(0x100000005)); CHECK_EQ(af.windows[15].luma,UINT64_C(0x100000005));
    CHECK_EQ(af.windows[15].count,UINT64_C(0x100000005)); CHECK_EQ(af.windows[15].end,(2160u<<16)|3840u);
    CHECK_EQ(hw.bad_order,0); CHECK_EQ(hw.releases,2);
    CHECK_EQ(fx1_isp_stats_af(NULL,&af),NEON_CAMERA_INVALID);
}
static neon_camera_stats_pool_t pool;
static void bounded_snapshots_and_recovery(void)
{
    CHECK_EQ(neon_camera_stats_pool_reset(&pool,1,0),NEON_CAMERA_OK);
    neon_camera_stats_key_t key={.generation=1,.frame=UINT32_MAX,.profile=7};
    neon_camera_stats_lease_t lease,held,more[4]; neon_camera_stats_snapshot_t *view;
    const neon_camera_stats_snapshot_t *read_only;
    CHECK_EQ(neon_camera_stats_begin(&pool,&key,&lease,&view),NEON_CAMERA_OK);
    setup(); CHECK_EQ(fx1_isp_stats_aec(&io,&view->aec),NEON_CAMERA_OK);
    hw.reg[R(AWB_RESULT_STATUS)/4]=(1u<<16)|(1u<<8)|1u;
    hw.reg[R(TUNE_AWB_FRAME_SIZE)/4]=(2160u<<16)|3840u;
    hw.reg[R(AWB_FRAME_ID)/4]=UINT32_MAX; hw.reg[R(TUNE_AWB_PROFILE)/4]=7;
    CHECK_EQ(fx1_isp_stats_awb(&io,&view->awb),NEON_CAMERA_OK);
    hw.reg[R(TUNE_AF_STATUS)/4]=2; hw.reg[R(TUNE_AF_FRAME)/4]=UINT32_MAX; hw.reg[R(TUNE_AF_PROFILE)/4]=7;
    CHECK_EQ(fx1_isp_stats_af(&io,&view->af),NEON_CAMERA_OK); CHECK_EQ(hw.releases,3);
    CHECK_EQ(neon_camera_stats_take(&pool,&held,&read_only),NEON_CAMERA_NO_DATA); /* incomplete is never visible */
    view->awb.identity.context=9;
    CHECK_EQ(neon_camera_stats_publish(&pool,lease,7),NEON_CAMERA_STALE);
    view->awb.identity.context=0;
    CHECK_EQ(neon_camera_stats_publish(&pool,lease,7),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_stats_take(&pool,&held,&read_only),NEON_CAMERA_OK);
    CHECK_EQ(read_only->aec.global.sum,UINT64_C(33965568000));
    CHECK_EQ(neon_camera_stats_begin(&pool,&key,&lease,&view),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_stats_pool_reset(&pool,1,1),NEON_CAMERA_OK);
    CHECK_EQ(read_only->key.recovery_epoch,0); /* held memory was not reused */
    CHECK_EQ(neon_camera_stats_begin(&pool,&key,&lease,&view),NEON_CAMERA_STALE);
    key.recovery_epoch=1;
    for (unsigned i=0;i<3;++i) { key.frame=i; CHECK_EQ(neon_camera_stats_begin(&pool,&key,&more[i],&view),NEON_CAMERA_OK); }
    key.frame=3; CHECK_EQ(neon_camera_stats_begin(&pool,&key,&more[3],&view),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_stats_release(&pool,held),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_stats_release(&pool,held),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_stats_begin(&pool,&key,&more[3],&view),NEON_CAMERA_OK);
    for (unsigned i=0;i<4;++i) CHECK_EQ(neon_camera_stats_release(&pool,more[i]),NEON_CAMERA_OK);
}
static unsigned selector_calls;
static bool discard_selected(void *user,unsigned engine,uint32_t frame,uint32_t profile,uint32_t context)
{
    (void)user;(void)context;++selector_calls;
    const uint32_t stat[]={R(TUNE_AEC_STATUS),R(AWB_RESULT_STATUS),R(TUNE_AF_STATUS)};
    CHECK(hw.reg[stat[engine]/4]&(engine==1?4u:1u));
    CHECK_EQ(frame,UINT32_MAX);CHECK_EQ(profile,7);
    return false;
}
static void identity_only_drain(void)
{
    static neon_isp_aec_snapshot_t saved;
    setup();selector_calls=0;memset(&aec,0xa5,sizeof(aec));saved=aec;
    CHECK_EQ(fx1_isp_stats_aec_selected(&io,&aec,discard_selected,NULL),NEON_CAMERA_CANCELLED);
    CHECK_EQ(selector_calls,1);CHECK_EQ(hw.acquire,1);CHECK_EQ(hw.releases,1);
    CHECK_EQ(hw.payload_reads,0);CHECK_EQ(hw.payload_writes,0);CHECK(hw.reads<16);
    CHECK(!memcmp(&saved,&aec,sizeof(aec)));
    setup();hw.reg[R(AWB_RESULT_STATUS)/4]=1;hw.reg[R(AWB_FRAME_ID)/4]=UINT32_MAX;hw.reg[R(TUNE_AWB_PROFILE)/4]=7;
    CHECK_EQ(fx1_isp_stats_awb_selected(&io,&awb,discard_selected,NULL),NEON_CAMERA_CANCELLED);
    CHECK_EQ(hw.acquire,1);CHECK_EQ(hw.releases,1);CHECK_EQ(hw.payload_reads,0);CHECK_EQ(hw.payload_writes,0);
    setup();hw.reg[R(TUNE_AF_STATUS)/4]=2;hw.reg[R(TUNE_AF_FRAME)/4]=UINT32_MAX;hw.reg[R(TUNE_AF_PROFILE)/4]=7;
    CHECK_EQ(fx1_isp_stats_af_selected(&io,&af,discard_selected,NULL),NEON_CAMERA_CANCELLED);
    CHECK_EQ(hw.acquire,1);CHECK_EQ(hw.releases,1);CHECK_EQ(hw.payload_reads,0);CHECK_EQ(hw.payload_writes,0);
    setup();hw.fail_release=true;
    CHECK_EQ(fx1_isp_stats_aec_selected(&io,&aec,discard_selected,NULL),NEON_CAMERA_HW_ERROR);
    CHECK_EQ(hw.releases,1);unsigned calls=selector_calls;
    CHECK_EQ(fx1_isp_stats_aec_selected(&io,&aec,discard_selected,NULL),NEON_CAMERA_BUSY);
    CHECK_EQ(selector_calls,calls);CHECK_EQ(hw.acquire,1); /* never steal lease */
}
int main(void) { RUN(identity_only_drain); RUN(wide_aec_and_ownership); RUN(awb_and_af_payload); RUN(bounded_snapshots_and_recovery); return TEST_REPORT(); }
