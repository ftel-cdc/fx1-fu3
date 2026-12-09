/* Owner assembly / worker envelopes, fake ABI only; no hardware/algorithm evidence. */
#include "test_common.h"
#include "neon_camera_jobs.h"
#include <stdalign.h>
#include <string.h>
extern unsigned host_isp_calls;
extern neon_isp_iq_status_t host_iq_result;
static alignas(16) unsigned char iq_workspace[64];
static neon_camera_pipeline_t p;
static alignas(16) unsigned char workspace[64];
static const unsigned char bins[1]={1};
static neon_isp_stats_sample_t sample;
static bool available;
static neon_camera_result_t read_stats(void *device,unsigned engine,struct neon_isp_stats_sample *s)
{
    (void)device;
    if(!available || engine!=(unsigned)sample.engine) return NEON_CAMERA_NO_DATA;
    *s=sample; available=false; return NEON_CAMERA_OK;
}
static const neon_isp_session_backend_t backend={.read_stats=read_stats};
static void init(void)
{
    p=(neon_camera_pipeline_t){0}; host_isp_calls=0;host_iq_result=NEON_ISP_IQ_OK;
    neon_camera_pipeline_config_t c={.workspace=workspace,.workspace_bytes=sizeof(workspace),
        .sensor_bin=bins,.tuning_bin=bins,.sensor_bytes=1,.tuning_bytes=1,.engines=3,.timeout_ticks=20,
        .algorithm={NEON_ISP_3A_ABI_VERSION,64,48,12,0,NEON_ISP_3A_REPLAY}};
    CHECK_EQ(neon_camera_pipeline_init(&p,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_start(&p,1,5),NEON_CAMERA_OK);
}
static void measurement(unsigned engine,uint32_t frame,uint32_t now)
{
    sample=(neon_isp_stats_sample_t){.engine=(neon_isp_stats_engine_t)engine};
    neon_isp_stats_identity_t id={.valid=true,.frame=frame,.profile=7,.context=10u+engine,.width=64,.height=48};
    if(engine==0) {
        sample.data.aec.identity=id; sample.data.aec.columns=sample.data.aec.rows=1;
        sample.data.aec.zone_width=64; sample.data.aec.zone_height=48; sample.data.aec.domain=1;
    } else { sample.data.awb.identity=id; sample.data.awb.columns=sample.data.awb.rows=1; }
    available=true;
    neon_camera_result_t r=NEON_CAMERA_NO_DATA;
    for(unsigned i=0;i<3 && available;++i) r=neon_camera_pipeline_pump(&p,&backend,&p,now);
    CHECK(!available); CHECK(r==NEON_CAMERA_OK || r==NEON_CAMERA_PENDING || r==NEON_CAMERA_BUSY || r==NEON_CAMERA_STALE);
}
static void evidence(uint32_t frame,bool valid,uint32_t now)
{
    neon_camera_capture_evidence_t e={.key={.generation=1,.recovery_epoch=5,.frame=frame,.profile=7,.context={10,11,12}},
        .effective={123,256,256,256},.source_sequence=frame,.source_sequence_valid=true,.capture_valid=valid,.controls_valid=true};
    CHECK_EQ(neon_camera_pipeline_capture(&p,&e,now),NEON_CAMERA_OK);
}
static void assembly_jobs_and_results(void)
{
    init();
    /* Different engines arrive out of order. No latest-AE/latest-AWB mixing. */
    measurement(1,1,0); measurement(0,2,0);
    neon_camera_compute_job_t j[2];
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j[0]),NEON_CAMERA_NO_DATA);
    measurement(0,1,0); measurement(1,2,0);
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j[0]),NEON_CAMERA_NO_DATA); /* No capture proof. */
    evidence(1,true,0); evidence(2,true,0);
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j[0]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j[1]),NEON_CAMERA_OK);
    CHECK_EQ(j[0].capture.key.frame,1); CHECK_EQ(j[1].capture.key.frame,2);
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j[0]),NEON_CAMERA_BUSY);
    CHECK_EQ(host_isp_calls,0);
    neon_camera_compute_result_t r,out;
    neon_camera_pipeline_compute(&p,&p.jobs[0].job,&r);
    CHECK_EQ(r.result,NEON_CAMERA_OK); CHECK_EQ(host_isp_calls,1);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,1),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,1),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_pipeline_collect(&p,&out),NEON_CAMERA_OK);
    CHECK_EQ(out.key.frame,1); CHECK_EQ(out.capture.effective.exposure_lines,123);
    CHECK_EQ(out.proposal.flags,NEON_ISP_3A_RESULT_AWB_HELD|NEON_ISP_3A_RESULT_REPLAY);
    neon_camera_pipeline_compute(&p,&p.jobs[1].job,&r);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,1),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_collect(&p,&out),NEON_CAMERA_OK); CHECK_EQ(out.key.frame,2);
    CHECK(neon_camera_pipeline_idle(&p));
    measurement(0,3,2); measurement(1,3,2); evidence(3,false,2);
    CHECK_EQ(neon_camera_pipeline_job(&p,2,&j[0]),NEON_CAMERA_NO_DATA);
    CHECK_EQ(p.unmatched,1); CHECK_EQ(host_isp_calls,2);
    measurement(0,4,3); measurement(1,4,3);
    neon_camera_capture_evidence_t wrong={.key={.generation=1,.recovery_epoch=5,.frame=4,.profile=7,.context={10,99,12}},
        .effective={123,256,256,256},.source_sequence=4,.source_sequence_valid=true,.capture_valid=true,.controls_valid=true};
    CHECK_EQ(neon_camera_pipeline_capture(&p,&wrong,3),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_job(&p,3,&j[0]),NEON_CAMERA_NO_DATA);
    CHECK_EQ(host_isp_calls,2); CHECK_EQ(p.unmatched,2);
    measurement(0,5,4); measurement(1,5,4);
    wrong.key.frame=5; wrong.key.context[1]=11; wrong.controls_valid=false;
    CHECK_EQ(neon_camera_pipeline_capture(&p,&wrong,4),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_job(&p,4,&j[0]),NEON_CAMERA_NO_DATA);
    CHECK_EQ(host_isp_calls,2); CHECK_EQ(p.unmatched,3);
    wrong.key.generation=2;
    CHECK_EQ(neon_camera_pipeline_capture(&p,&wrong,4),NEON_CAMERA_STALE);
    measurement(0,6,5); measurement(1,6,5); evidence(6,true,5);
    CHECK_EQ(neon_camera_pipeline_job(&p,5,&j[0]),NEON_CAMERA_OK);
    neon_camera_pipeline_compute(&p,&j[0],&r);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,6),NEON_CAMERA_OK);
    neon_camera_pipeline_stop(&p); /* Already-queued proposals also lose applicability. */
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_pipeline_collect(&p,&out),NEON_CAMERA_OK);
    CHECK_EQ(out.result,NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_OK);
    neon_camera_pipeline_stop(&p);


}
static void stop_expiry_and_saturation(void)
{
    init();
    measurement(0,1,UINT32_MAX-10u); measurement(1,1,UINT32_MAX-10u); evidence(1,true,UINT32_MAX-10u);
    neon_camera_compute_job_t j; neon_camera_compute_result_t r;
    CHECK_EQ(neon_camera_pipeline_job(&p,UINT32_MAX-10u,&j),NEON_CAMERA_OK);
    const neon_camera_stats_snapshot_t *held=j.snapshot;
    neon_camera_pipeline_expire(&p,10);
    CHECK(!neon_camera_pipeline_idle(&p)); /* Deadline does not free worker memory. */
    CHECK_EQ(held->key.frame,1);
    neon_camera_pipeline_compute(&p,&j,&r);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,10),NEON_CAMERA_STALE);
    CHECK(neon_camera_pipeline_idle(&p));
    measurement(0,2,11); measurement(1,2,11); evidence(2,true,11);
    CHECK_EQ(neon_camera_pipeline_job(&p,11,&j),NEON_CAMERA_OK);
    neon_camera_pipeline_stop(&p);
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_BUSY);
    CHECK_EQ(j.snapshot->key.frame,2);
    neon_camera_pipeline_compute(&p,&j,&r);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&r,12),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_collect(&p,&r),NEON_CAMERA_NO_DATA);
    /* Fill incomplete snapshots: decoder still releases incoming samples and
     * reports bounded loss instead of holding hardware for compute. */
    for(uint32_t f=3;f<8;++f) measurement(0,f,13);
    CHECK_EQ(p.saturated,1);
    neon_camera_pipeline_expire(&p,34);
    CHECK_EQ(p.incomplete,4);
    neon_camera_pipeline_stop(&p);
}
static void iq_failure_consumes_temporal_once_and_keeps_borrow(void)
{
    init();neon_camera_pipeline_stop(&p);
    p.config.iq_workspace=iq_workspace;p.config.iq_workspace_bytes=sizeof(iq_workspace);
    static fx1_isp_iq_payload_t startup;
    CHECK_EQ(neon_camera_pipeline_prepare(&p,&startup),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_pipeline_start(&p,1,5),NEON_CAMERA_OK);
    measurement(0,1,0);measurement(1,1,0);evidence(1,true,0);
    neon_camera_compute_job_t j;
    neon_camera_compute_result_t result;
    CHECK_EQ(neon_camera_pipeline_job(&p,0,&j),NEON_CAMERA_OK);
    CHECK_EQ(p.iq_borrow_serial,j.serial);
    host_iq_result=NEON_ISP_IQ_E_UNSUPPORTED;
    neon_camera_pipeline_compute(&p,&j,&result);
    CHECK_EQ(result.result,NEON_CAMERA_UNSUPPORTED);CHECK(!result.iq);
    CHECK_EQ(host_isp_calls,1);CHECK_EQ(p.adapter.last_frame,1);
    /* IQ failure does not rewind the successful 3A temporal update. */
    neon_camera_pipeline_compute(&p,&j,&result);
    CHECK_EQ(result.result,NEON_CAMERA_STALE);CHECK_EQ(host_isp_calls,1);
    neon_camera_pipeline_stop(&p);
    CHECK_EQ(neon_camera_pipeline_release_iq(&p,j.serial),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_BUSY);
    CHECK_EQ(j.snapshot->key.frame,1);
    CHECK_EQ(neon_camera_pipeline_complete(&p,&result,1),NEON_CAMERA_STALE);
    CHECK_EQ(p.iq_borrow_serial,0);CHECK(neon_camera_pipeline_idle(&p));
    host_iq_result=NEON_ISP_IQ_OK;
    CHECK_EQ(neon_camera_pipeline_start(&p,2,6),NEON_CAMERA_OK);
    neon_camera_pipeline_stop(&p);
}
int main(void) { RUN(iq_failure_consumes_temporal_once_and_keeps_borrow); RUN(assembly_jobs_and_results); RUN(stop_expiry_and_saturation); return TEST_REPORT(); }
