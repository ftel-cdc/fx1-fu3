#ifdef NEON_CAMERA_HAS_SDKCONFIG
#include "sdkconfig.h"
#endif
#include "neon_camera_freertos.h"
#include "neon_camera_compute_freertos.h"
#include "isp/neon_isp_geometry.h"
#include "isp/neon_isp_claim.h"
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
/* CSI is optional for DDR firmware. Polling reads unmasked sticky events; IRQ
 * enables stay zero because the platform has no ISR-safe CSI gate operation.
 * All driver calls below run in this owner; configure/start/stop have finite
 * synchronous polls and must have measured WCET within the board's budget. */
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
#include "csi/platform/fx1/neon_csi_fx1.h"
#include "phy/platform/fx1/neon_phy_fx1.h"
static neon_camera_freertos_t *source_owner;
static neon_camera_result_t csi_result(neon_camera_freertos_t *s, neon_status_t r)
{
    if(r==NEON_OK) return NEON_CAMERA_OK;
    if(!s->source_stopping) s->source_status.driver_error=(int32_t)r;
    return r==NEON_TIMEOUT ? NEON_CAMERA_TIMEOUT : r==NEON_NOT_SUPPORTED ? NEON_CAMERA_UNSUPPORTED :
        r==NEON_INVALID_PARAM ? NEON_CAMERA_INVALID : NEON_CAMERA_HW_ERROR;
}
static void source_configure_descriptor(neon_camera_freertos_t *s)
{
    const neon_isp_session_config_t *v=&s->config.session.stream;
    neon_csi_get_default_config(&s->csi_config);
    s->csi_config.output=NEON_CSI_OUTPUT_STREAM;
    s->csi_config.width=(uint16_t)v->width; s->csi_config.height=(uint16_t)v->height;
    s->csi_config.raw_format=(neon_csi_raw_format_t)v->raw_depth;
    s->csi_config.pixel_packing=NEON_CSI_PACKING_UNPACKED16;
    s->csi_config.link=s->source.link;
    s->csi_config.test_pattern=(neon_csi_tpg_config_t){s->source.test_pattern,s->source.pattern,(uint16_t)v->width,(uint16_t)v->height};
    memset(s->csi_config.sub_event_mask,0,sizeof(s->csi_config.sub_event_mask));
}
static neon_camera_result_t source_prepare(neon_camera_freertos_t *s)
{
    if(source_owner || !neon_isp_device_available_to(&s->session)) return NEON_CAMERA_BUSY;
    source_owner=s;
    s->source_status=(neon_camera_pipeline_status_t){.phase=NEON_CAMERA_PIPELINE_PREPARING,
        .source_owned=true,.sensor_off=s->source.test_pattern,.csi_off=true};
    s->source_stopping=s->source_stop_expired=false;
    taskENTER_CRITICAL(); s->cached_status.pipeline=s->source_status; taskEXIT_CRITICAL();
    TickType_t started=xTaskGetTickCount();
    neon_camera_result_t r=NEON_CAMERA_OK;
    if(!s->source.test_pattern) {
        /* A failed transport may have partially changed the sensor. */
        s->source_status.sensor_off=false;
        r=s->source.prepare(s->source.user,&s->config.session.stream,
            s->config.pipeline && s->config.pipeline->prepared ? &s->config.pipeline->startup.initial : NULL);
        if(r!=NEON_CAMERA_OK) return r==NEON_CAMERA_PENDING ? NEON_CAMERA_INVALID : r;
        s->source_status.sensor_off=true;
    }
    r=csi_result(s,neon_phy_get(NEON_PHY_FX1_CSI_DPHY0,&s->phy));
    if(r!=NEON_CAMERA_OK) return r;
    r=csi_result(s,neon_csi_init(&s->csi,&s->phy));
    if(r!=NEON_CAMERA_OK) return r;
    s->csi_bound=true;
    source_configure_descriptor(s);
    s->csi_uncertain=true; s->source_status.csi_off=false;
    r=csi_result(s,neon_csi_configure(&s->csi,&s->csi_config));
    if(r!=NEON_CAMERA_OK) return r;
    s->csi_uncertain=false; s->source_status.csi_off=true;
    if(s->source.test_pattern) {
        neon_csi_fx1_tpg_config_t t={.base=s->csi_config.test_pattern,
            .cfa_order=(neon_csi_fx1_cfa_order_t)s->config.session.stream.bayer_pattern,
            .hblank_cycles=s->source.hblank_cycles,.vblank_lines=s->source.vblank_lines};
        r=csi_result(s,neon_csi_fx1_set_tpg_config(&s->csi,&t));
    } else r=csi_result(s,neon_csi_fx1_set_lead_vc(&s->csi,s->source.lead_vc));
    if(r==NEON_CAMERA_OK && (TickType_t)(xTaskGetTickCount()-started)>=s->source.prepare_ticks)
        r=NEON_CAMERA_TIMEOUT;
    return r;
}
static void source_observe(neon_camera_freertos_t *s);
static neon_camera_result_t source_cleanup(neon_camera_freertos_t *s)
{
    neon_camera_result_t r;
    if(!s->source_status.sensor_off) {
        r=s->source.stop(s->source.user);
        if(r!=NEON_CAMERA_OK) return r;
        s->source_status.sensor_off=true;
    }
    if(s->csi_bound) {
        /* Snapshot before stop/configure clear sticky flags and counters. */
        source_observe(s);
        if(s->csi.state==NEON_CSI_STATE_RUNNING)
            r=csi_result(s,neon_csi_stop(&s->csi));
        else if(s->csi_uncertain)
            /* A failed start/configure does not prove the core was disabled.
             * configure's API quiesces before reset; never write handle state. */
            r=csi_result(s,neon_csi_configure(&s->csi,&s->csi_config));
        else r=NEON_CAMERA_OK;
        if(r!=NEON_CAMERA_OK) return r;
        s->csi_uncertain=false; s->source_status.csi_off=true;
        r=csi_result(s,neon_csi_deinit(&s->csi));
        if(r!=NEON_CAMERA_OK) return r;
        s->csi_bound=false;
    }
    s->source_status.source_owned=false;
    source_owner=NULL;
    return NEON_CAMERA_OK;
}
#else
static neon_camera_result_t source_prepare(neon_camera_freertos_t *s) { (void)s; return NEON_CAMERA_UNSUPPORTED; }
static neon_camera_result_t source_cleanup(neon_camera_freertos_t *s) { (void)s; return NEON_CAMERA_UNSUPPORTED; }
#endif
static void pipeline_stop(neon_camera_freertos_t *s)
{
    neon_camera_pipeline_stop(s->config.pipeline);
    neon_camera_feedback_cancel(s->config.feedback,&s->session,s->config.pipeline);
    s->session.compute_pending=s->source_status.source_owned || !neon_camera_pipeline_idle(s->config.pipeline);
    (void)neon_camera_session_stop(&s->session);
    if(s->config.source && !s->source_stopping) {
        s->source_stopping=true; s->source_stop_expired=false;
        s->source_stop_deadline=xTaskGetTickCount()+s->source.stop_ticks;
        s->source_status.phase=NEON_CAMERA_PIPELINE_STOPPING;
    }
}
/* Check the priority mailbox at operation boundaries as well as each turn.
 * A synchronous driver/board call cannot be preempted by this owner. */
