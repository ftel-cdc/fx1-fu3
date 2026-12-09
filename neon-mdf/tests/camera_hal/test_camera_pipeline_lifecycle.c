/* Reuse the deterministic kernel + ISP fixture, with real CSI/PHY APIs. This
 * exercises owner lifecycle and ownership, not FPGA pixel or clock timing. */
#define main camera_service_regression_main
#include "test_camera_freertos.c"
#undef main
static neon_camera_freertos_t *active;
static unsigned prepares, starts, stops;
static neon_camera_result_t prepare_result, stop_result, start_result;
static TickType_t prepare_delay;
static bool stop_during_prepare;
static bool give_link;
static neon_camera_result_t validate_sensor(void *u,const neon_isp_session_config_t *v)
{
    (void)u;
    return v->width==64 && v->height==48 && v->raw_depth==12 && v->bayer_pattern==0 ? NEON_CAMERA_OK : NEON_CAMERA_INVALID;
}
static neon_camera_result_t prepare_sensor(void *u,const neon_isp_session_config_t *v,const neon_isp_3a_controls_t *initial)
{
    (void)u; (void)initial; ++prepares;
    neon_camera_status_t status; neon_camera_freertos_status(active,&status);
    CHECK_EQ(status.pipeline.phase,NEON_CAMERA_PIPELINE_PREPARING); CHECK(status.pipeline.source_owned);
    CHECK_EQ(v->width,64); CHECK_EQ(CSI_GET_REG(STREAM_CONFIG)&1u,0);
    CSI_SET_REG(PROTOCOL_CONFIG,NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_MAX_LANES_MASK);
    CSI_SET_REG(PHY_STATUS,NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_STOPSTATE_MASK);
    CSI_SET_REG(LANE_STATUS,UINT32_MAX);
    ticks+=prepare_delay;
    if(stop_during_prepare) CHECK_EQ(neon_camera_freertos_stop(active,active->cached_status.generation),NEON_CAMERA_PENDING);
    return prepare_result;
}
static neon_camera_result_t start_sensor(void *u)
{
    (void)u; ++starts;
    CHECK(active->session.status.hardware.ingress_ready);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),3);
    CHECK_EQ(CSI_GET_REG(DMA_CONTROL)&3u,0);
    CHECK(active->session.status.profile_progress!=NEON_CAMERA_PROFILE_APPLIED);
    if(give_link) {
        CSI_SET_REG(PHY_STATUS,NEON_FX1_MIPI_CSI2_PHY_STATUS_CL_RXCLKACTIVEHS_MASK);
        CSI_SET_REG(PROTOCOL_CONFIG,CSI_GET_REG(PROTOCOL_CONFIG) |
            (1u<<NEON_FX1_MIPI_CSI2_PROTOCOL_CONFIG_ACTIVE_LANES_APPLIED_SHIFT));
    }
    return start_result;
}
static neon_camera_result_t stop_sensor(void *u)
{
    (void)u; ++stops;
    CHECK(!active->session.status.claimed || active->session.stop_requested);
    return stop_result;
}
static neon_camera_source_config_t sensor_config(void)
{
    neon_camera_source_config_t c={.validate=validate_sensor,.prepare=prepare_sensor,.start=start_sensor,.stop=stop_sensor,
        .prepare_ticks=10,.link_ticks=10,.first_frame_ticks=15,.stop_ticks=20};
    neon_phy_mipi_dphy_get_default_opts(2,1500000000,&c.link);
    return c;
}
static void boot(neon_camera_freertos_t *s,const neon_camera_source_config_t *source)
{
    prepares=starts=stops=0; prepare_result=stop_result=start_result=NEON_CAMERA_OK; give_link=true; active=s;
    test_direct_stream=true; test_source=source; setup(s); test_direct_stream=false; test_source=NULL;
}
static void drain(neon_camera_freertos_t *s)
{
    for(unsigned n=0;n<5;++n) { mmio_recovery_done(&hw,0); (void)worker_turn(s); }
    CHECK(!s->session.status.claimed); CHECK(!s->source_status.source_owned);
    CHECK_EQ(s->cached_status.pipeline.phase,NEON_CAMERA_PIPELINE_STOPPED);
}
static void sensor_start_frame_fault_and_lease(void)
{
    neon_camera_source_config_t source=sensor_config(); neon_camera_freertos_t s={0}; boot(&s,&source);
    CHECK_EQ(prepares,1); CHECK_EQ(starts,1); CHECK_EQ(stops,0);
    CHECK_EQ(s.cached_status.pipeline.phase,NEON_CAMERA_PIPELINE_FIRST_FRAME);
    CHECK(s.cached_status.pipeline.link_confirmed); CHECK_EQ(hw.valid_writes,0);
    CHECK_EQ(s.csi.config.width,64); CHECK_EQ(s.csi.config.height,48); CHECK_EQ(s.csi.config.raw_format,NEON_CSI_RAW12);
    CHECK_EQ(CSI_GET_REG(IRQ_ENABLE),0);
    mmio_admit(&hw); mmio_retire(&hw,0,1,7); (void)worker_turn(&s);
    CHECK_EQ(s.cached_status.pipeline.phase,NEON_CAMERA_PIPELINE_RUNNING);
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});
    CHECK_EQ(r.result,NEON_CAMERA_OK); neon_camera_frame_t frame=r.frame;
    CSI_SET_REG(IRQ_STATUS,NEON_FX1_MIPI_CSI2_IRQ_STATUS_ECC_1BIT_ERROR_MASK |
        NEON_FX1_MIPI_CSI2_IRQ_STATUS_FRAME_DROPPED_MASK);
    (void)worker_turn(&s); CHECK_EQ(s.source_status.error,NEON_CAMERA_OK);
    CHECK(s.source_status.events[NEON_CSI_EVENT_PACKET]&NEON_CSI_SUB_EVENT_PACKET_ECC_CORRECTED);
    CHECK_EQ(CSI_GET_REG(IRQ_STATUS),0);
    stop_result=NEON_CAMERA_HW_ERROR;
    CSI_SET_REG(IRQ_STATUS,NEON_FX1_MIPI_CSI2_IRQ_STATUS_CRC_ERROR_MASK);
    (void)worker_turn(&s);
    CHECK_EQ(s.source_status.error,NEON_CAMERA_HW_ERROR); CHECK(s.cached_status.capture_quarantined);
    CHECK_EQ(s.source_status.fault_phase,NEON_CAMERA_PIPELINE_RUNNING);
    CHECK_EQ(s.source_status.cleanup_error,NEON_CAMERA_HW_ERROR); CHECK(s.source_status.source_owned);
    mmio_recovery_done(&hw,0); (void)worker_turn(&s);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_BUSY);
    stop_result=NEON_CAMERA_OK;
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    CHECK(!s.source_status.source_owned); CHECK(s.session.status.claimed); /* consumer still pins */
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame}); CHECK_EQ(r.result,NEON_CAMERA_OK);
    drain(&s); CHECK_EQ(s.source_status.error,NEON_CAMERA_HW_ERROR); CHECK_EQ(s.source_status.cleanup_error,NEON_CAMERA_OK);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_PENDING);
    CHECK_EQ(s.session.status.generation,2); CHECK_EQ(s.source_status.error,NEON_CAMERA_OK);
    shutdown_service(&s);
}
static void tpg_first_frame_timeout_and_restart_guard(void)
{
    neon_camera_source_config_t source={.test_pattern=true,.prepare_ticks=10,.link_ticks=10,.first_frame_ticks=7,.stop_ticks=20};
    neon_camera_freertos_t s={0}; boot(&s,&source);
    CHECK_EQ(starts,0); CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),3);
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_FIRST_FRAME);
    CHECK_EQ(s.csi.config.dma.buffer_size_bytes,0); CHECK(!s.csi.config.metadata.enable);
    ticks=7; (void)worker_turn(&s);
    CHECK_EQ(s.source_status.error,NEON_CAMERA_TIMEOUT); CHECK_EQ(s.source_status.fault_phase,NEON_CAMERA_PIPELINE_FIRST_FRAME);
    CHECK(s.session.stop_requested); CHECK(s.session.status.claimed);
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_BUSY);
    drain(&s); CHECK_EQ(CSI_GET_REG(STREAM_CONFIG)&1u,0); vQueueDelete(s.commands);
}
static void stop_while_starting_and_link_timeout(void)
{
    neon_camera_source_config_t source=sensor_config(); neon_camera_freertos_t s={0};
    /* setup stops before ingress when initial recovery is not completed. */
    active=&s; prepares=starts=stops=0; prepare_result=stop_result=start_result=NEON_CAMERA_OK;
    ticks=0; mmio_init(&hw); csi_mmio_reset();
    neon_camera_freertos_config_t c=configuration(); c.source=&source;
    c.session.stream.source=NEON_ISP_SOURCE_STREAM; c.session.stream.raw_stride=0;
    memset(c.session.stream.inputs,0,sizeof(c.session.stream.inputs));
    CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_OK);
    s.backend.port.io=(fx1_isp_io_t){&s,service_read,service_write,mmio_barrier}; s.backend.port.prepare=service_prepare; s.backend.port.complete=service_complete;
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_PENDING);
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_WAIT_INGRESS); CHECK_EQ(starts,0);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    CHECK_EQ(starts,0); drain(&s); vQueueDelete(s.commands);
    s=(neon_camera_freertos_t){0};
    /* Hold physical HS confirmation after sensor stream-on. */
    active=&s; give_link=false; test_direct_stream=true; test_source=&source;
    prepare_result=stop_result=start_result=NEON_CAMERA_OK; setup(&s); test_direct_stream=false; test_source=NULL;
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_LINK);
    ticks=s.source_deadline; (void)worker_turn(&s);
    CHECK_EQ(s.source_status.error,NEON_CAMERA_TIMEOUT); CHECK_EQ(s.source_status.fault_phase,NEON_CAMERA_PIPELINE_LINK);
    drain(&s); vQueueDelete(s.commands);
}
static void create_early(neon_camera_freertos_t *s,const neon_camera_source_config_t *source)
{
    ticks=0; mmio_init(&hw); csi_mmio_reset(); active=s;
    neon_camera_freertos_config_t c=configuration(); c.source=source;
    c.session.stream.source=NEON_ISP_SOURCE_STREAM; c.session.stream.raw_stride=0;
    memset(c.session.stream.inputs,0,sizeof(c.session.stream.inputs));
    CHECK_EQ(neon_camera_freertos_create(s,&c),NEON_CAMERA_OK);
    s->backend.port.io=(fx1_isp_io_t){s,service_read,service_write,mmio_barrier};
    s->backend.port.prepare=service_prepare; s->backend.port.complete=service_complete;
}
static void partial_prepare_timeout_and_stop_mailbox(void)
{
    neon_camera_source_config_t source=sensor_config(); neon_camera_freertos_t s={0};
    create_early(&s,&source); prepare_result=NEON_CAMERA_HW_ERROR; stop_result=NEON_CAMERA_PENDING;
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    CHECK_EQ(r.result,NEON_CAMERA_HW_ERROR); CHECK(!s.session.status.claimed); CHECK(s.source_status.source_owned);
    CHECK_EQ(s.source_status.fault_phase,NEON_CAMERA_PIPELINE_PREPARING);
    ticks=s.source_stop_deadline; (void)worker_turn(&s);
    CHECK(s.source_status.source_owned); CHECK_EQ(s.source_status.cleanup_error,NEON_CAMERA_TIMEOUT);
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_FAULTED);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_BUSY);
    stop_result=NEON_CAMERA_OK; CHECK_EQ(neon_camera_freertos_stop(&s,0),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    drain(&s); CHECK_EQ(s.source_status.error,NEON_CAMERA_HW_ERROR); vQueueDelete(s.commands);
    s=(neon_camera_freertos_t){0}; create_early(&s,&source);
    prepare_result=NEON_CAMERA_OK; prepare_delay=10;
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_TIMEOUT);
    CHECK(!s.session.status.claimed); drain(&s); vQueueDelete(s.commands); prepare_delay=0;
    s=(neon_camera_freertos_t){0}; create_early(&s,&source); starts=0; stop_during_prepare=true;
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); stop_during_prepare=false;
    CHECK_EQ(r.result,NEON_CAMERA_CANCELLED); CHECK_EQ(starts,0); CHECK(!s.session.status.claimed);
    drain(&s); vQueueDelete(s.commands);
}
static void csi_stop_failure_and_isp_drain_timeout(void)
{
    neon_camera_source_config_t source=sensor_config(); neon_camera_freertos_t s={0}; boot(&s,&source);
    CSI_SET_REG(DMA_STATUS,NEON_FX1_MIPI_CSI2_DMA_STATUS_DMA_BUSY_MASK);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_FAULTED); CHECK(s.source_status.source_owned);
    CHECK(!s.source_status.csi_off); CHECK(s.session.status.claimed);
    mmio_recovery_done(&hw,0); (void)worker_turn(&s); CHECK(s.session.status.claimed);
    CSI_SET_REG(DMA_STATUS,0);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    drain(&s); vQueueDelete(s.commands);
    s=(neon_camera_freertos_t){0}; boot(&s,&source);
    CHECK_EQ(neon_camera_freertos_stop(&s,1),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    CHECK(!s.source_status.source_owned); CHECK(s.session.status.claimed);
    ticks=s.source_stop_deadline; (void)worker_turn(&s);
    CHECK(s.session.status.claimed); CHECK_EQ(s.source_status.cleanup_error,NEON_CAMERA_TIMEOUT);
    CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_FAULTED);
    drain(&s); vQueueDelete(s.commands);
}
static void source_stall_does_not_create_capture_evidence(void)
{
    neon_camera_source_config_t source=sensor_config(); neon_camera_freertos_t s={0}; boot(&s,&source);
    mmio_admit(&hw); mmio_retire(&hw,0,1,7); (void)worker_turn(&s);
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=1});
    CHECK_EQ(r.result,NEON_CAMERA_OK); neon_camera_frame_t frame=r.frame;
    CHECK(!(frame.identity.valid&NEON_ISP_ID_CAPTURE_TIME)); /* CSI sticky/count diagnostics cannot certify SOF. */
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=1,.frame=frame}); CHECK_EQ(r.result,NEON_CAMERA_OK);
    ticks=s.source_progress_deadline; (void)worker_turn(&s);
    CHECK_EQ(s.source_status.error,NEON_CAMERA_TIMEOUT); CHECK_EQ(s.source_status.fault_phase,NEON_CAMERA_PIPELINE_RUNNING);
    drain(&s); vQueueDelete(s.commands);
}
static void failed_configure_and_start_retain_uncertain_hardware(void)
{
    neon_camera_source_config_t source={.test_pattern=true,.prepare_ticks=10,.link_ticks=10,.first_frame_ticks=15,.stop_ticks=20};
    neon_camera_freertos_t s={0}; create_early(&s,&source);
    CSI_SET_REG(DMA_STATUS,NEON_FX1_MIPI_CSI2_DMA_STATUS_DMA_BUSY_MASK);
    neon_camera_reply_t r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    CHECK_EQ(r.result,NEON_CAMERA_TIMEOUT); CHECK(s.source_status.source_owned); CHECK(s.csi_uncertain);
    CHECK(!s.session.status.claimed); CHECK_EQ(s.source_status.phase,NEON_CAMERA_PIPELINE_FAULTED);
    int32_t original=s.source_status.driver_error;
    CSI_SET_REG(DMA_STATUS,0);
    CHECK_EQ(neon_camera_freertos_stop(&s,0),NEON_CAMERA_PENDING); (void)worker_turn(&s); drain(&s);
    CHECK_EQ(s.source_status.driver_error,original); CHECK_EQ(s.source_status.error,NEON_CAMERA_TIMEOUT);
    vQueueDelete(s.commands);
    s=(neon_camera_freertos_t){0}; create_early(&s,&source);
    r=command(&s,(neon_camera_command_t){.kind=NEON_CAMERA_CMD_START}); CHECK_EQ(r.result,NEON_CAMERA_PENDING);
    CSI_SET_REG(CORE_STATUS,NEON_FX1_MIPI_CSI2_CORE_STATUS_SRC_SWITCH_PENDING_MASK);
    CSI_SET_REG(DMA_STATUS,NEON_FX1_MIPI_CSI2_DMA_STATUS_DMA_BUSY_MASK);
    mmio_recovery_done(&hw,0);
    for(unsigned n=0;n<24;++n) (void)worker_turn(&s);
    CHECK_EQ(s.source_status.error,NEON_CAMERA_TIMEOUT); CHECK(s.source_status.source_owned);
    CHECK(s.csi_uncertain); CHECK(s.session.status.claimed);
    CSI_SET_REG(CORE_STATUS,0); CSI_SET_REG(DMA_STATUS,0);
    CHECK_EQ(neon_camera_freertos_stop(&s,s.cached_status.generation),NEON_CAMERA_PENDING); (void)worker_turn(&s);
    drain(&s); vQueueDelete(s.commands);
}
static void ddr_does_not_bind_or_configure_csi(void)
{
    neon_camera_freertos_t s={0}; csi_mmio_reset();
    CSI_SET_REG(IP_VERSION,0); CSI_SET_REG(STREAM_CONFIG,0xa5);
    setup(&s);
    CHECK(!s.config.source); CHECK(!s.csi_bound); CHECK(!s.source_status.source_owned);
    CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),0xa5); CHECK_EQ(s.csi.state,NEON_CSI_STATE_RESET);
    shutdown_service(&s); CHECK_EQ(CSI_GET_REG(STREAM_CONFIG),0xa5);
}
static void create_rejects_missing_or_mismatched_source(void)
{
    neon_camera_freertos_t s={0}; neon_camera_freertos_config_t c=configuration();
    c.session.stream.source=NEON_ISP_SOURCE_STREAM; c.session.stream.raw_stride=0; memset(c.session.stream.inputs,0,sizeof(c.session.stream.inputs));
    CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_INVALID);
    neon_camera_source_config_t source=sensor_config(); c.source=&source; c.session.stream.bayer_pattern=1;
    CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_INVALID); CHECK(!s.worker);
    source.test_pattern=true; c.session.stream.width=62;
    CHECK_EQ(neon_camera_freertos_create(&s,&c),NEON_CAMERA_INVALID);
}
int main(void)
{
    RUN(ddr_does_not_bind_or_configure_csi);
    RUN(failed_configure_and_start_retain_uncertain_hardware);
    RUN(partial_prepare_timeout_and_stop_mailbox);
    RUN(csi_stop_failure_and_isp_drain_timeout);
    RUN(source_stall_does_not_create_capture_evidence);
    RUN(create_rejects_missing_or_mismatched_source);
    RUN(sensor_start_frame_fault_and_lease);
    RUN(tpg_first_frame_timeout_and_restart_guard);
    RUN(stop_while_starting_and_link_timeout);
    CHECK_EQ(registrations,unregistrations); CHECK_EQ(critical,0);
    return TEST_REPORT();
}
