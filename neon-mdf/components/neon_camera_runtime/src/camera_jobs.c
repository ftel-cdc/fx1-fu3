#include "neon_camera_jobs.h"
#include <string.h>
static bool elapsed(uint32_t now, uint32_t deadline)
{ return now - deadline < UINT32_C(0x80000000); }
static bool same_key(const neon_camera_stats_key_t *a, const neon_camera_stats_key_t *b)
{
    return a->generation == b->generation && a->recovery_epoch == b->recovery_epoch &&
        a->frame == b->frame && a->profile == b->profile;
}
neon_camera_result_t neon_camera_pipeline_init(neon_camera_pipeline_t *p, const neon_camera_pipeline_config_t *c)
{
    if (!p || !c) return NEON_CAMERA_INVALID;
    if (p->running || p->proposal_count || !neon_camera_pipeline_idle(p)) return NEON_CAMERA_BUSY;
    if ((c->engines & 3u) != 3u || (c->engines & ~7u) || !c->timeout_ticks ||
        c->timeout_ticks > INT32_MAX || !c->workspace || !c->workspace_bytes ||
        !c->sensor_bin || !c->sensor_bytes || !c->tuning_bin || !c->tuning_bytes)
        return NEON_CAMERA_INVALID;
    /* AF transport may be requested; these fixed-focus adapters never actuate a lens. */
    neon_isp_3a_reset(&p->adapter); /* No live jobs; end the previous binary/workspace borrow. */
    neon_isp_iq_reset(&p->iq_adapter);
    p->prepared=false;
    p->config = *c;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_pipeline_prepare(neon_camera_pipeline_t *p,fx1_isp_iq_payload_t *out)
{
    if(!p || !out || p->running || !neon_camera_pipeline_idle(p) || p->proposal_count) return NEON_CAMERA_BUSY;
    const neon_camera_pipeline_config_t *c=&p->config;
    if(!c->iq_workspace || !c->iq_workspace_bytes) return NEON_CAMERA_INVALID;
    uintptr_t aw=(uintptr_t)c->workspace,iw=(uintptr_t)c->iq_workspace;
    if(aw<=iw ? iw-aw<c->workspace_bytes : aw-iw<c->iq_workspace_bytes) return NEON_CAMERA_INVALID;
    neon_isp_3a_reset(&p->adapter);neon_isp_iq_reset(&p->iq_adapter);p->prepared=false;
    neon_isp_3a_status_t r=neon_isp_3a_init(&p->adapter,c->workspace,c->workspace_bytes,&c->algorithm,
        c->sensor_bin,c->sensor_bytes,c->tuning_bin,c->tuning_bytes,1,0);
    if(r!=NEON_ISP_3A_OK) return NEON_CAMERA_UNSUPPORTED;
    p->startup=p->adapter.info;
    neon_isp_iq_config_t iq={NEON_ISP_IQ_ABI_VERSION,c->algorithm.width,c->algorithm.height,c->algorithm.raw_bits,c->algorithm.bayer_pattern};
    if(neon_isp_iq_init(&p->iq_adapter,c->iq_workspace,c->iq_workspace_bytes,&iq,
        c->sensor_bin,c->sensor_bytes,c->tuning_bin,c->tuning_bytes)!=NEON_ISP_IQ_OK) return NEON_CAMERA_UNSUPPORTED;
    if(neon_isp_iq_startup(&p->iq_adapter,&p->startup,out)!=NEON_ISP_IQ_OK) return NEON_CAMERA_UNSUPPORTED;
    /* Attribute the actual baseline WB, including a fixed authored startup
     * leaf when AWB startup is disabled. No startup CCT becomes measured. */
    p->startup.initial.wb_red_q8=out->wb.enabled?out->wb.gain_q8[0]:256u;
    p->startup.initial.wb_blue_q8=out->wb.enabled?out->wb.gain_q8[2]:256u;
    p->prepared=true;return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_pipeline_release_iq(neon_camera_pipeline_t *p,uint64_t serial)
{
    if(!p || !serial || p->iq_borrow_serial!=serial) return NEON_CAMERA_STALE;
    for(unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i)
        if(p->jobs[i].live && p->jobs[i].job.serial==serial) return NEON_CAMERA_BUSY;
    p->iq_borrow_serial=0;return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_pipeline_start(neon_camera_pipeline_t *p, uint64_t generation, uint32_t epoch)
{
    if (!p || !generation || !p->config.workspace || p->run_serial==UINT64_MAX) return NEON_CAMERA_INVALID;
    if(p->config.iq_workspace && !p->prepared) return NEON_CAMERA_INVALID;
    if (p->running || p->proposal_count || !neon_camera_pipeline_idle(p)) return NEON_CAMERA_BUSY;
    ++p->run_serial;
    p->have_enqueued_frame=false;
    p->generation = generation; p->epoch = epoch; p->running = true;
    p->proposal_count = p->proposal_head = p->engine_cursor = 0;
    memset(p->capture_live, 0, sizeof(p->capture_live));
    return neon_camera_stats_pool_reset(&p->pool, generation, epoch);
}
void neon_camera_pipeline_stop(neon_camera_pipeline_t *p)
{
    if (!p) return;
    p->running = false;
    for(unsigned i=0;i<p->proposal_count;++i)
        p->proposals[(p->proposal_head+i)%NEON_CAMERA_PROPOSALS].result=NEON_CAMERA_STALE;
    /* HELD jobs retain storage until the worker returns, including on timeout. */
    for (unsigned i=0;i<NEON_CAMERA_STATS_SLOTS;++i)
        if (p->pool.slots[i].state != NEON_CAMERA_STATS_HELD) p->pool.slots[i].state = NEON_CAMERA_STATS_FREE;
    for (unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i) if (p->jobs[i].live) p->jobs[i].expired = true;
}
bool neon_camera_pipeline_idle(const neon_camera_pipeline_t *p)
{
    if (!p) return true;
    for (unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i) if (p->jobs[i].live) return false;
    return p->iq_borrow_serial==0;
}
neon_camera_result_t neon_camera_pipeline_capture(neon_camera_pipeline_t *p, const neon_camera_capture_evidence_t *e, uint32_t now)
{
    if (!p || !e) return NEON_CAMERA_INVALID;
    if (!p->running || e->key.generation != p->generation || e->key.recovery_epoch != p->epoch) return NEON_CAMERA_STALE;
    if(p->have_enqueued_frame && (e->key.frame-p->last_enqueued_frame==0 ||
        e->key.frame-p->last_enqueued_frame>=UINT32_C(0x80000000))) return NEON_CAMERA_STALE;
    for (unsigned i=0;i<NEON_CAMERA_CAPTURE_RECORDS;++i) {
        if (p->capture_live[i] && same_key(&p->captures[i].key, &e->key)) return NEON_CAMERA_BUSY;
    }
    for (unsigned i=0;i<NEON_CAMERA_CAPTURE_RECORDS;++i) if (!p->capture_live[i]) {
        p->captures[i]=*e; p->capture_live[i]=true; p->capture_created[i]=now; return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_BUSY; /* Never replace unconsumed capture evidence. */
}
void neon_camera_pipeline_expire(neon_camera_pipeline_t *p, uint32_t now)
{
    if (!p) return;
    for(unsigned i=0;i<NEON_CAMERA_CAPTURE_RECORDS;++i)
        if(p->capture_live[i] && elapsed(now,p->capture_created[i]+p->config.timeout_ticks)) p->capture_live[i]=false;
    for (unsigned i=0;i<NEON_CAMERA_STATS_SLOTS;++i)
        if ((p->pool.slots[i].state == NEON_CAMERA_STATS_BUILDING || p->pool.slots[i].state == NEON_CAMERA_STATS_READY) &&
            elapsed(now,p->created[i]+p->config.timeout_ticks)) {
            const neon_camera_stats_key_t *key=&p->pool.slots[i].snapshot.key;
            for(unsigned c=0;c<NEON_CAMERA_CAPTURE_RECORDS;++c)
                if(p->capture_live[c] && same_key(&p->captures[c].key,key)) p->capture_live[c]=false;
            p->pool.slots[i].state=NEON_CAMERA_STATS_FREE; ++p->incomplete;
        }
    for(unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i)
        if(p->jobs[i].live && elapsed(now,p->jobs[i].job.deadline)) p->jobs[i].expired=true;
}
neon_camera_result_t neon_camera_pipeline_pump(neon_camera_pipeline_t *p, const neon_isp_session_backend_t *b, void *device, uint32_t now)
{
    if(!p || !b || !b->read_stats || !device) return NEON_CAMERA_INVALID;
    neon_camera_pipeline_expire(p,now);
    unsigned engine=p->engine_cursor;
    for(unsigned n=0;n<3;++n) {
        engine=p->engine_cursor; p->engine_cursor=(engine+1u)%3u;
        if(p->config.engines&(1u<<engine)) break;
    }
    neon_camera_result_t r=b->read_stats(device,engine,&p->scratch);
    if(r!=NEON_CAMERA_OK) { if(r==NEON_CAMERA_INVALID) ++p->invalid; return r; }
    ++p->copied;
    if(!p->running) { ++p->unmatched; return NEON_CAMERA_STALE; }
    const neon_isp_stats_identity_t *id=engine==0? &p->scratch.data.aec.identity:
        engine==1? &p->scratch.data.awb.identity:&p->scratch.data.af.identity;
    if(!id->valid || id->overflow) { ++p->invalid; return NEON_CAMERA_INVALID; }
    neon_camera_stats_key_t key={.generation=p->generation,.recovery_epoch=p->epoch,.frame=id->frame,.profile=id->profile};
    unsigned slot;
    for(slot=0;slot<NEON_CAMERA_STATS_SLOTS;++slot)
        if(p->pool.slots[slot].state!=NEON_CAMERA_STATS_FREE && same_key(&p->pool.slots[slot].snapshot.key,&key)) break;
    neon_camera_stats_lease_t lease; neon_camera_stats_snapshot_t *s;
    if(slot==NEON_CAMERA_STATS_SLOTS) {
        r=neon_camera_stats_begin(&p->pool,&key,&lease,&s);
        if(r!=NEON_CAMERA_OK) { ++p->saturated; return r; }
        slot=lease.slot; p->created[slot]=now;
    } else {
        if(p->pool.slots[slot].state!=NEON_CAMERA_STATS_BUILDING || (p->pool.slots[slot].engines&(1u<<engine))) {
            ++p->stale; return NEON_CAMERA_STALE;
        }
        s=&p->pool.slots[slot].snapshot;
        lease=(neon_camera_stats_lease_t){p->pool.slots[slot].serial,(uint8_t)slot};
    }
    s->key.context[engine]=id->context;
    if(engine==0) s->aec=p->scratch.data.aec;
    else if(engine==1) s->awb=p->scratch.data.awb;
    else s->af=p->scratch.data.af;
    p->pool.slots[slot].engines |= 1u<<engine;
    if((p->pool.slots[slot].engines&p->config.engines)==p->config.engines) {
        r=neon_camera_stats_publish(&p->pool,lease,p->config.engines);
        if(r!=NEON_CAMERA_OK) { (void)neon_camera_stats_release(&p->pool,lease); ++p->invalid; }
        return r;
    }
    return NEON_CAMERA_PENDING;
}
neon_camera_result_t neon_camera_pipeline_job(neon_camera_pipeline_t *p,uint32_t now,neon_camera_compute_job_t *out)
{
    if(!p || !out) return NEON_CAMERA_INVALID;
    neon_camera_pipeline_expire(p,now);
    if(!p->running) return NEON_CAMERA_NO_DATA;
    if(p->config.iq_workspace && (!p->prepared || p->iq_borrow_serial)) return NEON_CAMERA_BUSY;
    unsigned job;
    unsigned live=0;
    for(job=0;job<NEON_CAMERA_COMPUTE_JOBS;++job) live += p->jobs[job].live ? 1u : 0u;
    /* Reserve result space before allowing any temporal library update. */
    if(live+p->proposal_count>=NEON_CAMERA_PROPOSALS) return NEON_CAMERA_BUSY;
    for(job=0;job<NEON_CAMERA_COMPUTE_JOBS;++job) if(!p->jobs[job].live) break;
    if(job==NEON_CAMERA_COMPUTE_JOBS || p->serial==UINT64_MAX) return NEON_CAMERA_BUSY;
    for(unsigned slot=0;slot<NEON_CAMERA_STATS_SLOTS;++slot) if(p->pool.slots[slot].state==NEON_CAMERA_STATS_READY) {
        bool older=false;
        uint32_t frame=p->pool.slots[slot].snapshot.key.frame;
        if(p->have_enqueued_frame && (frame-p->last_enqueued_frame==0 || frame-p->last_enqueued_frame>=UINT32_C(0x80000000))) {
            p->pool.slots[slot].state=NEON_CAMERA_STATS_FREE; ++p->stale; continue;
        }
        for(unsigned n=0;n<NEON_CAMERA_STATS_SLOTS;++n) {
            if(n==slot || (p->pool.slots[n].state!=NEON_CAMERA_STATS_READY && p->pool.slots[n].state!=NEON_CAMERA_STATS_BUILDING)) continue;
            uint32_t delta=frame-p->pool.slots[n].snapshot.key.frame;
            if(delta && delta<UINT32_C(0x80000000)) older=true;
        }
        if(older) continue;
        const neon_camera_stats_snapshot_t *s=&p->pool.slots[slot].snapshot;
        unsigned capture;
        for(capture=0;capture<NEON_CAMERA_CAPTURE_RECORDS;++capture)
            if(p->capture_live[capture] && same_key(&s->key,&p->captures[capture].key)) break;
        if(capture==NEON_CAMERA_CAPTURE_RECORDS) return NEON_CAMERA_NO_DATA; /* Evidence may arrive later, bounded by expiry. */
        neon_camera_capture_evidence_t e=p->captures[capture]; p->capture_live[capture]=false;
        bool good=e.capture_valid && e.controls_valid && e.source_sequence_valid;
        for(unsigned i=0;i<3;++i) if(p->config.engines&(1u<<i)) good &= e.key.context[i]==s->key.context[i];
        if(!good) { p->pool.slots[slot].state=NEON_CAMERA_STATS_FREE; ++p->unmatched; continue; }
        /* Slot is held before publishing its immutable pointer. */
        p->pool.slots[slot].state=NEON_CAMERA_STATS_HELD;
        neon_camera_compute_job_t j={.serial=++p->serial,.run=p->run_serial,.started=now,.deadline=now+p->config.timeout_ticks,
            .lease={p->pool.slots[slot].serial,(uint8_t)slot},.snapshot=s,.capture=e};
        p->last_enqueued_frame=frame; p->have_enqueued_frame=true;
        if(p->config.iq_workspace) p->iq_borrow_serial=j.serial;
        p->jobs[job].job=j; p->jobs[job].live=true; p->jobs[job].expired=false; *out=j;
        return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_NO_DATA;
}
void neon_camera_pipeline_compute(neon_camera_pipeline_t *p,const neon_camera_compute_job_t *j,neon_camera_compute_result_t *out)
{
    *out=(neon_camera_compute_result_t){.serial=j->serial,.key=j->capture.key,.capture=j->capture,
        .result=NEON_CAMERA_INVALID,.library_status=NEON_ISP_3A_E_STATE};
    neon_isp_3a_adapter_t *a=&p->adapter;
    if(p->compute_run!=j->run || !a->initialized || a->generation!=j->capture.key.generation || a->recovery_epoch!=j->capture.key.recovery_epoch) {
        neon_isp_3a_reset(a);
        out->library_status=neon_isp_3a_init(a,p->config.workspace,p->config.workspace_bytes,&p->config.algorithm,
            p->config.sensor_bin,p->config.sensor_bytes,p->config.tuning_bin,p->config.tuning_bytes,
            j->capture.key.generation,j->capture.key.recovery_epoch);
        if(out->library_status!=NEON_ISP_3A_OK) { out->result=NEON_CAMERA_UNSUPPORTED; return; }
        p->compute_run=j->run;
    }
    out->result=neon_isp_3a_process(a,j->snapshot,&j->capture.effective,j->capture.controls_valid,
        &out->proposal,&out->library_status);
    if(out->result==NEON_CAMERA_OK && p->config.iq_workspace) {
        out->iq_status=neon_isp_iq_resolve(&p->iq_adapter,&out->proposal,&j->capture.effective,&p->iq_output);
        if(out->iq_status!=NEON_ISP_IQ_OK) out->result=NEON_CAMERA_UNSUPPORTED;
        else out->iq=&p->iq_output;
    }
}
neon_camera_result_t neon_camera_pipeline_complete(neon_camera_pipeline_t *p,const neon_camera_compute_result_t *r,uint32_t now)
{
    if(!p || !r) return NEON_CAMERA_INVALID;
    for(unsigned i=0;i<NEON_CAMERA_COMPUTE_JOBS;++i) if(p->jobs[i].live && p->jobs[i].job.serial==r->serial) {
        neon_camera_compute_job_t *j=&p->jobs[i].job;
        bool stale=p->jobs[i].expired || !p->running || elapsed(now,j->deadline) ||
            !same_key(&r->key,&j->capture.key) || r->key.generation!=p->generation || r->key.recovery_epoch!=p->epoch;
        (void)neon_camera_stats_release(&p->pool,j->lease); p->jobs[i].live=false;
        if(stale) { if(p->iq_borrow_serial==r->serial) p->iq_borrow_serial=0; ++p->stale; return NEON_CAMERA_STALE; }
        if(p->proposal_count>=NEON_CAMERA_PROPOSALS) return NEON_CAMERA_HW_ERROR; /* Reserved before compute. */
        unsigned n=(p->proposal_head+p->proposal_count)%NEON_CAMERA_PROPOSALS;
        p->proposals[n]=*r; ++p->proposal_count; ++p->computed;
        return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_STALE;
}
neon_camera_result_t neon_camera_pipeline_collect(neon_camera_pipeline_t *p,neon_camera_compute_result_t *out)
{
    if(!p || !out) return NEON_CAMERA_INVALID;
    if(!p->proposal_count) return NEON_CAMERA_NO_DATA;
    *out=p->proposals[p->proposal_head]; p->proposal_head=(p->proposal_head+1u)%NEON_CAMERA_PROPOSALS;
    --p->proposal_count; return NEON_CAMERA_OK;
}