static bool take_stop(neon_camera_freertos_t *s)
{
    bool stop; uint64_t generation;
    taskENTER_CRITICAL();
    stop=s->stop_pending; generation=s->stop_generation; s->stop_pending=false;
    taskEXIT_CRITICAL();
    if(!stop || generation!=s->session.status.generation) return false;
    s->source_stopping=false;
    pipeline_stop(s);
    return true;
}
static void pipeline_fault(neon_camera_freertos_t *s,neon_camera_result_t r)
{
    if(s->source_status.error==NEON_CAMERA_OK) {
        s->source_status.error=r; s->source_status.fault_phase=s->source_status.phase;
    }
    pipeline_stop(s);
}
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
static void source_observe(neon_camera_freertos_t *s)
{
    neon_csi_fx1_status_t v;
    neon_camera_result_t r=csi_result(s,neon_csi_fx1_get_status(&s->csi,&v));
    if(r!=NEON_CAMERA_OK) { if(!s->source_stopping) pipeline_fault(s,r); return; }
    s->source_status.csi_state=(uint32_t)v.base.state;
    s->source_status.packet_count=v.base.packet_count; s->source_status.frame_count=v.base.frame_count;
    s->source_status.ecc_errors=v.base.ecc_error_count; s->source_status.crc_errors=v.base.crc_error_count;
    s->source_status.drops=v.base.frame_drop_count; s->source_status.lane_aborts=v.lane_abort_count;
    s->source_status.axi_slave_errors=v.axi_slverr_count; s->source_status.axi_decode_errors=v.axi_decerr_count;
    uint32_t phy[]={v.base.phy_errors.sot_error_mask,v.base.phy_errors.sot_sync_error_mask,
        v.base.phy_errors.control_error_mask,v.base.phy_errors.escape_error_mask,
        v.base.phy_errors.escape_sync_error_mask,v.base.phy_errors.vendor};
    bool phy_fault=false;
    for(unsigned i=0;i<6;++i) { s->source_status.phy_errors[i]|=phy[i]; phy_fault |= phy[i]!=0; }
    uint32_t events=0, sub[NEON_CSI_EVENT_COUNT]={0};
    r=csi_result(s,neon_csi_get_events(&s->csi,&events));
    for(unsigned i=0;r==NEON_CAMERA_OK && i<NEON_CSI_EVENT_COUNT;++i) if(events&NEON_CSI_EVENT_BIT(i)) {
        r=csi_result(s,neon_csi_take_sub_events(&s->csi,(neon_csi_event_t)i,&sub[i]));
        s->source_status.events[i]|=sub[i];
    }
    bool fatal=phy_fault || sub[NEON_CSI_EVENT_FRAME] || sub[NEON_CSI_EVENT_PHY] || sub[NEON_CSI_EVENT_SYSTEM] ||
        (sub[NEON_CSI_EVENT_BUFFER]&NEON_CSI_SUB_EVENT_BUFFER_ERROR) ||
        (sub[NEON_CSI_EVENT_PACKET]&(NEON_CSI_SUB_EVENT_PACKET_ECC_UNCORRECTABLE |
            NEON_CSI_SUB_EVENT_PACKET_CRC_ERROR | NEON_CSI_SUB_EVENT_PACKET_WC_CORRUPTION)) ||
        (sub[NEON_CSI_EVENT_PLATFORM]&(NEON_CSI_FX1_SUB_EVENT_LANE_ABORT | NEON_CSI_FX1_SUB_EVENT_WC_ALIGN_ERROR |
            NEON_CSI_FX1_SUB_EVENT_FORMAT_BRIDGE_OVERFLOW | NEON_CSI_FX1_SUB_EVENT_RESOLUTION_MISMATCH |
            NEON_CSI_FX1_SUB_EVENT_FRAME_NUMBER_ERROR));
    if(!s->source_stopping && (fatal || r!=NEON_CAMERA_OK)) pipeline_fault(s,r==NEON_CAMERA_OK ? NEON_CAMERA_HW_ERROR : r);
}
#endif
static bool deadline_expired(TickType_t now, TickType_t deadline);
static void source_turn(neon_camera_freertos_t *s)
{
    if(!s->config.source) return;
    (void)take_stop(s);
    if(s->source_status.source_owned && !s->source_stopping && s->session.status.state==NEON_CAMERA_FAULTED)
        pipeline_fault(s,s->session.status.last_error);
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
    if(s->csi_bound && !s->source_stopping) source_observe(s);
#endif
    if(s->source_stopping) {
        /* Recovery must be requested before interrupting the upstream frame.
         * A stop failure retains ownership; another STOP retries cleanup. */
        if(s->source_status.source_owned && !s->source_stop_expired &&
            (!s->session.status.claimed || s->session.stop_requested)) {
            neon_camera_result_t r=source_cleanup(s);
            s->source_status.cleanup_error=r;
            if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_PENDING && r!=NEON_CAMERA_BUSY) {
                s->source_status.phase=NEON_CAMERA_PIPELINE_FAULTED;
                s->source_stop_expired=true;
            }
        }
        if(!s->source_status.source_owned && !s->session.status.claimed && !s->session.compute_pending) {
            s->source_status.phase=NEON_CAMERA_PIPELINE_STOPPED; s->source_stopping=false;
        } else if(!s->source_stop_expired && deadline_expired(xTaskGetTickCount(),s->source_stop_deadline)) {
            s->source_status.cleanup_error=NEON_CAMERA_TIMEOUT;
            s->source_status.phase=NEON_CAMERA_PIPELINE_FAULTED; s->source_stop_expired=true;
        }
        return;
    }
    if(!s->source_status.source_owned) return;
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
    neon_camera_result_t r;
    if(s->source_status.phase!=NEON_CAMERA_PIPELINE_RUNNING && deadline_expired(xTaskGetTickCount(),s->source_deadline)) {
        pipeline_fault(s,NEON_CAMERA_TIMEOUT); return;
    }
    if(s->source_status.phase==NEON_CAMERA_PIPELINE_WAIT_INGRESS && s->session.status.hardware.ingress_ready) {
        s->csi_uncertain=true; s->source_status.csi_off=false;
        r=csi_result(s,neon_csi_start(&s->csi));
        if(take_stop(s)) return;
        if(r==NEON_CAMERA_OK && !s->source.test_pattern) {
            s->source_status.sensor_off=false; /* failure may still have enabled streaming */
            r=s->source.start(s->source.user);
        }
        if(r!=NEON_CAMERA_OK) { pipeline_fault(s,r); return; }
        if(take_stop(s)) return;
        s->source_status.phase=NEON_CAMERA_PIPELINE_LINK;
        s->source_deadline=xTaskGetTickCount()+s->source.link_ticks;
    }
    if(s->source_status.phase==NEON_CAMERA_PIPELINE_LINK) {
        neon_status_t link=neon_csi_confirm_link(&s->csi);
        if(link==NEON_OK) {
            s->source_status.link_confirmed=true;
            s->source_status.phase=NEON_CAMERA_PIPELINE_FIRST_FRAME;
            s->source_deadline=xTaskGetTickCount()+s->source.first_frame_ticks;
        } else if(link!=NEON_BUSY) { pipeline_fault(s,csi_result(s,link)); return; }
    }
    if(s->source_status.phase==NEON_CAMERA_PIPELINE_FIRST_FRAME && s->session.status.retired &&
        s->session.status.profile_progress==NEON_CAMERA_PROFILE_APPLIED) {
        s->source_status.phase=NEON_CAMERA_PIPELINE_RUNNING;
        s->source_progress_frame=s->source_status.frame_count;
        s->source_progress_deadline=xTaskGetTickCount()+s->config.timeout_ticks;
    }
    if(s->source_status.phase==NEON_CAMERA_PIPELINE_RUNNING) {
        /* Counter progress is a liveness diagnostic, never capture evidence.
         * It renews only this idle watchdog, not any outstanding work deadline. */
        if(s->source_progress_frame!=s->source_status.frame_count) {
            s->source_progress_frame=s->source_status.frame_count;
            s->source_progress_deadline=xTaskGetTickCount()+s->config.timeout_ticks;
        } else if(deadline_expired(xTaskGetTickCount(),s->source_progress_deadline))
            pipeline_fault(s,NEON_CAMERA_TIMEOUT);
    }
    if(s->source_status.phase!=NEON_CAMERA_PIPELINE_RUNNING && deadline_expired(xTaskGetTickCount(),s->source_deadline))
        pipeline_fault(s,NEON_CAMERA_TIMEOUT);
