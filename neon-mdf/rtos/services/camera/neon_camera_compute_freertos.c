#include "neon_camera_compute_freertos.h"
static void compute_worker(void *arg)
{
    neon_camera_freertos_t *s=arg;
    for (;;) {
        neon_camera_compute_job_t job;
        if(xQueueReceive(s->compute_jobs,&job,portMAX_DELAY)!=pdTRUE) continue;
        neon_camera_compute_result_t result;
        if((uint32_t)xTaskGetTickCount()-job.deadline<UINT32_C(0x80000000))
            result=(neon_camera_compute_result_t){.serial=job.serial,.key=job.capture.key,.result=NEON_CAMERA_TIMEOUT,.library_status=NEON_ISP_3A_E_STATE};
        else neon_camera_pipeline_compute(s->config.pipeline,&job,&result);
        /* Result capacity was reserved by the owner before the temporal call. */
        configASSERT(xQueueSend(s->compute_results,&result,portMAX_DELAY)==pdTRUE);
        if(s->worker) xTaskNotifyGive(s->worker);
    }
}
neon_camera_result_t neon_camera_compute_create(neon_camera_freertos_t *s)
{
    if(!s->config.pipeline) return NEON_CAMERA_OK;
    s->compute_jobs=xQueueCreate(NEON_CAMERA_COMPUTE_JOBS,sizeof(neon_camera_compute_job_t));
    s->compute_results=xQueueCreate(NEON_CAMERA_COMPUTE_JOBS,sizeof(neon_camera_compute_result_t));
    if(!s->compute_jobs || !s->compute_results) goto fail;
    if(xTaskCreate(compute_worker,"camera_compute",s->config.compute_stack_words,s,
        s->config.compute_priority,&s->compute_worker)!=pdPASS) goto fail;
    return NEON_CAMERA_OK;
fail:
    if(s->compute_jobs) vQueueDelete(s->compute_jobs);
    if(s->compute_results) vQueueDelete(s->compute_results);
    s->compute_jobs=s->compute_results=NULL;
    return NEON_CAMERA_BUSY;
}
void neon_camera_compute_turn(neon_camera_freertos_t *s,uint32_t now)
{
    neon_camera_pipeline_t *p=s->config.pipeline;
    if(!p) return;
    bool capture_fault=s->source_status.error!=NEON_CAMERA_OK || (s->session.config.stream.source==NEON_ISP_SOURCE_STREAM &&
        (s->session.status.hardware.stream_error_seen & ~UINT32_C(0x20))); /* DROP alone is flow control. */
    bool epoch_changed=p->running && (s->session.status.hardware.valid&NEON_ISP_DIAG_RECOVERY) &&
        (p->epoch!=s->session.status.hardware.recovery_sequence || p->generation!=s->session.status.generation);
    if(s->session.stop_requested || s->session.status.state==NEON_CAMERA_FAULTED || capture_fault || epoch_changed)
        neon_camera_pipeline_stop(p);
    neon_camera_compute_result_t result;
    if(!p->running) {
        /* Atomically take back queued work. A job already received by the
         * worker stays pinned until its result returns. */
        neon_camera_compute_job_t cancelled;
        for(unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i) {
            if(xQueueReceive(s->compute_jobs,&cancelled,0)!=pdTRUE) break;
            result=(neon_camera_compute_result_t){.serial=cancelled.serial,.key=cancelled.capture.key,.result=NEON_CAMERA_CANCELLED};
            (void)neon_camera_pipeline_complete(p,&result,now);
        }
    }
    for(unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i) {
        if(xQueueReceive(s->compute_results,&result,0)!=pdTRUE) break;
        (void)neon_camera_pipeline_complete(p,&result,now);
    }
    if(s->session.status.claimed && !capture_fault && !s->session.stop_requested && s->session.status.state!=NEON_CAMERA_FAULTED &&
        (s->session.status.hardware.valid&NEON_ISP_DIAG_RECOVERY)) {
        uint32_t epoch=s->session.status.hardware.recovery_sequence;
        if(p->running && (p->epoch!=epoch || p->generation!=s->session.status.generation))
            neon_camera_pipeline_stop(p);
        if(!p->running && neon_camera_pipeline_idle(p))
            (void)neon_camera_pipeline_start(p,s->session.status.generation,epoch);
    }
    if(s->session.status.claimed && !s->session.stop_requested && s->session.status.state!=NEON_CAMERA_FAULTED) {
        neon_camera_result_t r=neon_camera_pipeline_pump(p,s->session.config.backend,s->session.config.device,now);
        if(r==NEON_CAMERA_HW_ERROR || r==NEON_CAMERA_UNSUPPORTED) {
            neon_camera_pipeline_stop(p);
            (void)neon_camera_session_report_error(&s->session,r);
        }
        if(s->config.feedback) {
            r=neon_camera_feedback_turn(s->config.feedback,&s->session,p,now);
            if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_PENDING && r!=NEON_CAMERA_NO_DATA &&
               r!=NEON_CAMERA_BUSY && r!=NEON_CAMERA_STALE) {
                neon_camera_pipeline_stop(p);
                neon_camera_feedback_cancel(s->config.feedback,&s->session,p);
                (void)neon_camera_session_report_error(&s->session,r);
            }
        }
        neon_camera_compute_job_t job;
        if(p->running && neon_camera_pipeline_job(p,now,&job)==NEON_CAMERA_OK) {
            if(xQueueSend(s->compute_jobs,&job,0)!=pdTRUE) {
                result=(neon_camera_compute_result_t){.serial=job.serial,.key=job.capture.key,.result=NEON_CAMERA_CANCELLED};
                (void)neon_camera_pipeline_complete(p,&result,now);
            }
        }
    }
    else if(s->config.feedback) neon_camera_feedback_cancel(s->config.feedback,&s->session,p);
    neon_camera_pipeline_expire(p,now);
    s->session.compute_pending=s->source_status.source_owned || !neon_camera_pipeline_idle(p);
    s->session.status.pipeline_configured=true;
    s->session.status.compute_pending=s->session.compute_pending;
    s->session.status.capture_quarantined=capture_fault;
    s->session.status.stats_copied=p->copied;
    s->session.status.stats_lost=p->invalid+p->unmatched+p->incomplete+p->saturated+p->stale;
    s->session.status.proposals_ready=p->proposal_count;
    if(s->config.feedback) {
        s->session.status.feedback_queued=s->config.feedback->queued;
        s->session.status.feedback_unchanged=s->config.feedback->unchanged;
        s->session.status.feedback_discarded=s->config.feedback->discarded;
        s->session.status.sensor_blocked=s->config.feedback->blocked;
        s->session.status.sensor_observed=s->config.feedback->observed;
        s->session.status.feedback_error=s->config.feedback->last_error;
    }
}
