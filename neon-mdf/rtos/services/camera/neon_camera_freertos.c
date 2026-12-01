#include "neon_camera_freertos.h"
#include "neon_camera_compute_freertos.h"
#include "isp/neon_isp_geometry.h"
#include <string.h>
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"
#if configUSE_TASK_NOTIFICATIONS != 1 || configSUPPORT_DYNAMIC_ALLOCATION != 1
#error "Camera service requires task notifications and startup allocation"
#endif
static uint32_t read_reg(void *user, uint32_t offset)
{
    (void)user;
    return *(volatile uint32_t *)(uintptr_t)(FX1_ISP_CSR_BASE + offset);
}
static void write_reg(void *user, uint32_t offset, uint32_t value)
{
    (void)user;
    *(volatile uint32_t *)(uintptr_t)(FX1_ISP_CSR_BASE + offset) = value;
}
static void barrier(void *user) { (void)user; fx1_mb(); }
static void prepare(void *user, uint32_t a, uint32_t n, bool output)
{
    (void)user;
    fx1_dma_prepare((void *)(uintptr_t)a, n, output ? FX1_DMA_FROM_DEVICE : FX1_DMA_TO_DEVICE);
}
static void complete(void *user, uint32_t a, uint32_t n)
{
    (void)user;
    fx1_dma_complete((void *)(uintptr_t)a, n, FX1_DMA_FROM_DEVICE);
}
static BaseType_t camera_isr(void *user)
{
    neon_camera_freertos_t *s = user;
    BaseType_t woken = pdFALSE;
    fx1_isp_irq_gate(&s->backend.port.io);
    vTaskNotifyGiveFromISR(s->worker, &woken);
    return woken;
}
static bool attach(void *user)
{
    neon_camera_freertos_t *s = user;
    return NEON_FX1_IRQ_Register(FX1_IRQ_ISP, s->config.irq_priority, camera_isr, s) == pdPASS;
}
static void detach(void *user)
{
    configASSERT(NEON_FX1_IRQ_Unregister(FX1_IRQ_ISP, camera_isr, user) == pdPASS);
}
static void execute(neon_camera_freertos_t *s, uint8_t index)
{
    neon_camera_command_t *c = &s->requests[index].command;
    neon_camera_reply_t reply = {0};
    if (c->kind != NEON_CAMERA_CMD_START && c->kind != NEON_CAMERA_CMD_STATUS &&
        c->generation != s->session.status.generation) reply.result = NEON_CAMERA_STALE;
    else switch (c->kind) {
    case NEON_CAMERA_CMD_START:
        if (s->config.pipeline && (s->config.pipeline->proposal_count || !neon_camera_pipeline_idle(s->config.pipeline))) { reply.result=NEON_CAMERA_BUSY; break; }
        reply.result = neon_camera_session_start(&s->session);
        if (reply.result == NEON_CAMERA_PENDING) {
            neon_camera_feedback_baseline(s->config.feedback,&s->session);
            s->storm = s->timed_out = s->deadline_active = false; s->unproductive = 0;
            s->profile_timing = s->stop_timing = false;
            memset(s->request_timing, 0, sizeof(s->request_timing));
            memset(s->stream_timing, 0, sizeof(s->stream_timing));
            s->stream_counter_valid=false;
        }
        break;
    case NEON_CAMERA_CMD_SUBMIT: reply.result = neon_camera_session_submit(&s->session, &c->input); break;
    case NEON_CAMERA_CMD_SUBMIT_BATCH: reply.result = neon_camera_session_submit_batch(&s->session, c->inputs, c->count); break;
    case NEON_CAMERA_CMD_APPLY:
        reply.result = s->config.feedback ? NEON_CAMERA_UNSUPPORTED :
            neon_camera_session_apply(&s->session, &c->transaction, s->session.status.hardware.next_frame); break;
    case NEON_CAMERA_CMD_COLLECT_REQUEST: reply.result = neon_camera_session_collect_request(&s->session, &reply.request); break;
    case NEON_CAMERA_CMD_ACQUIRE: reply.result = neon_camera_session_acquire(&s->session, &reply.frame); break;
    case NEON_CAMERA_CMD_RETURN: reply.result = neon_camera_session_return(&s->session, &c->frame); break;
    case NEON_CAMERA_CMD_RETURN_BATCH: reply.result = neon_camera_session_return_batch(&s->session, c->frames, c->count); break;
    case NEON_CAMERA_CMD_CAPTURE_EVIDENCE: {
        if(s->config.feedback) {reply.result=NEON_CAMERA_UNSUPPORTED;break;}
        neon_camera_frame_t frame;
        reply.result=neon_camera_session_history(&s->session,c->generation,c->capture.key.frame,&frame);
        if(reply.result==NEON_CAMERA_OK) {
            if(!s->config.pipeline || frame.identity.profile_id!=c->capture.key.profile || frame.identity.stream_errors)
                reply.result=NEON_CAMERA_INVALID;
            else reply.result=neon_camera_pipeline_capture(s->config.pipeline,&c->capture,(uint32_t)xTaskGetTickCount());
        }
        break;
    }
    case NEON_CAMERA_CMD_COLLECT_PROPOSAL:
        reply.result=s->config.pipeline && !s->config.feedback ? neon_camera_pipeline_collect(s->config.pipeline,&reply.proposal) : NEON_CAMERA_UNSUPPORTED;
        break;
    case NEON_CAMERA_CMD_STATUS: reply.result = NEON_CAMERA_OK; break;
    default: reply.result = NEON_CAMERA_INVALID; break;
    }
    reply.device_version = s->backend.version; reply.device_capabilities = s->backend.capabilities;
    reply.tune_id = s->backend.tune_id;
    (void)neon_camera_session_status(&s->session, &reply.status);
    taskENTER_CRITICAL();
    s->requests[index].reply = reply;
    s->requests[index].state = 2;
    s->cached_status = reply.status;
    taskEXIT_CRITICAL();
}
static bool deadline_expired(TickType_t now, TickType_t deadline)
{
    const TickType_t half = (TickType_t)(portMAX_DELAY / 2u + 1u);
    return (TickType_t)(now - deadline) < half;
}
/* One bounded owner turn is also exercised by the host fake port. */
static bool worker_turn(neon_camera_freertos_t *s)
{
    bool stop; uint64_t generation;
    taskENTER_CRITICAL();
    stop = s->stop_pending; generation = s->stop_generation; s->stop_pending = false;
    taskEXIT_CRITICAL();
    if (stop && generation == s->session.status.generation) {
        neon_camera_pipeline_stop(s->config.pipeline);
        neon_camera_feedback_cancel(s->config.feedback,&s->session,s->config.pipeline);
        s->session.compute_pending=!neon_camera_pipeline_idle(s->config.pipeline);
        (void)neon_camera_session_stop(&s->session);
    }
    uint8_t index;
    for (unsigned n = 0; n < 2; ++n)
        if (xQueueReceive(s->commands, &index, 0) == pdTRUE) execute(s, index);
        else break;
    uint32_t before = s->session.status.retired;
    for (unsigned n = 0; n < 4 && s->session.status.claimed; ++n) {
        neon_camera_result_t r = neon_camera_session_poll(&s->session);
        if (r != NEON_CAMERA_OK) break;
    }
    TickType_t now = xTaskGetTickCount();
    neon_camera_compute_turn(s,(uint32_t)now);
    bool expired = false;
    s->deadline_active = false;
    /* Each live request owns an absolute deadline; progress by another frame
     * cannot renew it. Continuously active streaming is not a session timeout. */
    for (unsigned i = 0; i < NEON_CAMERA_REQUESTS; ++i) {
        if (!s->session.status.claimed || !s->session.requests[i].active) { s->request_timing[i].active = false; continue; }
        uint64_t serial = s->session.requests[i].request.serial;
        if (!s->request_timing[i].active || s->request_timing[i].serial != serial) {
            s->request_timing[i].active = true; s->request_timing[i].serial = serial;
            s->request_timing[i].deadline = now + s->config.timeout_ticks;
        }
        TickType_t d = s->request_timing[i].deadline;
        expired |= deadline_expired(now, d);
        if (!s->deadline_active || (TickType_t)(d - now) < (TickType_t)(s->deadline - now)) s->deadline = d;
        s->deadline_active = true;
    }
    /* NEXT_FRAME gives contiguous ISP admissions, not physical sensor IDs.
     * Retirements are resolved against actual output identities/history. Four
     * output slots bound unserviced admission progress; never invent RAW requests. */
    if(s->session.config.stream.source==NEON_ISP_SOURCE_STREAM && s->session.status.claimed &&
        !s->session.stop_requested && (s->session.status.hardware.valid&NEON_ISP_DIAG_TUNE)) {
        uint32_t next=s->session.status.hardware.next_frame;
        if(!s->stream_counter_valid) { s->stream_counter_valid=true; s->stream_next_frame=next; }
        uint32_t delta=next-s->stream_next_frame;
        for(unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i) if(s->stream_timing[i].active) {
            neon_camera_frame_t frame;
            if(neon_camera_session_history(&s->session,s->session.status.generation,s->stream_timing[i].frame,&frame)==NEON_CAMERA_OK)
                s->stream_timing[i].active=false;
        }
        if(delta>NEON_ISP_SESSION_SLOTS) (void)neon_camera_session_report_error(&s->session,NEON_CAMERA_HW_ERROR);
        else for(uint32_t i=0;i<delta;++i) {
            uint32_t ingress=s->stream_next_frame+i;
            neon_camera_frame_t frame;
            if(neon_camera_session_history(&s->session,s->session.status.generation,ingress,&frame)==NEON_CAMERA_OK) continue;
            unsigned n;
            for(n=0;n<NEON_ISP_SESSION_SLOTS;++n) if(!s->stream_timing[n].active) break;
            if(n==NEON_ISP_SESSION_SLOTS) { (void)neon_camera_session_report_error(&s->session,NEON_CAMERA_HW_ERROR); break; }
            s->stream_timing[n].frame=ingress; s->stream_timing[n].deadline=now+s->config.timeout_ticks;
            s->stream_timing[n].active=true;
        }
        s->stream_next_frame=next;
        for(unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i) if(s->stream_timing[i].active) {
            TickType_t d=s->stream_timing[i].deadline;
            expired |= deadline_expired(now,d);
            if(!s->deadline_active || (TickType_t)(d-now)<(TickType_t)(s->deadline-now)) s->deadline=d;
            s->deadline_active=true;
        }
    }
    bool phase[] = {s->session.status.claimed && s->session.status.profile_pending,
        s->session.status.claimed && s->session.stop_requested && (!s->session.status.drained || s->session.compute_pending)};
    bool *timing[] = {&s->profile_timing, &s->stop_timing};
    TickType_t *deadlines[] = {&s->profile_deadline, &s->stop_deadline};
    for (unsigned i = 0; i < 2; ++i) {
        if (!phase[i]) { *timing[i] = false; continue; }
        if (!*timing[i]) { *deadlines[i] = now + s->config.timeout_ticks; *timing[i] = true; }
        TickType_t d = *deadlines[i];
        expired |= deadline_expired(now, d);
        if (!s->deadline_active || (TickType_t)(d - now) < (TickType_t)(s->deadline - now)) s->deadline = d;
        s->deadline_active = true;
    }
    if (expired && !s->timed_out) {
        (void)neon_camera_session_timeout(&s->session); s->timed_out = true;
    }
    bool immediate = false;
    if (s->session.status.claimed && s->backend.attached) {
        taskENTER_CRITICAL();
        if (s->session.status.state != NEON_CAMERA_FAULTED && !s->storm)
            immediate = fx1_isp_irq_rearm(&s->backend.port.io, fx1_isp_irq_session_masks(s->backend.capabilities));
        else fx1_isp_irq_gate(&s->backend.port.io);
        taskEXIT_CRITICAL();
    }
    if (immediate && before == s->session.status.retired) ++s->unproductive;
    else s->unproductive = 0;
    if (s->unproductive >= s->config.storm_budget) {
        fx1_isp_irq_gate(&s->backend.port.io); s->storm = true;
        (void)neon_camera_session_timeout(&s->session); s->timed_out = true;
        immediate = false;
    }
    taskENTER_CRITICAL(); s->cached_status = s->session.status; taskEXIT_CRITICAL();
    return immediate;
}
static void worker(void *user)
{
    neon_camera_freertos_t *s = user;
    for (;;) {
        bool immediate = worker_turn(s);
        /* Timed polling also reconciles quarantine/recovery with no IRQ. A
         * notification arriving between recheck and wait remains pending. Never
         * clear notifications after rearm except by this atomic wait operation. */
        if (immediate) { vTaskDelay(1); continue; }
        TickType_t wait = s->config.poll_ticks;
        if (s->deadline_active && !s->timed_out) {
            TickType_t now = xTaskGetTickCount();
            TickType_t remaining = deadline_expired(now, s->deadline) ? 0 : s->deadline - now;
            if (remaining < wait) wait = remaining;
        }
        (void)ulTaskNotifyTake(pdTRUE, wait);
    }
}
neon_camera_result_t neon_camera_freertos_create(neon_camera_freertos_t *s, const neon_camera_freertos_config_t *c)
{
    if (!s || !c || s->worker || s->commands || fx1_hartid() != 0 || !c->poll_ticks || !c->timeout_ticks ||
        c->timeout_ticks > portMAX_DELAY / 2u || c->poll_ticks > c->timeout_ticks ||
        !c->storm_budget || !c->stack_words || !c->irq_priority || c->irq_priority > FX1_PLIC_PRIORITY_MAX ||
        c->worker_priority >= configMAX_PRIORITIES) return NEON_CAMERA_INVALID;
    if(c->pipeline && (!c->compute_stack_words || c->compute_priority>=c->worker_priority ||
        c->pipeline->config.engines!=c->session.stream.stats_capture_mask || c->pipeline->running ||
        !neon_camera_pipeline_idle(c->pipeline) || sizeof(TickType_t)!=sizeof(uint32_t))) return NEON_CAMERA_INVALID;
    if(c->session.stream.stats_capture_mask && !c->pipeline) return NEON_CAMERA_INVALID;
    if(c->pipeline && c->pipeline->config.iq_workspace && !c->feedback) return NEON_CAMERA_INVALID;
    if(c->feedback && (!c->pipeline || !c->pipeline->prepared || !c->pipeline->config.iq_workspace ||
        !c->feedback->port.capture || c->feedback->statistics.engines!=c->session.stream.stats_capture_mask)) return NEON_CAMERA_INVALID;
    if(c->pipeline) {
        uint32_t width,height;
        const neon_camera_pipeline_config_t *p=&c->pipeline->config;
        size_t alignment=fpt_3a_context_alignment();
        if(neon_isp_active_geometry(&c->session.stream,&width,&height)!=NEON_CAMERA_OK ||
            p->algorithm.abi_version!=FPT_3A_ABI_VERSION || p->algorithm.width!=width || p->algorithm.height!=height ||
            p->algorithm.raw_bits!=c->session.stream.raw_depth || p->algorithm.bayer_pattern!=c->session.stream.bayer_pattern ||
            (p->algorithm.flags&~FPT_3A_REPLAY) ||
            (c->session.stream.source==NEON_ISP_SOURCE_STREAM && p->algorithm.flags) ||
            !alignment || (uintptr_t)p->workspace%alignment || p->workspace_bytes<fpt_3a_context_size()) return NEON_CAMERA_INVALID;
    }
    s->config = *c;
    fx1_isp_backend_port_t p = {{s, read_reg, write_reg, barrier}, prepare, complete, attach, detach};
    neon_camera_result_t r = fx1_isp_backend_init(&s->backend, &p);
    if (r != NEON_CAMERA_OK) return r;
    s->config.session.backend = fx1_isp_backend_ops(); s->config.session.device = &s->backend;
    r = neon_camera_session_init(&s->session, &s->config.session);
    if (r != NEON_CAMERA_OK) return r;
    s->commands = xQueueCreate(NEON_CAMERA_SERVICE_REQUESTS, sizeof(uint8_t));
    if (!s->commands) return NEON_CAMERA_BUSY;
    /* Worker cannot execute START until creation returns and client enqueues it.
     * No IRQ registration or MMIO occurs until that worker claims the device. */
    if (xTaskCreate(worker, "camera", c->stack_words, s, c->worker_priority, &s->worker) != pdPASS) {
        vQueueDelete(s->commands); s->commands = NULL; return NEON_CAMERA_BUSY;
    }
    r=neon_camera_compute_create(s);
    if(r!=NEON_CAMERA_OK) {
        vTaskDelete(s->worker); s->worker=NULL;
        vQueueDelete(s->commands); s->commands=NULL; return r;
    }
    s->cached_status = s->session.status;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_freertos_enqueue(neon_camera_freertos_t *s, const neon_camera_command_t *c, neon_camera_ticket_t *ticket)
{
    if (!s || !c || !ticket || !s->worker || fx1_hartid() != 0) return NEON_CAMERA_INVALID;
    taskENTER_CRITICAL();
    if (s->serial == UINT64_MAX) { taskEXIT_CRITICAL(); return NEON_CAMERA_INVALID; }
    for (uint8_t i = 0; i < NEON_CAMERA_SERVICE_REQUESTS; ++i) if (!s->requests[i].state) {
        s->requests[i].state = 1; s->requests[i].serial = ++s->serial;
        s->requests[i].command = *c;
        if (xQueueSend(s->commands, &i, 0) != pdTRUE) {
            s->requests[i].state = 0; taskEXIT_CRITICAL(); return NEON_CAMERA_BUSY;
        }
        *ticket = (neon_camera_ticket_t){s->serial, i};
        taskEXIT_CRITICAL(); xTaskNotifyGive(s->worker); return NEON_CAMERA_OK;
    }
    taskEXIT_CRITICAL(); return NEON_CAMERA_BUSY;
}
neon_camera_result_t neon_camera_freertos_collect(neon_camera_freertos_t *s, neon_camera_ticket_t t, neon_camera_reply_t *r)
{
    if (!s || !r || t.index >= NEON_CAMERA_SERVICE_REQUESTS) return NEON_CAMERA_INVALID;
    taskENTER_CRITICAL();
    if (!s->requests[t.index].state || s->requests[t.index].serial != t.serial) {
        taskEXIT_CRITICAL(); return NEON_CAMERA_STALE;
    }
    if (s->requests[t.index].state != 2) { taskEXIT_CRITICAL(); return NEON_CAMERA_NO_DATA; }
    *r = s->requests[t.index].reply; s->requests[t.index].state = 0;
    taskEXIT_CRITICAL(); return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_freertos_stop(neon_camera_freertos_t *s, uint64_t generation)
{
    if (!s || !s->worker) return NEON_CAMERA_INVALID;
    taskENTER_CRITICAL();
    if (generation != s->cached_status.generation) { taskEXIT_CRITICAL(); return NEON_CAMERA_STALE; }
    s->stop_generation = generation; s->stop_pending = true;
    taskEXIT_CRITICAL(); xTaskNotifyGive(s->worker); return NEON_CAMERA_PENDING;
}
void neon_camera_freertos_status(neon_camera_freertos_t *s, neon_camera_status_t *out)
{
    if (!s || !out) return;
    taskENTER_CRITICAL(); *out = s->cached_status; taskEXIT_CRITICAL();
}