#endif
}
static void service_status(neon_camera_freertos_t *s,neon_camera_status_t *out)
{
    *out=s->session.status;
    out->pipeline=s->source_status;
    out->compute_pending=!neon_camera_pipeline_idle(s->config.pipeline);
    out->capture_quarantined |= s->source_status.error!=NEON_CAMERA_OK ||
        s->source_status.phase==NEON_CAMERA_PIPELINE_FAULTED;
}

static void execute(neon_camera_freertos_t *s, uint8_t index)
{
    neon_camera_command_t *c = &s->requests[index].command;
    neon_camera_reply_t reply = {0};
    if (c->kind != NEON_CAMERA_CMD_START && c->kind != NEON_CAMERA_CMD_STATUS &&
        c->generation != s->session.status.generation) reply.result = NEON_CAMERA_STALE;
    else switch (c->kind) {
    case NEON_CAMERA_CMD_START:
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
        if(source_owner && source_owner!=s) { reply.result=NEON_CAMERA_BUSY; break; }
#endif
        if (s->source_status.source_owned || s->source_stopping || s->session.status.state!=NEON_CAMERA_CONFIGURED ||
            s->session.status.claimed || s->session.compute_pending) { reply.result=NEON_CAMERA_BUSY; break; }
        for(unsigned i=0;i<NEON_CAMERA_REQUESTS;++i) if(s->session.requests[i].complete) { reply.result=NEON_CAMERA_BUSY; break; }
        if(reply.result==NEON_CAMERA_BUSY) break;
        if (s->config.pipeline && (s->config.pipeline->proposal_count || !neon_camera_pipeline_idle(s->config.pipeline))) { reply.result=NEON_CAMERA_BUSY; break; }
        if(s->config.source) {
            reply.result=source_prepare(s);
            if(reply.result!=NEON_CAMERA_OK) {
                if(s->source_status.source_owned) pipeline_fault(s,reply.result);
                break;
            }
            if(take_stop(s)) { reply.result=NEON_CAMERA_CANCELLED; break; }
        }
        reply.result = neon_camera_session_start(&s->session);
        if(s->config.source) {
            if(reply.result!=NEON_CAMERA_PENDING) pipeline_fault(s,reply.result);
            else {
                s->source_status.phase=NEON_CAMERA_PIPELINE_WAIT_INGRESS;
                s->source_deadline=xTaskGetTickCount()+s->config.timeout_ticks;
                s->session.compute_pending=true; /* Source holds ISP claim until shutdown. */
            }
        }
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
    case NEON_CAMERA_CMD_ACQUIRE_LATEST_RGB: reply.result = neon_camera_session_acquire_latest_rgb(&s->session, &reply.frame); break;
    case NEON_CAMERA_CMD_RETURN: reply.result = neon_camera_session_return(&s->session, &c->frame); break;
    case NEON_CAMERA_CMD_RETURN_BATCH: reply.result = neon_camera_session_return_batch(&s->session, c->frames, c->count); break;
    case NEON_CAMERA_CMD_CAPTURE_EVIDENCE: {
        if(s->config.feedback) {reply.result=NEON_CAMERA_UNSUPPORTED;break;}
        if(s->source_stopping || s->source_status.error!=NEON_CAMERA_OK) {reply.result=NEON_CAMERA_BUSY;break;}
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
    service_status(s, &reply.status);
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
    (void)take_stop(s);
    uint8_t index;
    for (unsigned n = 0; n < 2; ++n)
        if (xQueueReceive(s->commands, &index, 0) == pdTRUE) { (void)take_stop(s); execute(s, index); }
        else break;
    source_turn(s);
    s->session.compute_pending=s->source_status.source_owned || !neon_camera_pipeline_idle(s->config.pipeline);
    uint32_t before = s->session.status.retired;
    for (unsigned n = 0; n < 4 && s->session.status.claimed; ++n) {
        neon_camera_result_t r = neon_camera_session_poll(&s->session);
        if (r != NEON_CAMERA_OK) break;
    }
    source_turn(s); /* Observe ISP failures/readiness before dispatching feedback. */
    TickType_t now = xTaskGetTickCount();
    neon_camera_compute_turn(s,(uint32_t)now);
    s->session.compute_pending=s->source_status.source_owned || !neon_camera_pipeline_idle(s->config.pipeline);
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
    if(s->config.source && s->session.status.state==NEON_CAMERA_FAULTED && !s->source_stopping)
        pipeline_fault(s,s->session.status.last_error);
    taskENTER_CRITICAL(); service_status(s,&s->cached_status); taskEXIT_CRITICAL();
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
        size_t alignment=neon_isp_3a_workspace_alignment();
        if(neon_isp_active_geometry(&c->session.stream,&width,&height)!=NEON_CAMERA_OK ||
            p->algorithm.abi_version!=NEON_ISP_3A_ABI_VERSION || p->algorithm.width!=width || p->algorithm.height!=height ||
            p->algorithm.raw_bits!=c->session.stream.raw_depth || p->algorithm.bayer_pattern!=c->session.stream.bayer_pattern ||
            (p->algorithm.flags&~NEON_ISP_3A_REPLAY) ||
            (c->session.stream.source==NEON_ISP_SOURCE_STREAM && p->algorithm.flags) ||
            !alignment || (uintptr_t)p->workspace%alignment || p->workspace_bytes<neon_isp_3a_workspace_size()) return NEON_CAMERA_INVALID;
    }
    if(c->session.stream.source==NEON_ISP_SOURCE_STREAM) {
#if defined(CONFIG_NEON_MDF_DRIVER_CSI) && CONFIG_NEON_MDF_DRIVER_CSI
        if(!c->source) return NEON_CAMERA_INVALID;
        const neon_camera_source_config_t *v=c->source;
        TickType_t budgets[]={v->prepare_ticks,v->link_ticks,v->first_frame_ticks,v->stop_ticks};
        for(unsigned i=0;i<4;++i) if(!budgets[i] || budgets[i]>portMAX_DELAY/2u || c->poll_ticks>budgets[i]) return NEON_CAMERA_INVALID;
        if(c->session.stream.width>UINT16_MAX || c->session.stream.height>UINT16_MAX ||
            c->session.stream.bayer_pattern>3u || v->lead_vc>1u || v->pattern>1u) return NEON_CAMERA_INVALID;
        if(v->test_pattern) {
            if(c->session.stream.width%4u || c->session.stream.width<8u || c->session.stream.height<8u || v->lead_vc) return NEON_CAMERA_INVALID;
        } else {
            if(!v->validate || !v->prepare || !v->start || !v->stop || !v->link.continuous_clock) return NEON_CAMERA_INVALID;
            neon_phy_mipi_dphy_opts_t link=v->link;
            neon_phy_t phy;
            neon_phy_configure_opts_t opts={.mipi_dphy=link};
            if(neon_phy_get(NEON_PHY_FX1_CSI_DPHY0,&phy)!=NEON_OK ||
                neon_phy_validate(&phy,NEON_PHY_MODE_MIPI_DPHY,&opts)!=NEON_OK) return NEON_CAMERA_INVALID;
            neon_camera_result_t valid=v->validate(v->user,&c->session.stream);
            if(valid!=NEON_CAMERA_OK) return valid;
        }
#else
        return NEON_CAMERA_UNSUPPORTED;
#endif
    }
    s->config = *c;
    if(c->session.stream.source==NEON_ISP_SOURCE_STREAM) { s->source=*c->source; s->config.source=&s->source; }
    else s->config.source=NULL;
    s->source_status=(neon_camera_pipeline_status_t){.sensor_off=true,.csi_off=true};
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
    service_status(s,&s->cached_status);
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
