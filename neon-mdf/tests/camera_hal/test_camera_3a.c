/* ABI call/ownership tests using a fake distribution. This is not algorithm,
 * binary-format or image-quality evidence for the real RV32 archive. */
#include "test_common.h"
#include "neon_camera_3a.h"
#include <stdalign.h>
#include <string.h>
static unsigned calls, resets;
static fpt_3a_status_t process_result;
static const void *expected_sensor, *expected_tuning;
size_t fpt_3a_context_size(void) { return 64; }
size_t fpt_3a_context_alignment(void) { return 16; }
fpt_3a_status_t fpt_3a_init(void *m, size_t n, const fpt_3a_config_t *c,
    const void *sensor, size_t sn, const void *tuning, size_t tn, fpt_3a_info_t *i)
{
    CHECK(m); CHECK(n>=64); CHECK_EQ(c->abi_version,FPT_3A_ABI_VERSION);
    CHECK(sensor==expected_sensor); CHECK(tuning==expected_tuning); CHECK_EQ(sn,1); CHECK_EQ(tn,1);
    *i=(fpt_3a_info_t){.aec_columns=1,.aec_rows=1,.awb_columns=3,.awb_rows=1};
    return FPT_3A_OK;
}
fpt_3a_status_t fpt_3a_process(void *m, const fpt_3a_stats_t *s, const fpt_3a_controls_t *e, fpt_3a_result_t *r)
{
    CHECK(m); ++calls;
    CHECK_EQ(s->awb_populations_valid,0); CHECK_EQ(s->aec_sum,UINT64_C(33965568000));
    CHECK_EQ(s->awb_zones[0].sample_count,640); CHECK_EQ(s->awb_zones[1].sample_count,704);
    CHECK_EQ(s->awb_zones[2].sample_count,704); CHECK_EQ(s->awb_zones[0].count,1);
    for (unsigned i=0;i<3;++i) { CHECK_EQ(s->awb_zones[i].ue_count,0); CHECK_EQ(s->awb_zones[i].oe_count,0); }
    CHECK_EQ(e->exposure_lines,123);
    *r=(fpt_3a_result_t){.frame_id=s->frame_id,.context_id=s->context_id,
        .flags=FPT_3A_RESULT_AWB_HELD|FPT_3A_RESULT_REPLAY,.proposed=*e};
    return process_result;
}
void fpt_3a_reset(void *m) { CHECK(m); ++resets; }
static neon_camera_stats_snapshot_t stats;
static neon_fpt_3a_adapter_t adapter;
static alignas(16) unsigned char workspace[64];
static void mapping_and_temporal_identity(void)
{
    const unsigned char sensor=1,tuning=2;
    expected_sensor=&sensor; expected_tuning=&tuning;
    fpt_3a_config_t c={FPT_3A_ABI_VERSION,64,32,12,0,FPT_3A_REPLAY};
    CHECK_EQ(neon_fpt_3a_init(&adapter,workspace+1,63,&c,&sensor,1,&tuning,1,1,2),FPT_3A_E_PARAM);
    c.flags|=FPT_3A_REPLAY_UNSCREENED_AWB;
    CHECK_EQ(neon_fpt_3a_init(&adapter,workspace,64,&c,&sensor,1,&tuning,1,1,2),FPT_3A_E_PARAM);
    c.flags=FPT_3A_REPLAY;
    CHECK_EQ(neon_fpt_3a_init(&adapter,workspace,64,&c,&sensor,1,&tuning,1,1,2),FPT_3A_OK);
    CHECK(adapter.sensor_bin==&sensor); CHECK(adapter.tuning_bin==&tuning);
    stats.key=(neon_camera_stats_key_t){.generation=1,.recovery_epoch=2,.frame=UINT32_MAX,.profile=7,.context={10,20,30}};
    stats.aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=UINT32_MAX,.profile=7,.context=10,.width=64,.height=32};
    stats.awb.identity=stats.aec.identity; stats.awb.identity.context=20;
    stats.aec.columns=stats.aec.rows=1; stats.aec.zone_width=64; stats.aec.zone_height=32; stats.aec.domain=1;
    stats.awb.columns=3; stats.awb.rows=1; stats.awb.zones[0].cells=1;
    stats.aec.global.sum=UINT64_C(33965568000);
    fpt_3a_controls_t effective={.exposure_lines=123}; fpt_3a_result_t out={0}; fpt_3a_status_t lib;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,false,&out,&lib),NEON_CAMERA_NO_DATA); CHECK_EQ(calls,0);
    stats.awb.identity.frame=1;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_STALE); CHECK_EQ(calls,0);
    stats.awb.identity.frame=UINT32_MAX;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_OK);
    CHECK_EQ(out.flags,FPT_3A_RESULT_AWB_HELD|FPT_3A_RESULT_REPLAY);
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_STALE); CHECK_EQ(calls,1);
    stats.key.frame=stats.aec.identity.frame=stats.awb.identity.frame=0; /* legal wrap */
    process_result=FPT_3A_E_STATS;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_UNSUPPORTED);
    CHECK_EQ(adapter.last_frame,UINT32_MAX); CHECK_EQ(lib,FPT_3A_E_STATS);
    process_result=FPT_3A_OK;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_OK); CHECK_EQ(adapter.last_frame,0);
    stats.key.recovery_epoch=3;
    CHECK_EQ(neon_fpt_3a_process(&adapter,&stats,&effective,true,&out,&lib),NEON_CAMERA_STALE);
    neon_fpt_3a_reset(&adapter); CHECK_EQ(resets,1); CHECK(!adapter.initialized); CHECK(!adapter.sensor_bin);
}
int main(void) { RUN(mapping_and_temporal_identity); return TEST_REPORT(); }
