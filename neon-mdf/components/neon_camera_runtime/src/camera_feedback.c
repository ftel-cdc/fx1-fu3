#include "neon_camera_feedback.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include <string.h>
_Static_assert(sizeof(fx1_isp_profile_t)<=NEON_CAMERA_PROFILE_BYTES,"Native IQ payload exceeds pool slot");
static neon_camera_controls_t proposed(const neon_camera_compute_result_t *r)
{
    return (neon_camera_controls_t){.valid=NEON_CAMERA_CONTROL_EXPOSURE|NEON_CAMERA_CONTROL_ANALOGUE_GAIN,
        .exposure_lines=r->proposal.proposed.exposure_lines,.analogue_gain_q8=r->proposal.proposed.analog_gain_q8};
}
static neon_camera_controls_t isp_controls(const fx1_isp_iq_payload_t *q)
{
    return (neon_camera_controls_t){.valid=NEON_CAMERA_CONTROL_WB_RED|NEON_CAMERA_CONTROL_WB_BLUE|NEON_CAMERA_CONTROL_DIGITAL_GAIN,
        .wb_red_q8=q->wb.enabled?q->wb.gain_q8[0]:256u,.wb_blue_q8=q->wb.enabled?q->wb.gain_q8[2]:256u,
        .digital_gain_q8=q->dg.enabled?q->dg.gain_q8:256u};
}
static void remember(neon_camera_feedback_t *f,uint64_t generation,uint64_t serial,uint32_t context,neon_camera_controls_t value,neon_camera_iq_trace_t source)
{
    unsigned i=f->isp_cursor++%14u;f->isp_history[i].generation=generation;f->isp_history[i].serial=serial;f->isp_history[i].value=value;
    f->isp_history[i].context=context;
    f->isp_history[i].source=source;
}
void neon_camera_feedback_baseline(neon_camera_feedback_t *f,const neon_camera_session_t *s)
{
    if(f) remember(f,s->status.generation,s->pending_payload.serial,f->statistics.context,f->startup_isp,
        (neon_camera_iq_trace_t){.gain_q8=f->startup_gain});
}
neon_camera_result_t neon_camera_feedback_prepare(neon_camera_feedback_t *f,neon_camera_pipeline_t *p,
    const fx1_isp_statistics_config_t *stats,const neon_camera_feedback_port_t *port,fx1_isp_profile_t *baseline,uint32_t id)
{
    if(!f || !p || !stats || !port || !port->capture || !baseline || f->have_pending || f->have_staged) return NEON_CAMERA_INVALID;
    for(unsigned i=0;i<NEON_CAMERA_CONTROL_RECORDS;++i)
        if(f->controls.records[i].live && f->controls.records[i].accepted &&
           (f->controls.records[i].observed&f->controls.records[i].accepted)!=f->controls.records[i].accepted) return NEON_CAMERA_BUSY;
    neon_camera_result_t r=neon_camera_pipeline_prepare(p,&baseline->iq);
    if(r!=NEON_CAMERA_OK) return r;
    baseline->abi=FX1_ISP_PROFILE_ABI;baseline->statistics=*stats;
    fx1_isp_statistics_config_t *s=&baseline->statistics;
    if(s->engines!=p->config.engines || (s->engines&3u)!=3u || s->ae_source!=0) return NEON_CAMERA_UNSUPPORTED;
    s->ae_columns=(uint16_t)p->startup.aec_columns;s->ae_rows=(uint16_t)p->startup.aec_rows;
    s->awb_columns=(uint16_t)p->startup.awb_columns;s->awb_rows=(uint16_t)p->startup.awb_rows;
    s->awb_ue=(uint16_t)p->startup.awb_ue_raw12;s->awb_oe=(uint16_t)p->startup.awb_oe_raw12;
    s->context=id;
    if(!fx1_isp_iq_valid(baseline)) return NEON_CAMERA_UNSUPPORTED;
    *f=(neon_camera_feedback_t){.port=*port,.statistics=*s,.startup_isp=isp_controls(&baseline->iq),
        .startup_gain=p->startup.initial.analog_gain_q8,.next_profile_id=id+1u};
    return NEON_CAMERA_OK;
}
void neon_camera_feedback_cancel(neon_camera_feedback_t *f,neon_camera_session_t *s,neon_camera_pipeline_t *p)
{
    if(!f) return;
    if(f->have_staged) { (void)neon_camera_profile_release(&s->profiles,f->staged);f->have_staged=false; }
    if(f->have_pending) { (void)neon_camera_pipeline_release_iq(p,f->pending.serial);f->have_pending=false; }
    neon_camera_compute_result_t r;
    while(neon_camera_pipeline_collect(p,&r)==NEON_CAMERA_OK) (void)neon_camera_pipeline_release_iq(p,r.serial);
}
static neon_camera_result_t captures(neon_camera_feedback_t *f,neon_camera_session_t *s,neon_camera_pipeline_t *p,uint32_t now)
{
    /* Oldest retained output metadata first; no guessed sensor/ingress mapping. */
    for(unsigned n=0;n<4;++n) {
        const neon_camera_frame_t *frame=NULL;
        for(unsigned i=0;i<NEON_CAMERA_HISTORY_SIZE;++i) {
            const neon_camera_frame_t *v=&s->history[i];
            if(v->generation==s->status.generation && v->lease>f->last_capture_lease && (!frame || v->lease<frame->lease)) frame=v;
        }
        if(!frame) break;
        neon_camera_frame_t attributed=*frame;
        const neon_camera_controls_t *isp=NULL;
        const neon_camera_iq_trace_t *trace=NULL;
        uint32_t context=0;
        for(unsigned i=0;i<14;++i) if(f->isp_history[i].generation==frame->generation && f->isp_history[i].serial==frame->profile_serial)
            {isp=&f->isp_history[i].value;context=f->isp_history[i].context;trace=&f->isp_history[i].source;}
        if(!isp) {f->last_capture_lease=frame->lease;++f->discarded;continue;}
        attributed.effective=*isp;
        attributed.iq_source=*trace;
        for(unsigned i=0;i<NEON_CAMERA_HISTORY_SIZE+NEON_ISP_SESSION_SLOTS;++i) {
            neon_camera_frame_t *v=i<NEON_CAMERA_HISTORY_SIZE?&s->history[i]:&s->frames[i-NEON_CAMERA_HISTORY_SIZE];
            if(v->generation!=frame->generation || v->lease!=frame->lease) continue;
            v->effective.wb_red_q8=isp->wb_red_q8;v->effective.wb_blue_q8=isp->wb_blue_q8;
            v->effective.digital_gain_q8=isp->digital_gain_q8;v->effective.valid|=isp->valid;v->iq_source=*trace;
        }
        neon_camera_capture_evidence_t e={.key={.generation=frame->generation,.recovery_epoch=frame->recovery_sequence,
            .frame=frame->identity.ingress_frame,.profile=frame->identity.profile_id,.context={context,context,context}},
            .effective={.wb_red_q8=isp->wb_red_q8,.wb_blue_q8=isp->wb_blue_q8}};
        neon_camera_result_t r=f->port.capture(f->port.user,&attributed,&e);
        if(r==NEON_CAMERA_NO_DATA || r==NEON_CAMERA_BUSY) return r;
        if(r==NEON_CAMERA_STALE) { f->last_capture_lease=frame->lease;++f->discarded;continue; }
        if(r!=NEON_CAMERA_OK) return r;
        bool contexts=true;
        for(unsigned i=0;i<3;++i) if(p->config.engines&(1u<<i)) contexts &= e.key.context[i]==context;
        if(!e.capture_valid || !e.controls_valid || !e.source_sequence_valid ||
            e.key.generation!=frame->generation || e.key.frame!=frame->identity.ingress_frame ||
            e.key.profile!=frame->identity.profile_id || !frame->recovery_sequence_valid ||
            e.key.recovery_epoch!=frame->recovery_sequence || !contexts || e.effective.wb_red_q8!=isp->wb_red_q8 ||
            e.effective.wb_blue_q8!=isp->wb_blue_q8) {
            f->last_capture_lease=frame->lease;++f->discarded;continue;
        }
        r=neon_camera_pipeline_capture(p,&e,now);
        if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_STALE) return r;
        if(r==NEON_CAMERA_OK) {
            neon_camera_controls_t effective={.valid=NEON_CAMERA_CONTROL_ALL,.exposure_lines=e.effective.exposure_lines,
                .analogue_gain_q8=e.effective.analog_gain_q8,.wb_red_q8=e.effective.wb_red_q8,.wb_blue_q8=e.effective.wb_blue_q8};
            effective.digital_gain_q8=isp->digital_gain_q8;
            for(unsigned i=0;i<NEON_CAMERA_HISTORY_SIZE;++i)
                if(s->history[i].generation==e.key.generation && s->history[i].identity.ingress_frame==e.key.frame)
                    s->history[i].effective=effective;
            for(unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i)
                if(s->frames[i].generation==e.key.generation && s->frames[i].identity.ingress_frame==e.key.frame)
                    s->frames[i].effective=effective;
        }
        f->last_capture_lease=frame->lease;
    }
    return NEON_CAMERA_OK;
}
static neon_camera_result_t control_submit(neon_camera_feedback_t *f,neon_camera_session_t *s)
{
    if(f->control_submitted) return NEON_CAMERA_OK;
    neon_camera_controls_t value=proposed(&f->pending);
    neon_camera_control_frame_t measured={.generation=f->pending.key.generation,
        .recovery_epoch=f->pending.key.recovery_epoch,.ingress_frame=f->pending.key.frame,.ingress_valid=true,
        .source_sequence=f->pending.capture.source_sequence};
    /* Reuse only acknowledged records whose complete evidence is no longer
     * pending. Unobserved accepted commands cannot disappear on pool pressure. */
    for(unsigned i=0;i<NEON_CAMERA_CONTROL_RECORDS;++i) {
        neon_camera_control_record_t *r=&f->controls.records[i];
        if(r->live && r->acceptance_recorded && (!r->accepted || r->effective_observed))
            (void)neon_camera_control_release(&f->controls,r->serial);
    }
    neon_camera_result_t r=neon_camera_control_propose(&f->controls,&measured,&value,&f->control_serial);
    if(r!=NEON_CAMERA_OK) return r;
    uint32_t accepted=0;
    r=f->port.submit?f->port.submit(f->port.user,f->control_serial,&value,&accepted):NEON_CAMERA_UNSUPPORTED;
    if(r==NEON_CAMERA_BUSY) {
        /* No transfer on BUSY. Retire this unaccepted bookkeeping record and
         * retry later with an explicit new serial. */
        (void)neon_camera_control_accept(&f->controls,f->control_serial,0,NEON_CAMERA_BUSY);
        return r;
    }
    if(accepted&~value.valid) return NEON_CAMERA_HW_ERROR;
    (void)neon_camera_control_accept(&f->controls,f->control_serial,accepted,(int32_t)r);
    f->control_submitted=true;
    if(r!=NEON_CAMERA_OK) { ++f->blocked;f->last_error=r; }
    /* These are proposals associated with the measured frame, never effective. */
    value.valid|=NEON_CAMERA_CONTROL_WB_RED|NEON_CAMERA_CONTROL_WB_BLUE;
    value.wb_red_q8=f->pending.proposal.proposed.wb_red_q8;value.wb_blue_q8=f->pending.proposal.proposed.wb_blue_q8;
    for(unsigned i=0;i<NEON_CAMERA_HISTORY_SIZE;++i)
        if(s->history[i].generation==measured.generation && s->history[i].identity.ingress_frame==measured.ingress_frame)
            s->history[i].proposed=value;
    for(unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i)
        if(s->frames[i].generation==measured.generation && s->frames[i].identity.ingress_frame==measured.ingress_frame)
            s->frames[i].proposed=value;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_feedback_turn(neon_camera_feedback_t *f,neon_camera_session_t *s,neon_camera_pipeline_t *p,uint32_t now)
{
    if(!f || !s || !p) return NEON_CAMERA_INVALID;
    if(f->port.observe) for(unsigned i=0;i<2;++i) {
        uint64_t serial=0;neon_camera_control_frame_t frame={0};neon_camera_controls_t value={0};
        neon_camera_result_t r=f->port.observe(f->port.user,&serial,&frame,&value);
        if(r==NEON_CAMERA_NO_DATA || r==NEON_CAMERA_BUSY) break;
        if(r!=NEON_CAMERA_OK) return r;
        r=neon_camera_control_observe(&f->controls,serial,&frame,&value);
        if(r!=NEON_CAMERA_OK) return r;
        ++f->observed;
    }
    if(s->stop_requested || s->status.state==NEON_CAMERA_FAULTED || !p->running) {
        neon_camera_feedback_cancel(f,s,p);return NEON_CAMERA_NO_DATA;
    }
    neon_camera_result_t captured=captures(f,s,p,now);
    if(captured!=NEON_CAMERA_OK && captured!=NEON_CAMERA_BUSY && captured!=NEON_CAMERA_NO_DATA && captured!=NEON_CAMERA_STALE) return captured;
    if(!f->have_pending) {
        neon_camera_result_t r=neon_camera_pipeline_collect(p,&f->pending);
        if(r!=NEON_CAMERA_OK) return r;
        f->have_pending=true;f->control_submitted=false;f->deadline=now+p->config.timeout_ticks;
    }
    if(f->pending.result!=NEON_CAMERA_OK || (!f->pending.iq && !f->have_staged) ||
       f->pending.key.generation!=s->status.generation || f->pending.key.recovery_epoch!=p->epoch) {
        neon_camera_result_t reason=f->pending.result==NEON_CAMERA_OK?NEON_CAMERA_STALE:f->pending.result;
        ++f->discarded;neon_camera_feedback_cancel(f,s,p);return reason;
    }
    if(now-f->deadline<UINT32_C(0x80000000)) {
        ++f->discarded;neon_camera_feedback_cancel(f,s,p);return NEON_CAMERA_TIMEOUT;
    }
    neon_camera_result_t r=control_submit(f,s);
    if(r!=NEON_CAMERA_OK) return r;
    if(!f->have_staged && s->active_payload_live) {
        neon_isp_session_profile_t active;
        if(neon_camera_profile_view(&s->profiles,s->active_payload,&active)==NEON_CAMERA_OK && active.bytes==sizeof(fx1_isp_profile_t)) {
            const fx1_isp_profile_t *current=active.data;
            if(!memcmp(&current->iq,f->pending.iq,sizeof(current->iq))) {
                /* Same authored values: keep the real active ID/context and
                 * avoid a needless table reload and epoch drain barrier. */
                (void)neon_camera_pipeline_release_iq(p,f->pending.serial);
                f->have_pending=false;++f->unchanged;return NEON_CAMERA_OK;
            }
        }
    }
    if(!f->have_staged) {
        void *data;
        r=neon_camera_profile_reserve(&s->profiles,sizeof(fx1_isp_profile_t),f->next_profile_id,&f->staged,&data);
        if(r!=NEON_CAMERA_OK) return r;
        f->have_staged=true;
        fx1_isp_profile_t *profile=data;
        profile->abi=FX1_ISP_PROFILE_ABI;profile->iq=*f->pending.iq;profile->statistics=f->statistics;
        profile->statistics.context=f->next_profile_id;
        neon_camera_iq_trace_t trace={.source_sequence=f->pending.capture.source_sequence,
            .measured_frame=f->pending.key.frame,.measured_profile=f->pending.key.profile,
            .algorithm_flags=f->pending.proposal.flags,.exposure_lines=f->pending.capture.effective.exposure_lines,
            .gain_q8=f->pending.capture.effective.analog_gain_q8,.cct_kelvin=f->pending.proposal.cct_kelvin,
            .lux_index_q16_16=f->pending.proposal.lux_index_q16_16,.measured_valid=true};
        remember(f,s->status.generation,f->staged.serial,profile->statistics.context,isp_controls(&profile->iq),trace);
        /* The owner copy ends the compute scratch borrow; retrying APPLY uses
         * staged storage, not the worker output. */
        (void)neon_camera_pipeline_release_iq(p,f->pending.serial);
        f->pending.iq=NULL;
        if(!fx1_isp_iq_valid(profile)) return NEON_CAMERA_UNSUPPORTED;
    }
    r=neon_camera_session_apply_staged(s,f->staged,NEON_ISP_APPLY_NEXT,0,s->status.hardware.next_frame);
    if(r==NEON_CAMERA_PENDING || r==NEON_CAMERA_HW_ERROR || r==NEON_CAMERA_TIMEOUT) {
        f->have_staged=false;f->have_pending=false;
        if(r==NEON_CAMERA_PENDING) { ++f->queued;++f->next_profile_id; }
    }
    return r;
}
