/* Real service owner turns + real register backend; deterministic fake kernel,
 * PLIC lifecycle and MMIO. No claim that this proves RTOS/PLIC hardware timing. */
#include "test_common.h"
#include "isp/neon_isp_claim.h"
#include "host/isp_runtime_mmio.h"
#include "host/csi_mmio.h"
#include "../../rtos/services/camera/neon_camera_freertos.c"
#include <stdlib.h>
typedef struct { unsigned char *data; size_t size; unsigned capacity, count, head, tail; } fake_queue_t;
static unsigned critical, notifications, registrations, unregistrations;
static TickType_t ticks;
static NEON_FX1_IRQ_Handler handler;
static void *handler_user;
static bool fail_register, fail_task, fail_queue, registration_interrupt;
static isp_mmio_t hw;
void fake_enter(void) { ++critical; }
void fake_exit(void) { CHECK(critical != 0); --critical; }
QueueHandle_t xQueueCreate(unsigned n, size_t size)
{
    CHECK(n==8 || n==2); CHECK(size>0);
    if(fail_queue) return NULL;
    fake_queue_t *q=calloc(1,sizeof(*q));
    if(q) { q->capacity=n; q->size=size; q->data=calloc(n,size); }
    return q;
}
void vQueueDelete(QueueHandle_t q) { fake_queue_t *f=q; free(f->data); free(f); }
BaseType_t xQueueSend(QueueHandle_t q, const void *p, TickType_t t)
{
    fake_queue_t *f=q; (void)t;
    if (f->count==f->capacity) return pdFALSE;
    memcpy(f->data+(f->tail++ % f->capacity)*f->size,p,f->size); ++f->count; return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *p, TickType_t t)
{
    fake_queue_t *f=q; (void)t;
    if (!f->count) return pdFALSE;
    memcpy(p,f->data+(f->head++ % f->capacity)*f->size,f->size); --f->count; return pdTRUE;
}
BaseType_t xTaskCreate(void (*entry)(void *), const char *name, uint32_t stack, void *user, uint32_t priority, TaskHandle_t *task)
{ (void)entry;(void)name;(void)stack;(void)priority; if (fail_task) return pdFAIL; *task=user; return pdPASS; }
void vTaskDelete(TaskHandle_t t) { (void)t; }
void vTaskDelay(TickType_t n) { ticks+=n; }
TickType_t xTaskGetTickCount(void) { return ticks; }
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken)
{ CHECK(task != NULL); ++notifications; *woken=pdTRUE; }
void xTaskNotifyGive(TaskHandle_t task) { CHECK(task != NULL); ++notifications; }
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t wait)
{
    CHECK(clear); unsigned n=notifications; notifications=0;
    if (!n) ticks+=wait;
    return n;
}
BaseType_t NEON_FX1_IRQ_Register(uint32_t source, uint32_t priority, NEON_FX1_IRQ_Handler h, void *user)
{
    CHECK_EQ(source,FX1_IRQ_ISP); CHECK(priority != 0); CHECK(!handler);
    CHECK_EQ(hw.reg[R(COMMON_IRQ_EN)/4] | hw.reg[R(DMA_IRQ_EN)/4] | hw.reg[R(OUTPUT_IRQ_EN)/4],0);
    if (fail_register) return pdFAIL;
    handler=h; handler_user=user; ++registrations;
    if (registration_interrupt) CHECK_EQ(handler(handler_user),pdTRUE);
    return pdPASS;
}
BaseType_t NEON_FX1_IRQ_Unregister(uint32_t source, NEON_FX1_IRQ_Handler h, void *user)
{
    CHECK_EQ(source,FX1_IRQ_ISP); CHECK(handler==h); CHECK(handler_user==user);
    CHECK_EQ(hw.reg[R(COMMON_IRQ_EN)/4] | hw.reg[R(DMA_IRQ_EN)/4] | hw.reg[R(OUTPUT_IRQ_EN)/4],0);
    CHECK(!neon_isp_device_claim(&hw)); /* detach occurs before shared release */
    handler=NULL; handler_user=NULL; ++unregistrations; return pdPASS;
}
static uint32_t service_read(void *u,uint32_t r) { (void)u; return mmio_read(&hw,r); }
static void service_write(void *u,uint32_t r,uint32_t v) { (void)u; mmio_write(&hw,r,v); }
static void service_prepare(void *u,uint32_t a,uint32_t n,bool o) { (void)u; mmio_prepare(&hw,a,n,o); }
static void service_complete(void *u,uint32_t a,uint32_t n) { (void)u; mmio_complete(&hw,a,n); }
static fx1_isp_profile_t scalar=FX1_ISP_PROFILE_INITIALIZER;
static neon_camera_freertos_config_t configuration(void)
{
    neon_camera_freertos_config_t c={.irq_priority=2,.worker_priority=3,.stack_words=512,.poll_ticks=1,.timeout_ticks=20,.storm_budget=3,
        .session={.baseline={&scalar,sizeof(scalar),7},.stream={.width=64,.height=48,.raw_stride=128,.y_stride=64,.uv_stride=64,.raw_depth=12,.dma_alignment=16}}};
    for (unsigned i=0;i<4;++i) {
        uint32_t a=0x100000u+i*0x10000u;
        c.session.stream.inputs[i] = (neon_isp_session_span_t){a,6144};
        c.session.stream.outputs[i] = (neon_isp_session_buffer_t){{a+0x2000u,3072}, {a+0x4000u,1536}};
    }
    return c;
}
static neon_camera_pipeline_t *test_pipeline;
static bool test_direct_stream;
static const neon_camera_source_config_t *test_source;
static neon_camera_feedback_t *test_feedback;
static const fx1_isp_profile_t *test_baseline;
static void setup(neon_camera_freertos_t *s)
{
    ticks=0; notifications=0; mmio_init(&hw);
    scalar=(fx1_isp_profile_t)FX1_ISP_PROFILE_INITIALIZER;
    neon_camera_freertos_config_t c=configuration();
    if(test_direct_stream) {
        static const neon_camera_source_config_t source={.test_pattern=true,.prepare_ticks=20,.link_ticks=20,.first_frame_ticks=100,.stop_ticks=20};
        csi_mmio_reset(); c.source=test_source ? test_source : &source;
        c.session.stream.source=NEON_ISP_SOURCE_STREAM; c.session.stream.raw_stride=0;
        for(unsigned i=0;i<4;++i) c.session.stream.inputs[i]=(neon_isp_session_span_t){0};
    }
    if(test_pipeline) {
        scalar.statistics=(fx1_isp_statistics_config_t){.engines=3,.ae_columns=1,.ae_rows=1,
            .awb_columns=1,.awb_rows=1,.ae_clip_max=4095,.ae_oe=4095,.awb_oe=4095};
        c.pipeline=test_pipeline; c.compute_stack_words=1024; c.compute_priority=2;
        c.session.stream.stats_capture_mask=3;
    }
    if(test_feedback) {c.feedback=test_feedback;scalar=*test_baseline;}
    CHECK_EQ(neon_camera_freertos_create(s,&c),NEON_CAMERA_OK);
    s->backend.port.io=(fx1_isp_io_t){s,service_read,service_write,mmio_barrier};
    s->backend.port.prepare=service_prepare; s->backend.port.complete=service_complete;
    neon_camera_ticket_t ticket; neon_camera_reply_t reply;
    CHECK_EQ(neon_camera_freertos_enqueue(s,&(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START},&ticket),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_freertos_collect(s,ticket,&reply),NEON_CAMERA_NO_DATA);
    (void)worker_turn(s);
    CHECK_EQ(neon_camera_freertos_collect(s,ticket,&reply),NEON_CAMERA_OK);
    CHECK_EQ(reply.result,NEON_CAMERA_PENDING);
    mmio_recovery_done(&hw,0);
    for (unsigned n=0;n<24;++n) (void)worker_turn(s);
    hw.reset_requests=0;
    CHECK_EQ(s->session.status.state,NEON_CAMERA_STARTING);
}
static neon_camera_reply_t command(neon_camera_freertos_t *s,neon_camera_command_t c)
{
    neon_camera_ticket_t t; neon_camera_reply_t reply;
    CHECK_EQ(neon_camera_freertos_enqueue(s,&c,&t),NEON_CAMERA_OK);
    (void)worker_turn(s);
    CHECK_EQ(neon_camera_freertos_collect(s,t,&reply),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_freertos_collect(s,t,&reply),NEON_CAMERA_STALE);
    return reply;
}
static void shutdown_service(neon_camera_freertos_t *s)
{
    CHECK_EQ(neon_camera_freertos_stop(s,s->cached_status.generation),NEON_CAMERA_PENDING);
    for (unsigned n=0;n<4;++n) {
        (void)worker_turn(s); mmio_recovery_done(&hw,0); (void)worker_turn(s);
    }
    CHECK(!s->session.status.claimed); CHECK(!handler);
    vQueueDelete(s->commands);
}
static void queue_saturation_stop_and_stale(void)
{
    neon_camera_freertos_t s={0}; setup(&s);
    neon_camera_ticket_t tickets[8],extra; neon_camera_reply_t reply;
    for (unsigned n=0;n<8;++n) CHECK_EQ(neon_camera_freertos_enqueue(&s,&(neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS},&tickets[n]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_freertos_enqueue(&s,&(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN},&extra),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_freertos_stop(&s,99),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING);
    (void)worker_turn(&s); CHECK(s.session.stop_requested); CHECK_EQ(hw.reset_requests,1);
    mmio_recovery_done(&hw,0); (void)worker_turn(&s); CHECK(!s.session.status.claimed);
    for (unsigned n=0;n<4;++n) (void)worker_turn(&s);
    for (unsigned n=0;n<8;++n) CHECK_EQ(neon_camera_freertos_collect(&s,tickets[n],&reply),NEON_CAMERA_OK);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(reply.result,NEON_CAMERA_PENDING);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1}); CHECK_EQ(reply.result,NEON_CAMERA_STALE);
    CHECK_EQ(s.session.status.generation,2); shutdown_service(&s);
}
static void lost_wakeup_coalescing_and_consumer_stop(void)
{
    neon_camera_freertos_t s={0}; registration_interrupt=true; setup(&s); registration_interrupt=false;
    CHECK(notifications>0); CHECK_EQ(ulTaskNotifyTake(pdTRUE,10)>0,true); CHECK_EQ(ticks,0);
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=0,.tag=42}});
    CHECK_EQ(r.result,NEON_CAMERA_OK); mmio_admit(&hw); (void)worker_turn(&s);
    mmio_retire(&hw,0,1,7); CHECK(handler); CHECK_EQ(handler(handler_user),pdTRUE);
    CHECK_EQ(hw.ack_output,0); /* ISR masked but did not ACK */
    for (unsigned n=0;n<10;++n) xTaskNotifyGive(s.worker);
    (void)worker_turn(&s); CHECK_EQ(s.session.status.retired,1);
    CHECK_EQ(ulTaskNotifyTake(pdTRUE,10)>0,true); CHECK_EQ(ticks,0);
    (void)worker_turn(&s); CHECK_EQ(s.session.status.retired,1);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1}); CHECK_EQ(r.result,NEON_CAMERA_OK);
    neon_camera_frame_t frame=r.frame;
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    mmio_recovery_done(&hw,0); (void)worker_turn(&s); CHECK(s.session.status.claimed); CHECK(handler);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame});
    CHECK_EQ(r.result,NEON_CAMERA_OK); CHECK(!s.session.status.claimed); CHECK(!handler);
    vQueueDelete(s.commands);
}
static void timer_progress_timeout_and_storm(void)
{
    neon_camera_freertos_t s={0}; setup(&s);
    CHECK(s.deadline_active); TickType_t deadline=s.deadline;
    hw.reg[R(TUNE_STATUS)/4] |= M(TUNE_STATUS_CHECK_BUSY);
    for (unsigned n=0;n<6;++n) { ++ticks; xTaskNotifyGive(s.worker); (void)worker_turn(&s); }
    CHECK_EQ(s.deadline,deadline); CHECK_EQ(s.session.status.state,NEON_CAMERA_STARTING);
    ticks=deadline; (void)worker_turn(&s); CHECK_EQ(s.session.status.last_error,NEON_CAMERA_TIMEOUT);
    CHECK(s.session.status.claimed); CHECK(!hw.reg[R(DMA_IRQ_EN)/4]);
    hw.reg[R(TUNE_STATUS)/4] &= ~M(TUNE_STATUS_CHECK_BUSY); shutdown_service(&s);
    s=(neon_camera_freertos_t){0}; setup(&s);
    hw.stuck_irq=true; hw.set_bits=1; hw.reg[R(OUTPUT_IRQ_STATUS)/4]=1;
    for (unsigned n=0;n<4;++n) (void)worker_turn(&s);
    CHECK(s.storm); CHECK(s.session.status.claimed); CHECK_EQ(hw.reg[R(OUTPUT_IRQ_EN)/4],0);
    hw.stuck_irq=false; hw.set_bits=0; shutdown_service(&s);
}
static void startup_failure(void)
{
    neon_camera_freertos_t s={0}; neon_camera_freertos_config_t c=configuration();
    fail_queue=true; CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_BUSY); fail_queue=false;
    fail_task=true; CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_BUSY); CHECK(!s.commands); fail_task=false;
    setup(&s); shutdown_service(&s);
    /* Failure after claim but before registration must remain quarantined. */
    s=(neon_camera_freertos_t){0}; mmio_init(&hw); CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_OK);
    s.backend.port.io=(fx1_isp_io_t){&s,service_read,service_write,mmio_barrier};
    s.backend.port.prepare=service_prepare; s.backend.port.complete=service_complete;
    fail_register=true;
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    CHECK_EQ(r.result,NEON_CAMERA_HW_ERROR); CHECK(s.session.status.claimed); CHECK(!handler); fail_register=false;
    shutdown_service(&s);
}
static void continuous_requests_have_individual_deadlines(void)
{
    neon_camera_freertos_t s={0}; setup(&s);
    for (uint8_t i=0;i<4;++i) {
        neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=i,.tag=i}});
        CHECK_EQ(r.result,NEON_CAMERA_OK);
    }
    mmio_admit(&hw);
    for (uint32_t i=0;i<16;++i) {
        ticks+=3;
        mmio_retire(&hw,(uint8_t)(i%4u),i+1u,7); (void)worker_turn(&s);
        neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});
        CHECK_EQ(r.result,NEON_CAMERA_OK); neon_camera_frame_t frame=r.frame;
        r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame}); CHECK_EQ(r.result,NEON_CAMERA_OK);
        r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_COLLECT_REQUEST,.generation=1});
        CHECK_EQ(r.result,NEON_CAMERA_OK); CHECK_EQ(r.request.result,NEON_CAMERA_OK);
        if (i+4u<16u) {
            r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=(uint8_t)(i%4u),.tag=i+4u}});
            CHECK_EQ(r.result,NEON_CAMERA_OK);
        }
        CHECK_EQ(s.session.status.last_error,NEON_CAMERA_OK); CHECK(!s.timed_out);
    }
    CHECK(ticks>s.config.timeout_ticks); CHECK_EQ(s.session.status.retired,16);
    CHECK(!s.deadline_active); shutdown_service(&s);
}
static void service_compute_stop_lifetime(void)
{
    static neon_camera_pipeline_t pipeline;
    static _Alignas(16) unsigned char workspace[64];
    static const unsigned char bins[1]={1};
    neon_camera_pipeline_config_t pc={.workspace=workspace,.workspace_bytes=sizeof(workspace),
        .sensor_bin=bins,.tuning_bin=bins,.sensor_bytes=1,.tuning_bytes=1,.engines=3,.timeout_ticks=20,
        .algorithm={NEON_ISP_3A_ABI_VERSION,64,48,12,0,NEON_ISP_3A_REPLAY}};
    CHECK_EQ(neon_camera_pipeline_init(&pipeline,&pc),NEON_CAMERA_OK);
    test_pipeline=&pipeline;
    neon_camera_freertos_t s={0}; setup(&s); test_pipeline=NULL;
    CHECK(pipeline.running); CHECK_EQ(pipeline.epoch,1);
    neon_camera_reply_t reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=0,.tag=42}});
    CHECK_EQ(reply.result,NEON_CAMERA_OK);
    mmio_admit(&hw); (void)worker_turn(&s); mmio_retire(&hw,0,1,7); (void)worker_turn(&s);
    neon_camera_stats_key_t key={.generation=1,.recovery_epoch=1,.frame=1,.profile=7,.context={10,20,30}};
    neon_camera_stats_lease_t lease; neon_camera_stats_snapshot_t *snapshot;
    CHECK_EQ(neon_camera_stats_begin(&pipeline.pool,&key,&lease,&snapshot),NEON_CAMERA_OK);
    snapshot->aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=1,.profile=7,.context=10,.width=64,.height=48};
    snapshot->awb.identity=snapshot->aec.identity; snapshot->awb.identity.context=20;
    snapshot->aec.columns=snapshot->aec.rows=1; snapshot->aec.zone_width=64; snapshot->aec.zone_height=48;
    snapshot->aec.domain=1; snapshot->awb.columns=snapshot->awb.rows=1;
    CHECK_EQ(neon_camera_stats_publish(&pipeline.pool,lease,3),NEON_CAMERA_OK);
    neon_camera_capture_evidence_t capture={.key=key,.source_sequence=100,.source_sequence_valid=true,
        .controls_valid=true,.capture_valid=true,.effective={123,256,256,256}};
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_CAPTURE_EVIDENCE,.generation=1,.capture=capture});
    CHECK_EQ(reply.result,NEON_CAMERA_OK); CHECK(s.session.compute_pending);
    neon_camera_compute_job_t job;
    CHECK_EQ(xQueueReceive(s.compute_jobs,&job,0),pdTRUE);
    CHECK_EQ(job.capture.source_sequence,100);
    /* Deterministic worker step instead of running an infinite fake task. */
    neon_camera_compute_result_t result;
    neon_camera_pipeline_compute(&pipeline,&job,&result);
    CHECK_EQ(result.result,NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    mmio_recovery_done(&hw,0); (void)worker_turn(&s);
    CHECK(s.session.status.drained); CHECK(s.session.status.claimed);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});
    CHECK_EQ(reply.result,NEON_CAMERA_OK); neon_camera_frame_t frame=reply.frame;
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame});
    CHECK_EQ(reply.result,NEON_CAMERA_OK); CHECK(s.session.status.claimed); /* Active compute still pins. */
    CHECK_EQ(job.snapshot->key.frame,1);
    CHECK_EQ(xQueueSend(s.compute_results,&result,0),pdTRUE);
    (void)worker_turn(&s); (void)worker_turn(&s);
    CHECK(!s.session.status.claimed); CHECK(!s.session.compute_pending); CHECK(!handler);
    CHECK_EQ(pipeline.stale,1); CHECK(neon_camera_pipeline_idle(&pipeline));
    CHECK_EQ(neon_camera_pipeline_collect(&pipeline,&result),NEON_CAMERA_NO_DATA);
    vQueueDelete(s.compute_jobs); vQueueDelete(s.compute_results); vQueueDelete(s.commands);
}
static void stream_deadlines_without_raw_requests(void)
{
    neon_camera_freertos_t s={0}; test_direct_stream=true; setup(&s); test_direct_stream=false;
    mmio_admit(&hw); (void)worker_turn(&s);
    CHECK_EQ(s.session.outstanding,0); CHECK(s.stream_timing[0].active);
    ticks=10; mmio_admit(&hw); (void)worker_turn(&s);
    CHECK(s.stream_timing[1].active); CHECK(!s.timed_out);
    ticks=20; (void)worker_turn(&s);
    CHECK(s.timed_out); CHECK_EQ(s.session.status.last_error,NEON_CAMERA_TIMEOUT);
    CHECK(s.session.status.claimed); CHECK(!s.session.status.drained);
    CHECK_EQ(hw.valid_writes,0);
    shutdown_service(&s);
}
static unsigned sensor_submits;
static bool sensor_observation;
static neon_camera_result_t feedback_capture(void *user,const neon_camera_frame_t *frame,neon_camera_capture_evidence_t *e)
{
    (void)user;
    e->source_sequence=100+frame->identity.ingress_frame;e->effective.exposure_lines=123;e->effective.analog_gain_q8=256;
    e->controls_valid=e->capture_valid=e->source_sequence_valid=true;
    return NEON_CAMERA_OK; /* Explicit host fixture evidence, not a sensor model. */
}
static neon_camera_result_t feedback_submit(void *user,uint64_t serial,const neon_camera_controls_t *value,uint32_t *accepted)
{
    (void)user;CHECK(serial!=0);CHECK_EQ(value->exposure_lines,123);++sensor_submits;
    *accepted=value->valid;return NEON_CAMERA_OK;
}
static neon_camera_result_t feedback_observe(void *user,uint64_t *serial,neon_camera_control_frame_t *frame,neon_camera_controls_t *value)
{
    (void)user;if(!sensor_observation) return NEON_CAMERA_NO_DATA;
    sensor_observation=false;*serial=1;
    *frame=(neon_camera_control_frame_t){.generation=1,.recovery_epoch=1,.source_sequence=102,.ingress_frame=2,.ingress_valid=true};
    *value=(neon_camera_controls_t){.valid=3,.exposure_lines=123,.analogue_gain_q8=256};
    return NEON_CAMERA_OK;
}
static void automatic_iq_feedback_and_retry(void)
{
    static neon_camera_pipeline_t p;
    static neon_camera_feedback_t f;
    static fx1_isp_profile_t baseline;
    static _Alignas(16) unsigned char aw[64],iw[64];static const unsigned char bins[1]={1};
    neon_camera_pipeline_config_t pc={.algorithm={NEON_ISP_3A_ABI_VERSION,64,48,12,0,NEON_ISP_3A_REPLAY},
        .workspace=aw,.workspace_bytes=sizeof(aw),.iq_workspace=iw,.iq_workspace_bytes=sizeof(iw),
        .sensor_bin=bins,.sensor_bytes=1,.tuning_bin=bins,.tuning_bytes=1,.engines=3,.timeout_ticks=100};
    CHECK_EQ(neon_camera_pipeline_init(&p,&pc),NEON_CAMERA_OK);
    fx1_isp_statistics_config_t stats={.engines=3,.ae_clip_max=4095,.ae_oe=4095};
    neon_camera_feedback_port_t port={NULL,feedback_capture,feedback_submit,feedback_observe};
    CHECK_EQ(neon_camera_feedback_prepare(&f,&p,&stats,&port,&baseline,7),NEON_CAMERA_OK);
    test_pipeline=&p;test_feedback=&f;test_baseline=&baseline;
    neon_camera_freertos_t s={0};setup(&s);test_pipeline=NULL;test_feedback=NULL;test_baseline=NULL;
    neon_camera_reply_t reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=0,.tag=42}});
    CHECK_EQ(reply.result,NEON_CAMERA_OK);mmio_admit(&hw);(void)worker_turn(&s);mmio_retire(&hw,0,1,7);(void)worker_turn(&s);
    neon_camera_stats_key_t key={.generation=1,.recovery_epoch=1,.frame=1,.profile=7,.context={7,7,0}};
    neon_camera_stats_lease_t lease;neon_camera_stats_snapshot_t *snapshot=NULL;
    CHECK_EQ(neon_camera_stats_begin(&p.pool,&key,&lease,&snapshot),NEON_CAMERA_OK);
    if(!snapshot) {shutdown_service(&s);return;}
    snapshot->aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=1,.profile=7,.context=7,.width=64,.height=48};
    snapshot->awb.identity=snapshot->aec.identity;
    snapshot->aec.columns=snapshot->aec.rows=snapshot->awb.columns=snapshot->awb.rows=1;
    snapshot->aec.zone_width=64;snapshot->aec.zone_height=48;snapshot->aec.domain=1;
    CHECK_EQ(neon_camera_stats_publish(&p.pool,lease,3),NEON_CAMERA_OK);(void)worker_turn(&s);
    neon_camera_compute_job_t job;CHECK_EQ(xQueueReceive(s.compute_jobs,&job,0),pdTRUE);
    CHECK_EQ(p.iq_borrow_serial,job.serial);neon_camera_compute_result_t result;
    neon_camera_pipeline_compute(&p,&job,&result);CHECK_EQ(result.result,NEON_CAMERA_OK);CHECK(result.iq!=NULL);
    p.iq_output.ccm.matrix_q3_9[0]=600; /* Distinct host fixture result exercises APPLY. */
    sensor_submits=0;hw.reg[R(TUNE_STATUS)/4]|=M(TUNE_STATUS_BANK1_REFERENCED);
    CHECK_EQ(xQueueSend(s.compute_results,&result,0),pdTRUE);(void)worker_turn(&s);
    CHECK(f.have_staged);CHECK(f.have_pending);CHECK_EQ(p.iq_borrow_serial,0);CHECK_EQ(sensor_submits,1);
    CHECK_EQ(f.controls.records[0].accepted,3);CHECK(!f.controls.records[0].effective_observed);
    hw.reg[R(TUNE_STATUS)/4]&=~M(TUNE_STATUS_BANK1_REFERENCED);sensor_observation=true;(void)worker_turn(&s);
    CHECK_EQ(f.queued,1);CHECK(!f.have_pending);CHECK(!f.have_staged);CHECK_EQ(sensor_submits,1);
    CHECK(f.controls.records[0].effective_observed);CHECK_EQ(f.controls.records[0].effective_frame.source_sequence,102);
    for(unsigned i=0;i<8;++i) (void)worker_turn(&s);
    CHECK_EQ(hw.reg[R(WB_GAIN_R)/4],425);CHECK_EQ(hw.reg[R(CCM_CRR)/4],600);
    CHECK(f.isp_history[1].source.measured_valid);CHECK_EQ(f.isp_history[1].source.measured_frame,1);
    CHECK_EQ(f.isp_history[1].source.gain_q8,256);CHECK_EQ(f.isp_history[1].source.source_sequence,101);
    CHECK(s.session.status.profile_pending); /* No next accepted SOF, not applied. */
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS,.generation=1});
    CHECK_EQ(reply.status.profile_progress,NEON_CAMERA_PROFILE_ARMED);
    CHECK_EQ(reply.status.profile_id,8);CHECK(reply.status.profile_pending);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});CHECK_EQ(reply.result,NEON_CAMERA_OK);
    neon_camera_frame_t frame=reply.frame;
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame});CHECK_EQ(reply.result,NEON_CAMERA_OK);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=1,.input={.slot=1,.tag=43}});
    CHECK_EQ(reply.result,NEON_CAMERA_OK);mmio_admit(&hw);(void)worker_turn(&s);mmio_retire(&hw,1,2,8);(void)worker_turn(&s);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS,.generation=1});
    CHECK_EQ(reply.status.profile_progress,NEON_CAMERA_PROFILE_APPLIED);
    CHECK_EQ(reply.status.profile_id,8);CHECK_EQ(reply.status.profile_applied_frame,2);
    key.frame=2;key.profile=8;key.context[0]=key.context[1]=8;
    CHECK_EQ(neon_camera_stats_begin(&p.pool,&key,&lease,&snapshot),NEON_CAMERA_OK);
    snapshot->aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=2,.profile=8,.context=8,.width=64,.height=48};
    snapshot->awb.identity=snapshot->aec.identity;snapshot->aec.columns=snapshot->aec.rows=snapshot->awb.columns=snapshot->awb.rows=1;
    snapshot->aec.zone_width=64;snapshot->aec.zone_height=48;snapshot->aec.domain=1;
    CHECK_EQ(neon_camera_stats_publish(&p.pool,lease,3),NEON_CAMERA_OK);(void)worker_turn(&s);
    CHECK_EQ(xQueueReceive(s.compute_jobs,&job,0),pdTRUE);neon_camera_pipeline_compute(&p,&job,&result);
    p.iq_output.ccm.matrix_q3_9[0]=600; /* Identical to the now-active profile. */
    CHECK_EQ(xQueueSend(s.compute_results,&result,0),pdTRUE);(void)worker_turn(&s);
    CHECK_EQ(f.unchanged,1);CHECK_EQ(f.queued,1);CHECK_EQ(p.iq_borrow_serial,0);CHECK(!s.session.status.profile_pending);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});CHECK_EQ(reply.result,NEON_CAMERA_OK);
    frame=reply.frame;CHECK(frame.iq_source.measured_valid);CHECK_EQ(frame.iq_source.measured_frame,1);
    reply=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame});CHECK_EQ(reply.result,NEON_CAMERA_OK);
    shutdown_service(&s);vQueueDelete(s.compute_jobs);vQueueDelete(s.compute_results);
}
int main(void)
{
    /* Exercise fixture attach/detach helpers too, then use real service hooks. */
    isp_mmio_t probe; mmio_init(&probe); fx1_isp_backend_port_t p=mmio_port(&probe);
    CHECK(p.attach(&probe)); p.detach(&probe);
    RUN(automatic_iq_feedback_and_retry);
    RUN(stream_deadlines_without_raw_requests);
    RUN(service_compute_stop_lifetime);
    RUN(queue_saturation_stop_and_stale); RUN(lost_wakeup_coalescing_and_consumer_stop);
    RUN(continuous_requests_have_individual_deadlines); RUN(timer_progress_timeout_and_storm); RUN(startup_failure);
    CHECK_EQ(registrations,unregistrations); CHECK_EQ(critical,0);
    return TEST_REPORT();
}
