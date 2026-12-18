#include "test_common.h"
#include "isp/neon_isp_geometry.h"
#include "isp/neon_isp_stats.h"
#include "neon_camera_runtime.h"

static neon_camera_result_t test_submit(neon_camera_session_t *s, uint32_t tag)
{
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(s, &result) == NEON_CAMERA_OK) {}
    neon_isp_session_input_t input = {.slot = s->cursor, .tag = tag};
    return neon_camera_session_submit(s, &input);
}
#include "neon_camera_runtime.h"
#include "isp/neon_isp_claim.h"
#include "isp/platform/fx1/fx1_isp_profile_txn.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "host/isp_runtime_mmio.h"
static fx1_isp_profile_t scalar = FX1_ISP_PROFILE_INITIALIZER;
static neon_camera_session_config_t configuration(fx1_isp_backend_t *b)
{
    neon_camera_session_config_t c = {.backend = fx1_isp_backend_ops(), .device = b,
        .baseline = {&scalar, sizeof(scalar), 7},
        .stream = {.width = 64, .height = 48, .raw_stride = 128, .y_stride = 64, .uv_stride = 64,
            .dma_alignment = 16, .raw_depth = 12}};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t base = 0x100000u + i * 0x10000u;
        c.stream.inputs[i] = (neon_isp_session_span_t){base,6144};
        c.stream.outputs[i] = (neon_isp_session_buffer_t){{base+0x2000u,3072}, {base+0x4000u,1536}};
    }
    return c;
}
static void setup(neon_camera_session_t *s, fx1_isp_backend_t *b, isp_mmio_t *m)
{
    mmio_init(m); fx1_isp_backend_port_t p = mmio_port(m);
    CHECK_EQ(fx1_isp_backend_init(b, &p), NEON_CAMERA_OK);
    neon_camera_session_config_t c = configuration(b);
    CHECK_EQ(neon_camera_session_init(s, &c), NEON_CAMERA_OK);
    m->owner = s;
    CHECK_EQ(neon_camera_session_start(s), NEON_CAMERA_PENDING);
    mmio_recovery_done(m, 0);
    for (unsigned i = 0; i < 128; ++i) (void)neon_camera_session_poll(s);
    m->reset_requests = 0;
    CHECK_EQ(m->reg[R(TUNE_STATUS)/4] & M(TUNE_STATUS_PENDING), M(TUNE_STATUS_PENDING));
    CHECK_EQ(s->status.state, NEON_CAMERA_STARTING);
}
static void shutdown_session(neon_camera_session_t *s, isp_mmio_t *m)
{
    CHECK_EQ(neon_camera_session_stop(s), NEON_CAMERA_PENDING);
    for (unsigned n = 0; n < 3; ++n) (void)neon_camera_session_poll(s);
    for (unsigned n = 0; n < 4; ++n) {
        mmio_recovery_done(m, 0); (void)neon_camera_session_poll(s);
    }
    neon_camera_frame_t f;
    while (neon_camera_session_acquire(s, &f) == NEON_CAMERA_OK)
        CHECK_EQ(neon_camera_session_return(s, &f), NEON_CAMERA_OK);
    CHECK(!s->status.claimed);
    CHECK_EQ(m->detaches, m->attaches);
}
static void irq_w1c_and_set_wins(void)
{
    isp_mmio_t m; mmio_init(&m); fx1_isp_backend_port_t p = mmio_port(&m);
    m.reg[R(COMMON_IRQ_STATUS)/4] = 7; m.reg[R(DMA_IRQ_STAT)/4] = 255; m.reg[R(OUTPUT_IRQ_STATUS)/4] = 0x77;
    fx1_isp_irq_gate(&p.io);
    CHECK_EQ(m.reg[R(COMMON_IRQ_STATUS)/4], 7);
    fx1_isp_irq_bits_t c = fx1_isp_irq_read(&p.io);
    m.set_offset = R(DMA_IRQ_STAT); m.set_bits = FX1_IRQ_OUTPUT_DONE;
    fx1_isp_irq_ack(&p.io, c, (fx1_isp_irq_bits_t){1,FX1_IRQ_OUTPUT_DONE | FX1_IRQ_STREAM,1});
    CHECK_EQ(m.ack_common, 1); CHECK_EQ(m.ack_dma, FX1_IRQ_OUTPUT_DONE | FX1_IRQ_STREAM); CHECK_EQ(m.ack_output, 1);
    CHECK_EQ(m.reg[R(DMA_IRQ_STAT)/4], 127);
    CHECK_EQ(m.reg[R(COMMON_IRQ_STATUS)/4], 6);
    CHECK(fx1_isp_irq_rearm(&p.io, fx1_isp_irq_session_masks(FX1_ISP_TUNE_CAPS_RO_MASK)));
    CHECK_EQ(m.reg[R(COMMON_IRQ_EN)/4], 0); CHECK_EQ(m.reg[R(DMA_IRQ_EN)/4], 0);
    m.reg[R(COMMON_IRQ_STATUS)/4] = m.reg[R(DMA_IRQ_STAT)/4] = m.reg[R(OUTPUT_IRQ_STATUS)/4] = 0;
    m.arm_offset = R(OUTPUT_IRQ_STATUS); m.arm_bits = 1;
    CHECK(fx1_isp_irq_rearm(&p.io, fx1_isp_irq_session_masks(FX1_ISP_TUNE_CAPS_RO_MASK)));
    m.reg[R(OUTPUT_IRQ_STATUS)/4] = 0;
    CHECK(!fx1_isp_irq_rearm(&p.io, (fx1_isp_irq_bits_t){7,255,0x77}));
    CHECK_EQ(m.reg[R(DMA_IRQ_EN)/4] & FX1_IRQ_UNDERRUN, 0);
    CHECK(m.reg[R(DMA_IRQ_EN)/4] & FX1_IRQ_STREAM);
    /* An unobserved late bit must never be acknowledged by an old snapshot. */
    fx1_isp_irq_ack(&p.io, (fx1_isp_irq_bits_t){0,0,0}, (fx1_isp_irq_bits_t){UINT32_MAX,UINT32_MAX,UINT32_MAX});
    CHECK_EQ(m.ack_dma, FX1_IRQ_OUTPUT_DONE | FX1_IRQ_STREAM);
}
static void profile_rotation_and_leases(void)
{
    neon_camera_session_t s = {0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s, &b, &m);
    neon_camera_frame_t held[4];
    for (uint8_t i = 0; i < 4; ++i) {
        CHECK_EQ(test_submit(&s, 500u+i), NEON_CAMERA_OK);
        mmio_admit(&m); (void)neon_camera_session_poll(&s);
        mmio_retire(&m, i, 1u+i, 7);
        CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
        CHECK_EQ(neon_camera_session_acquire(&s, &held[i]), NEON_CAMERA_OK);
        CHECK_EQ(held[i].identity.ingress_frame, 1u+i);
        CHECK_EQ(held[i].identity.profile_id, 7);
        CHECK_EQ(neon_camera_timestamp_span(held[i].identity.output_sof, held[i].identity.output_eof), 4);
        CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_NO_DATA);
        CHECK_EQ(s.status.retired, 1u+i);
    }
    CHECK_EQ(m.completed, 8); CHECK_EQ(m.prepared, 12);
    CHECK_EQ(m.reg[R(ODMA_BUF_DONE)/4], 15);
    CHECK_EQ(m.reg[R(ODMA_BUF_DONE)/4] & 1u, 1u);
    /* Returning slot 1 cannot skip consumer-held head 0. */
    CHECK_EQ(neon_camera_session_return(&s, &held[1]), NEON_CAMERA_OK);
    CHECK_EQ(m.reg[R(ODMA_BUF_DONE)/4] & 1u, 1u);
    CHECK_EQ(neon_camera_session_return(&s, &held[0]), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s, &held[0]), NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_session_return(&s, &held[2]), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s, &held[3]), NEON_CAMERA_OK);
    neon_isp_session_transaction_t t = {{&scalar,sizeof(scalar),8},NEON_ISP_APPLY_NEXT,0};
    CHECK_EQ(neon_camera_session_apply(&s, &t, 5), NEON_CAMERA_PENDING);
    for (unsigned n = 0; n < 4; ++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(test_submit(&s, 99), NEON_CAMERA_OK);
    mmio_admit(&m); CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK(!s.status.profile_pending);
    mmio_retire(&m, 0, 5, 8); (void)neon_camera_session_poll(&s);
    shutdown_session(&s, &m);
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(&s, &result) == NEON_CAMERA_OK) {}
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    mmio_recovery_done(&m, 0);
    for (unsigned n = 0; n < 24; ++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(s.cursor, 0); CHECK_EQ(neon_camera_session_return(&s, &held[0]), NEON_CAMERA_STALE);
    shutdown_session(&s, &m); /* Second detach expected separately. */
}
static void fault_preserves_done_and_stable_records(void)
{
    neon_camera_session_t s = {0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s, &b, &m); CHECK_EQ(test_submit(&s, 11), NEON_CAMERA_OK);
    mmio_admit(&m); (void)neon_camera_session_poll(&s); mmio_retire(&m, 0, 1, 7);
    m.reg[R(DMA_ERR)/4] = 8; m.reg[R(DMA_IRQ_STAT)/4] |= FX1_IRQ_AXI;
    m.reg[R(COMMON_IRQ_STATUS)/4] |= 2; m.reg[R(COMMON_RECOVERY_SEQUENCE)/4] = UINT32_MAX;
    m.reg[R(COMMON_RECOVERY_STATUS)/4] = M(COMMON_RECOVERY_STATUS_BUSY);
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_HW_ERROR);
    CHECK_EQ(s.status.retired, 1); CHECK_EQ(s.status.state, NEON_CAMERA_FAULTED);
    neon_camera_frame_t f; CHECK_EQ(neon_camera_session_acquire(&s, &f), NEON_CAMERA_OK);
    CHECK_EQ(f.identity.ingress_frame, 1); CHECK_EQ(m.reset_requests, 0);
    CHECK_EQ(neon_camera_session_stop(&s), NEON_CAMERA_PENDING);
    for (unsigned n = 0; n < 10; ++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reset_requests, 0); CHECK(s.status.claimed);
    m.reg[R(COMMON_ABORT0_FRAME)/4] = 2; m.reg[R(COMMON_ABORT0_OUTCOME)/4] = 0x101;
    mmio_recovery_done(&m, 1); m.unstable_sequence = true;
    (void)neon_camera_session_poll(&s);
    CHECK(s.status.hardware.recovery_sequence != UINT32_MAX); /* Previous stable copy survives. */
    CHECK_EQ(m.reset_requests, 0);
    m.unstable_sequence = false; m.reg[R(COMMON_RECOVERY_SEQUENCE)/4] = UINT32_MAX;
    (void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.hardware.recovery_records[0].ingress_frame, 2);
    CHECK_EQ(m.reset_requests, 1); CHECK_EQ(m.reg[R(COMMON_RECOVERY_SEQUENCE)/4], 0);
    mmio_recovery_done(&m, 0); (void)neon_camera_session_poll(&s);
    CHECK(s.status.claimed); CHECK(s.status.drained);
    CHECK_EQ(neon_camera_session_return(&s, &f), NEON_CAMERA_OK);
    CHECK(!s.status.claimed); CHECK_EQ(m.detaches, 1);
}
static void stats_discard_and_timeout(void)
{
    neon_camera_session_t s = {0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s, &b, &m);
    m.ready[0]=2; m.ready[1]=1; m.ready[2]=2;
    m.reg[R(TUNE_AEC_STATUS)/4]=4; m.reg[R(AWB_RESULT_STATUS)/4]=1; m.reg[R(TUNE_AF_STATUS)/4]=4;
    m.reg[R(TUNE_AEC_FRAME)/4]=20; m.reg[R(TUNE_AF_FRAME)/4]=22;
    m.reg[R(AWB_FRAME_ID)/4]=21; m.reg[R(COMMON_IRQ_STATUS)/4]=4;
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK_EQ(b.stats_discarded[0],2); CHECK_EQ(b.stats_discarded[1],1); CHECK_EQ(b.stats_discarded[2],2);
    CHECK_EQ(b.stats_frame[0],20); CHECK_EQ(b.stats_frame[1],21); CHECK_EQ(b.stats_frame[2],22);
    CHECK_EQ(m.releases[0],2); CHECK_EQ(m.releases[1],1); CHECK_EQ(m.releases[2],2);
    (void)neon_camera_session_poll(&s); CHECK_EQ(b.stats_discarded[0],2); CHECK_EQ(s.status.retired,0);
    CHECK_EQ(test_submit(&s,33),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_timeout(&s),NEON_CAMERA_TIMEOUT); CHECK(s.status.claimed);
    CHECK(s.input_owned[0]);
    CHECK(!neon_isp_device_claim(&m));
    /* Timeout is not drain. STOP initiates safe DMA recovery even when
     * outstanding work cannot progress due to a held output head. */
    CHECK_EQ(neon_camera_session_stop(&s),NEON_CAMERA_PENDING);
    (void)neon_camera_session_poll(&s); CHECK_EQ(m.reset_requests,1);
    CHECK(s.status.claimed);
    mmio_recovery_done(&m,1); m.reg[R(COMMON_ABORT0_FRAME)/4]=1;
    m.reg[R(COMMON_ABORT0_OUTCOME)/4]=0x301;
    (void)neon_camera_session_poll(&s); CHECK_EQ(s.status.retired,0);
    mmio_recovery_done(&m,0); (void)neon_camera_session_poll(&s); CHECK(!s.status.claimed);
}
static void capability_and_claim_exclusion(void)
{
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m; mmio_init(&m);
    fx1_isp_backend_port_t p=mmio_port(&m); CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b); CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK(neon_isp_device_claim(&m)); CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_BUSY);
    CHECK_EQ(m.writes,0); CHECK(neon_isp_device_release(&m));
    m.reg[R(TUNE_CAPS)/4] &= ~M(TUNE_CAPS_FRAME_ID);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_UNSUPPORTED); CHECK_EQ(m.writes,0); CHECK(!s.status.claimed);
    /* RAW replay doesn't require INPUT_STREAM capability. */
    m.reg[R(TUNE_CAPS)/4] = FX1_ISP_TUNE_CAPS_RO_MASK & ~M(TUNE_CAPS_INPUT_STREAM);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);
    CHECK(!neon_isp_device_claim(&m));
    shutdown_session(&s,&m);
}
static void preparation_and_nonterminal_sources(void)
{
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m; mmio_init(&m);
    fx1_isp_backend_port_t p=mmio_port(&m); CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b); CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);
    /* Startup pointer recovery may take arbitrary time without another IRQ. */
    for (unsigned n=0;n<8;++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reset_requests,1); CHECK_EQ(m.reg[R(COMMON_FRAME_WIDTH)/4],0);
    mmio_recovery_done(&m,0); (void)neon_camera_session_poll(&s);
    for(unsigned n=0;n<4 && !m.reg[R(COMMON_FRAME_WIDTH)/4];++n)(void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reg[R(COMMON_FRAME_WIDTH)/4],64);
    m.reg[R(LSC_PROFILE_STATUS)/4]=M(LSC_PROFILE_STATUS_PREP_BUSY);
    unsigned writes=m.writes;
    for (unsigned n=0;n<8;++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.writes,writes); CHECK_EQ(m.reg[R(COMMON_FRAME_HEIGHT)/4],0);
    m.reg[R(LSC_PROFILE_STATUS)/4]=0;
    for (unsigned n=0;n<8;++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reg[R(COMMON_FRAME_HEIGHT)/4],48);
    m.reg[R(DMA_ERR)/4]=2u|4u|32u;
    m.reg[R(DMA_IRQ_STAT)/4]=FX1_IRQ_UNDERRUN|FX1_IRQ_OVERFLOW|FX1_IRQ_STREAM|FX1_IRQ_INPUT_DONE;
    m.reg[R(INPUT_STREAM_ERR)/4]=M(INPUT_STREAM_ERR_DROP);
    m.reg[R(INPUT_STREAM_DROP_COUNT)/4]=3;
    m.reg[R(COMMON_IRQ_STATUS)/4]=1; /* Frame IRQ alone is never OUTPUT. */
    CHECK_EQ(neon_camera_session_poll(&s),NEON_CAMERA_OK);
    CHECK_EQ(s.status.retired,0); CHECK_EQ(s.status.state,NEON_CAMERA_STARTING);
    CHECK_EQ(s.status.hardware.stream_drops,3); CHECK_EQ(s.status.hardware.stream_error,M(INPUT_STREAM_ERR_DROP));
    CHECK_EQ(m.reg[R(DMA_IRQ_STAT)/4],FX1_IRQ_UNDERRUN);
    /* Masked stats status still gets serviced without STATS_READY/any IRQ. */
    m.ready[2]=1; m.reg[R(TUNE_AF_STATUS)/4]=2;
    (void)neon_camera_session_poll(&s); CHECK_EQ(b.stats_discarded[2],1); CHECK_EQ(s.status.retired,0);
    shutdown_session(&s,&m);
}
static void seal_error_waits_for_check_completion(void)
{
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m; mmio_init(&m);
    fx1_isp_backend_port_t p=mmio_port(&m); CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b); CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING); mmio_recovery_done(&m,0);
    for (unsigned n=0;n<32 && b.phase!=FX1_PROFILE_SEAL;++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(b.phase,FX1_PROFILE_SEAL);
    m.reg[R(TUNE_STATUS)/4] |= M(TUNE_STATUS_CHECK_BUSY);
    m.reg[R(TUNE_ERROR)/4]=M(TUNE_ERROR_INVALID);
    (void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.state,NEON_CAMERA_STARTING); CHECK_EQ(s.status.last_error,NEON_CAMERA_OK);
    CHECK_EQ(m.reset_requests,1); /* Startup reset only. No tune rejection reset. */
    m.reg[R(TUNE_STATUS)/4] &= ~M(TUNE_STATUS_CHECK_BUSY);
    CHECK_EQ(neon_camera_session_poll(&s),NEON_CAMERA_HW_ERROR);
    CHECK_EQ(s.status.hardware.tune_error,M(TUNE_ERROR_INVALID)); CHECK_EQ(m.reset_requests,1);
    shutdown_session(&s,&m);
}
static void four_armed_batch_and_backpressure(void)
{
    neon_camera_session_t s = {0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s, &b, &m);
    CHECK_EQ(m.reg[R(ODMA_BUF_FREE)/4], 15);
    neon_isp_session_input_t batch[4];
    for (uint8_t i = 0; i < 4; ++i) batch[i] = (neon_isp_session_input_t){.slot=i,.tag=1000u+i};
    batch[0].capture_time_valid=true; batch[0].capture_timestamp=UINT32_MAX; batch[0].timebase=9;
    CHECK_EQ(neon_camera_session_submit_batch(&s,batch,4),NEON_CAMERA_UNSUPPORTED); CHECK_EQ(m.valid_writes,0);
    batch[0].timebase=NEON_ISP_TIMEBASE_CORE_COUNTER;
    CHECK_EQ(neon_camera_session_submit_batch(&s,batch,4),NEON_CAMERA_OK);
    CHECK_EQ(m.valid_writes,1);
    CHECK_EQ(m.reg[R(IDMA_BUF_VALID)/4], 15); CHECK_EQ(s.outstanding, 4);
    CHECK_EQ(s.status.retired, 0); CHECK_EQ(test_submit(&s, 9999), NEON_CAMERA_BUSY);
    m.reg[R(TUNE_NEXT_FRAME)/4] = UINT32_MAX-1u;
    mmio_admit(&m);
    for (uint8_t i = 0; i < 4; ++i) mmio_retire(&m, i, UINT32_MAX - 1u + i, 7);
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK_EQ(s.status.retired, 4); CHECK_EQ(s.outstanding, 0); CHECK_EQ(b.published, 15);
    CHECK_EQ(m.completed, 8); CHECK_EQ(m.ack_output, 1);
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_NO_DATA); CHECK_EQ(s.status.retired, 4);
    neon_camera_frame_t held[4];
    for (unsigned i = 0; i < 4; ++i) {
        CHECK_EQ(neon_camera_session_acquire(&s, &held[i]), NEON_CAMERA_OK);
        CHECK_EQ(held[i].identity.tag, 1000u + i);
        CHECK_EQ((held[i].identity.valid & NEON_ISP_ID_CAPTURE_TIME)!=0,i==0);
        if (i==0) { CHECK_EQ(held[i].identity.capture_timestamp,UINT32_MAX); CHECK_EQ(held[i].identity.timebase,NEON_ISP_TIMEBASE_CORE_COUNTER); }
    }
    /* Sources can queue while every output is consumer-held. Hardware waits
     * at output head; returning slot 1 does not grant slot 0. */
    for (unsigned i = 0; i < 4; ++i) CHECK_EQ(test_submit(&s, 2000u + i), NEON_CAMERA_OK);
    CHECK_EQ(s.outstanding, 4); CHECK_EQ(m.reg[R(ODMA_BUF_FREE)/4], 0);
    CHECK_EQ(neon_camera_session_return(&s, &held[1]), NEON_CAMERA_OK);
    CHECK_EQ(m.reg[R(ODMA_BUF_FREE)/4], 2); CHECK_EQ(m.reg[R(ODMA_BUF_DONE)/4], 13);
    CHECK_EQ(neon_camera_session_return(&s, &held[1]), NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_session_stop(&s), NEON_CAMERA_PENDING);
    (void)neon_camera_session_poll(&s); CHECK_EQ(m.reset_requests, 1); CHECK(s.status.claimed);
    for (unsigned i = 0; i < 4; ++i) {
        m.reg[R(COMMON_ABORT0_FRAME)/4 + 2u*i] = 2u + i;
        m.reg[R(COMMON_ABORT0_OUTCOME)/4 + 2u*i] = 0x301;
    }
    mmio_recovery_done(&m, 4); (void)neon_camera_session_poll(&s);
    CHECK(s.status.drained); CHECK(s.status.claimed); CHECK_EQ(s.outstanding, 0);
    CHECK_EQ(s.status.last_error,NEON_CAMERA_OK); CHECK_EQ(s.status.state,NEON_CAMERA_DRAINING);
    neon_camera_request_result_t result;
    for (unsigned i=0;i<4;++i) {
        CHECK_EQ(neon_camera_session_collect_request(&s,&result),NEON_CAMERA_OK);
        CHECK_EQ(result.result,NEON_CAMERA_CANCELLED); CHECK_EQ(result.serial,5u+i);
    }
    CHECK_EQ(s.status.retired, 4); CHECK_EQ(s.status.hardware.recovery_count, 4);
    neon_camera_frame_t returns[3]={held[0],held[2],held[3]};
    uint32_t writes=m.done_writes;
    CHECK_EQ(neon_camera_session_return_batch(&s,returns,3),NEON_CAMERA_OK);
    CHECK_EQ(m.done_writes,writes+1u);
    CHECK(!s.status.claimed); CHECK_EQ(m.detaches, 1);
}
static void native_raw10_input_domain(void)
{
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m; mmio_init(&m);
    fx1_isp_backend_port_t p=mmio_port(&m); CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b); c.stream.raw_depth=10;
    CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING); mmio_recovery_done(&m,0);
    for (unsigned i=0;i<24;++i) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reg[R(COMMON_INPUT_FORMAT)/4],1); CHECK_EQ(m.reg[R(IDMA_STRIDE)/4],128);
    shutdown_session(&s,&m);
}
static void geometry_and_direct_stream(void)
{
    neon_isp_session_config_t g = {.width=64, .height=48};
    uint32_t w=0,h=0;
    for (uint8_t cfa=0;cfa<4;++cfa) {
        g.bayer_pattern=cfa;
        g.source=NEON_ISP_SOURCE_DDR; g.input_policy=NEON_ISP_INPUT_PAD;
        CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_OK);
        CHECK_EQ(w,64); CHECK_EQ(h,48);
        g.source=NEON_ISP_SOURCE_STREAM;
        CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_OK);
        CHECK_EQ(w,64); CHECK_EQ(h,(cfa&2u)?46:48);
        g.input_policy=NEON_ISP_INPUT_CROP;
        CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_OK);
        CHECK_EQ(w,(cfa&1u)?62:64); CHECK_EQ(h,(cfa&2u)?46:48);
    }
    g.width=32; g.bayer_pattern=3;
    CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_INVALID);
    g.width=3842; g.height=2162;
    CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_OK);
    CHECK_EQ(w,3840); CHECK_EQ(h,2160);
    g.width=63;
    CHECK_EQ(neon_isp_active_geometry(&g,&w,&h),NEON_CAMERA_INVALID);
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m;
    mmio_init(&m); fx1_isp_backend_port_t p=mmio_port(&m);
    CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b);
    c.stream.source=NEON_ISP_SOURCE_STREAM; c.stream.stream_drop=true;
    c.stream.raw_stride=0;
    for(unsigned i=0;i<4;++i) c.stream.inputs[i]=(neon_isp_session_span_t){0};
    CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    m.reg[R(TUNE_CAPS)/4]&=~M(TUNE_CAPS_INPUT_STREAM);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_UNSUPPORTED);
    CHECK_EQ(m.writes,0);
    m.reg[R(TUNE_CAPS)/4]|=M(TUNE_CAPS_INPUT_STREAM);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);
    mmio_recovery_done(&m,0);
    for(unsigned n=0;n<24;++n) (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.reg[R(INPUT_SRC_CTRL)/4],3);
    CHECK(m.reg[R(DMA_CTRL)/4]&M(DMA_CTRL_IDMA_EN));
    CHECK_EQ(m.valid_writes,0);
    CHECK_EQ(m.prepared,8); /* Only output spans. */
    CHECK_EQ(test_submit(&s,1),NEON_CAMERA_UNSUPPORTED);
    /* Four frames can be admitted before the first output is observed. No RAW
     * request/serial exists. Stream tags and admission clocks can wrap to zero. */
    for(unsigned i=0;i<4;++i) mmio_admit(&m);
    for(uint8_t i=0;i<4;++i) {
        mmio_retire(&m,i,1u+i,7);
        m.reg[R(ODMA_BUF_TAG0)/4+i]=i;
        m.reg[R(ODMA_BUF_TS0)/4+i]=UINT32_MAX-i;
    }
    m.reg[R(INPUT_STREAM_ERR)/4]=M(INPUT_STREAM_ERR_SHORT_LINE);
    CHECK_EQ(neon_camera_session_poll(&s),NEON_CAMERA_OK);
    CHECK_EQ(s.status.retired,4); CHECK_EQ(s.outstanding,0);
    neon_camera_frame_t frames[4];
    for(unsigned i=0;i<4;++i) {
        CHECK_EQ(neon_camera_session_acquire(&s,&frames[i]),NEON_CAMERA_OK);
        CHECK(!frames[i].replay);
        CHECK_EQ(frames[i].input_slot,NEON_ISP_NO_INPUT_SLOT);
        CHECK_EQ(frames[i].request_serial,0);
        CHECK(frames[i].identity.valid&NEON_ISP_ID_ADMISSION_TIME);
        CHECK(!(frames[i].identity.valid&NEON_ISP_ID_CAPTURE_TIME));
        CHECK_EQ(frames[i].identity.tag,i);
        CHECK_EQ(frames[i].identity.admission_timestamp,UINT32_MAX-i);
        CHECK_EQ(frames[i].identity.admission_timebase,NEON_ISP_TIMEBASE_ISP_FRAME_COUNTER);
        CHECK_EQ(frames[i].identity.stream_errors,M(INPUT_STREAM_ERR_SHORT_LINE));
    }
    CHECK_EQ(neon_camera_session_return(&s,&frames[1]),NEON_CAMERA_OK);
    CHECK(m.reg[R(ODMA_BUF_DONE)/4]&1u);
    CHECK_EQ(neon_camera_session_return(&s,&frames[0]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s,&frames[2]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s,&frames[3]),NEON_CAMERA_OK);
    neon_camera_request_result_t result;
    CHECK_EQ(neon_camera_session_collect_request(&s,&result),NEON_CAMERA_NO_DATA);
    CHECK_EQ(m.valid_writes,0);
    shutdown_session(&s,&m);
    /* No PAD dependency for unshifted RGGB. Shifted PAD must be advertised. */
    s=(neon_camera_session_t){0}; mmio_init(&m);
    CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
    m.reg[R(TUNE_CAPS)/4]&=~M(TUNE_CAPS_INPUT_PAD);
    c=configuration(&b); c.stream.bayer_pattern=3; c.stream.input_policy=NEON_ISP_INPUT_CROP;
    CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);
    mmio_recovery_done(&m,0);
    for(unsigned i=0;i<8;++i) (void)neon_camera_session_poll(&s);
    CHECK(m.reg[R(COMMON_INPUT_FORMAT)/4]&M(COMMON_INPUT_FORMAT_CROP));
    /* Explicit formatter readback fixture, not a pixel model. */
    m.reg[R(RESIZER_OUT_W)/4]=62; m.reg[R(RESIZER_OUT_H)/4]=46;
    for(unsigned i=0;i<5;++i) (void)neon_camera_session_poll(&s);
    CHECK(b.outputs_armed);
    shutdown_session(&s,&m);
}
static void statistics_capture_not_discarded(void)
{
    static neon_isp_stats_sample_t sample;
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s,&b,&m); b.config.stats_capture_mask=3;
    m.ready[0]=m.ready[1]=1;
    m.reg[R(TUNE_AEC_STATUS)/4]=2; m.reg[R(AWB_RESULT_STATUS)/4]=1;
    m.reg[R(AEC_STATUS)/4]=m.reg[R(AWB_STATUS)/4]=1;
    m.reg[R(COMMON_IRQ_STATUS)/4]=4;
    (void)neon_camera_session_poll(&s);
    CHECK_EQ(m.releases[0],0); CHECK_EQ(m.releases[1],0);
    CHECK_EQ(b.stats_discarded[0],0); CHECK_EQ(b.stats_discarded[1],0);
    /* This fixture has no valid geometry/payload. It must still release the
     * acquired bank and return INVALID rather than silently invent a result. */
    CHECK_EQ(fx1_isp_backend_ops()->read_stats(&b,0,&sample),NEON_CAMERA_INVALID);
    CHECK_EQ(m.releases[0],1); CHECK(!sample.data.aec.identity.valid);
    CHECK_EQ(fx1_isp_backend_ops()->read_stats(&b,1,&sample),NEON_CAMERA_INVALID);
    CHECK_EQ(m.releases[1],1); CHECK(!sample.data.awb.identity.valid);
    CHECK_EQ(fx1_isp_backend_ops()->read_stats(&b,0,&sample),NEON_CAMERA_NO_DATA);
    shutdown_session(&s,&m);
}
static void unexpected_empty_recovery_quarantines(void)
{
    neon_camera_session_t s={0}; fx1_isp_backend_t b; isp_mmio_t m;
    setup(&s,&b,&m);
    ++m.reg[R(COMMON_RECOVERY_SEQUENCE)/4]; mmio_recovery_done(&m,0);
    CHECK_EQ(neon_camera_session_poll(&s),NEON_CAMERA_HW_ERROR);
    CHECK_EQ(s.status.state,NEON_CAMERA_FAULTED); CHECK(s.status.claimed);
    CHECK_EQ(test_submit(&s,1),NEON_CAMERA_BUSY);
    shutdown_session(&s,&m);
}
static void native_iq_tables_and_readback(void)
{
    scalar=(fx1_isp_profile_t)FX1_ISP_PROFILE_INITIALIZER;
    scalar.iq.lsc.enabled=1;scalar.iq.lsc.nx=scalar.iq.lsc.ny=2;scalar.iq.lsc.strength_q16=65536;
    for(unsigned i=0;i<16;++i) scalar.iq.lsc.gain_q18[i]=0x40000u+i;
    scalar.iq.gamma.enabled=1;
    for(unsigned i=0;i<256;++i) scalar.iq.gamma.curve[i]=(uint16_t)(i*16u);
    scalar.iq.noise.enabled=1;scalar.iq.noise.mode=2;
    for(unsigned i=0;i<17;++i) scalar.iq.noise.variance_curve[i]=(uint16_t)(100u+i);
    scalar.iq.bpc.enabled=scalar.iq.bpc.factory_enabled=1;scalar.iq.bpc.factory_count=1;
    scalar.iq.bpc.points[0].x=2;scalar.iq.bpc.points[0].y=3;
    scalar.iq.gtm.enabled=scalar.iq.gtm.manual=1;
    for(unsigned i=0;i<65;++i) scalar.iq.gtm.ratio_q8[i]=(uint16_t)(256u+i);
    scalar.iq.ee.enabled=1;scalar.iq.ee.alpha_q15=16384;
    for(unsigned i=0;i<64;++i) scalar.iq.ee.luma_q15[i]=scalar.iq.ee.activity_q15[i]=32768;
    for(unsigned i=0;i<32;++i) scalar.iq.ee.contrast_pos_q15[i]=scalar.iq.ee.contrast_neg_q15[i]=32768;
    neon_camera_session_t s={0};fx1_isp_backend_t b;isp_mmio_t m;setup(&s,&b,&m);
    CHECK_EQ(m.lsc_count,16);CHECK_EQ(m.gamma[0][255],4080);CHECK_EQ(m.nr[0][16],116);
    CHECK_EQ(m.bpc[0][0],2u|(3u<<16));CHECK_EQ(m.gtm[0][64],320);
    CHECK_EQ(m.ee[0][3][31],32768);CHECK_EQ(b.bank_resident[0],0);CHECK(b.bank_resident_valid[0]);
    /* Live bank 0 -> bank 1 must not select the as-yet invalid resident 1.
     * The old scalar loader wrote SEL before LOAD_BEGIN/VALIDATE and tripped
     * PROFILE_SEL_REJECT here, although stopped baseline resident 0 worked. */
    mmio_admit(&m);(void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_APPLIED);
    CHECK_EQ(m.reg[R(LSC_PROFILE_SEL)/4],0);
    CHECK(!(m.reg[R(LSC_PROFILE_STATUS)/4]&2u));
    neon_isp_session_transaction_t replacement={{&scalar,sizeof(scalar),8},NEON_ISP_APPLY_NEXT,0};
    CHECK_EQ(neon_camera_session_apply(&s,&replacement,2),NEON_CAMERA_PENDING);
    for(unsigned i=0;i<40 && s.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED;++i) {
        (void)neon_camera_session_poll(&s);
        CHECK_EQ(m.reg[R(LSC_ERROR)/4],0);
    }
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_ARMED);
    CHECK_EQ(m.reg[R(LSC_PROFILE_SEL)/4],1);
    CHECK(m.reg[R(LSC_PROFILE_STATUS)/4]&2u);
    CHECK_EQ(b.bank_resident[1],1);CHECK(b.bank_resident_valid[1]);
    mmio_admit(&m);(void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_APPLIED);
    CHECK_EQ(s.status.profile_id,8);
    shutdown_session(&s,&m);
    /* Same payload with a failed readback must never reach SEAL/APPLY. */
    s=(neon_camera_session_t){0};mmio_init(&m);m.corrupt_table_read=true;
    fx1_isp_backend_port_t port=mmio_port(&m);CHECK_EQ(fx1_isp_backend_init(&b,&port),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b);CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);mmio_recovery_done(&m,0);
    for(unsigned i=0;i<40;++i) (void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.state,NEON_CAMERA_FAULTED);CHECK(!(m.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING)));
    CHECK(!b.outputs_armed);shutdown_session(&s,&m);
    scalar.iq.cnf.enabled=1;CHECK(!fx1_isp_profile_valid(&c.baseline));
    scalar=(fx1_isp_profile_t)FX1_ISP_PROFILE_INITIALIZER;
}
/* Real backend FSM, with CSR ownership represented by the host fixture. */
static void recycle_bank_and_apply_progress(void)
{
    neon_camera_session_t s={0};fx1_isp_backend_t b;isp_mmio_t m;
    setup(&s,&b,&m);
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_ARMED);
    mmio_admit(&m);(void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_APPLIED);
    CHECK_EQ(s.status.profile_id,7);CHECK_EQ(s.status.profile_applied_frame,1);
    uint64_t serial=s.status.profile_serial;
    /* Four replacements recycle both sealed banks. No probe UNSEAL. */
    for(unsigned n=0;n<4;++n) {
        neon_isp_session_transaction_t t={{&scalar,sizeof(scalar),8+n},NEON_ISP_APPLY_NEXT,0};
        unsigned bank=(m.reg[R(TUNE_STATUS)/4]&1u)^1u;
        unsigned unseals=m.unseals[bank];
        bool sealed=(m.reg[R(TUNE_STATUS)/4]&(bank?M(TUNE_STATUS_BANK1_VALID):M(TUNE_STATUS_BANK0_VALID)))!=0;
        CHECK_EQ(neon_camera_session_apply(&s,&t,2+n),NEON_CAMERA_PENDING);
        CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_PREPARING);
        CHECK(s.status.profile_serial>serial);serial=s.status.profile_serial;
        CHECK_EQ(s.status.profile_id,8+n);
        for(unsigned k=0;k<16 && s.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED;++k)
            (void)neon_camera_session_poll(&s);
        CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_ARMED);
        CHECK_EQ(m.unseals[bank],unseals+(sealed?1u:0u));
        CHECK(s.pending_payload_live);CHECK(s.status.profile_pending);
        mmio_admit(&m);(void)neon_camera_session_poll(&s);
        CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_APPLIED);
        CHECK_EQ(s.status.profile_applied_frame,2+n);CHECK_EQ(s.status.profile_id,8+n);
    }
    CHECK_EQ(m.unseals[0],2);CHECK_EQ(m.unseals[1],1);
    shutdown_session(&s,&m);
}
static void recycle_protection_and_failed_unseal(void)
{
    /* Both target banks; recheck pins arriving after queue acceptance, without
     * relying on BUSY alone. Failure must retain software resident ownership. */
    const uint32_t blocks[]={M(TUNE_STATUS_PENDING),M(TUNE_STATUS_CHECK_BUSY),
        M(TUNE_STATUS_BANK0_PENDING),M(TUNE_STATUS_BANK0_REFERENCED),
        M(TUNE_STATUS_BANK0_BUSY)};
    for(unsigned bank=0;bank<2;++bank) {
        isp_mmio_t m;mmio_init(&m);fx1_isp_backend_t b;
        fx1_isp_backend_port_t p=mmio_port(&m);CHECK_EQ(fx1_isp_backend_init(&b,&p),NEON_CAMERA_OK);
        b.config=configuration(&b).stream;b.capabilities=m.reg[R(TUNE_CAPS)/4];
        neon_isp_session_transaction_t t={{&scalar,sizeof(scalar),99},NEON_ISP_APPLY_NEXT,0};
        uint32_t base=M(TUNE_STATUS_ACTIVE_VALID)|(bank^1u);
        uint32_t valid=bank?M(TUNE_STATUS_BANK1_VALID):M(TUNE_STATUS_BANK0_VALID);
        uint32_t busy=bank?M(TUNE_STATUS_BANK1_BUSY):M(TUNE_STATUS_BANK0_BUSY);
        for(unsigned k=0;k<sizeof(blocks)/sizeof(blocks[0]);++k) {
            uint32_t block=blocks[k];
            if(bank && k>=2) block<<=1;
            m.reg[R(TUNE_STATUS)/4]=base|block;
            CHECK_EQ(fx1_isp_profile_queue(&b,&t),NEON_CAMERA_BUSY);
            CHECK_EQ(m.writes,0);
        }
        m.reg[R(TUNE_STATUS)/4]=base|valid|busy;
        CHECK_EQ(fx1_isp_profile_queue(&b,&t),NEON_CAMERA_PENDING);
        b.bank_resident[bank]=2;b.bank_resident_valid[bank]=true;
        b.bank_resident[bank^1u]=0;b.bank_resident_valid[bank^1u]=true;
        neon_isp_session_observation_t o={0};
        uint32_t refs=bank?M(TUNE_STATUS_BANK1_REFERENCED):M(TUNE_STATUS_BANK0_REFERENCED);
        m.reg[R(TUNE_STATUS)/4]|=refs;
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_BUSY);CHECK_EQ(m.writes,0);
        m.reg[R(TUNE_STATUS)/4]=M(TUNE_STATUS_ACTIVE_VALID)|bank|valid|busy;
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_BUSY);CHECK_EQ(m.writes,0);
        m.reg[R(TUNE_STATUS)/4]=base|valid|busy;m.reject_unseal=true;
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_PENDING);
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_HW_ERROR);
        CHECK(b.bank_resident_valid[bank]);CHECK_EQ(b.bank_resident[bank],2);CHECK_EQ(m.inits[bank],0);
        /* Even without an error bit, unchanged sealed readback is not proof. */
        m.reg[R(TUNE_ERROR)/4]=0;m.reject_unseal=false;m.ignore_unseal=true;b.phase=FX1_PROFILE_LOAD;
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_PENDING);
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_HW_ERROR);
        CHECK(b.bank_resident_valid[bank]);CHECK_EQ(m.inits[bank],0);
        m.ignore_unseal=false;b.phase=FX1_PROFILE_LOAD;
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_PENDING);
        /* Keep the pin while CHECK_BUSY prevents interpreting completion. */
        m.reg[R(TUNE_STATUS)/4]|=M(TUNE_STATUS_CHECK_BUSY);
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_PENDING);CHECK(b.bank_resident_valid[bank]);
        m.reg[R(TUNE_STATUS)/4]&=~M(TUNE_STATUS_CHECK_BUSY);
        CHECK_EQ(fx1_isp_profile_progress(&b,&o),NEON_CAMERA_PENDING);
        CHECK(!b.bank_resident_valid[bank]);CHECK_EQ(m.inits[bank],1);
        CHECK(b.bank_resident_valid[bank^1u]);CHECK_EQ(b.resident,1);
    }
}
static void exact_target_passed_during_preparation(void)
{
    neon_camera_session_t s={0};fx1_isp_backend_t b;isp_mmio_t m;
    setup(&s,&b,&m);mmio_admit(&m);(void)neon_camera_session_poll(&s);
    neon_isp_session_transaction_t t={{&scalar,sizeof(scalar),8},NEON_ISP_APPLY_EXACT,2};
    CHECK_EQ(neon_camera_session_apply(&s,&t,2),NEON_CAMERA_PENDING);
    CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_PREPARING);
    /* STREAM may admit an old-profile SOF while SDK prepares; EXACT must not
     * silently become NEXT once its requested target has passed. */
    mmio_admit(&m);CHECK_EQ(m.reg[R(TUNE_ACTIVE_ID)/4],7);
    for(unsigned k=0;k<8 && s.status.last_error==NEON_CAMERA_OK;++k)
        (void)neon_camera_session_poll(&s);
    CHECK_EQ(s.status.last_error,NEON_CAMERA_HW_ERROR);
    CHECK(!(m.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING)));
    CHECK(s.pending_payload_live);CHECK(s.status.profile_pending);CHECK(s.status.claimed);
    CHECK_EQ(neon_camera_session_timeout(&s),NEON_CAMERA_TIMEOUT);
    CHECK(s.pending_payload_live);CHECK(s.status.claimed);
    shutdown_session(&s,&m);
    CHECK(!s.pending_payload_live);CHECK_EQ(s.status.profile_progress,NEON_CAMERA_PROFILE_DRAINED);
}
static void package_stride_constraints(void)
{
    static fx1_isp_profile_t profile=FX1_ISP_PROFILE_INITIALIZER;
    neon_isp_session_config_t c={.width=64,.height=48,.raw_stride=128,.y_stride=64,.uv_stride=64};
    profile.iq.input.stride_bytes=128;
    profile.iq.output.y_stride_bytes=profile.iq.output.uv_stride_bytes=64;
    CHECK(fx1_isp_iq_geometry(&profile,&c));
    c.raw_stride=144;CHECK(!fx1_isp_iq_geometry(&profile,&c));c.raw_stride=128;
    c.y_stride=80;CHECK(!fx1_isp_iq_geometry(&profile,&c));c.y_stride=64;
    c.uv_stride=80;CHECK(!fx1_isp_iq_geometry(&profile,&c));c.uv_stride=64;
    c.source=NEON_ISP_SOURCE_STREAM;c.raw_stride=0;
    CHECK(fx1_isp_iq_geometry(&profile,&c));
    profile.iq.input.stride_bytes=144;CHECK(!fx1_isp_iq_geometry(&profile,&c));
    profile.iq.input.stride_bytes=0;CHECK(fx1_isp_iq_geometry(&profile,&c));
}
static void lsc_restart_recovery(void)
{
    static fx1_isp_profile_t profile=FX1_ISP_PROFILE_INITIALIZER;
    neon_camera_session_t session={0};fx1_isp_backend_t b;isp_mmio_t m;mmio_init(&m);
    fx1_isp_backend_port_t port=mmio_port(&m);
    CHECK_EQ(fx1_isp_backend_init(&b,&port),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b);c.baseline.data=&profile;
    profile.iq.lsc.enabled=1;profile.iq.lsc.nx=17;profile.iq.lsc.strength_q16=65536;
    for(unsigned i=0;i<17u*13u*4u;++i)profile.iq.lsc.gain_q18[i]=262144;
    for(unsigned run=0;run<2u;++run) {
        profile.iq.lsc.ny=run?13u:9u;
        if(run) {
            CHECK_EQ(m.reg[R(LSC_MESH_NODES)/4],17u|(9u<<8));
            m.reg[R(LSC_PROFILE_SEL)/4]=1;m.reg[R(LSC_PROFILE_STATUS)/4]=0;
            m.reg[R(TUNE_MODE)/4]=1;m.reg[R(LSC_CTRL)/4]=1;
            m.reg[R(LSC_LOAD_STATUS)/4]=M(LSC_LOAD_STATUS_LOAD_BUSY)|(1u<<18);
            m.reg[R(LSC_ERROR)/4]=M(LSC_ERROR_PROFILE_SEL_REJECT);
            m.reg[R(TUNE_ERROR)/4]=M(TUNE_ERROR_INVALID);m.reg[R(DMA_ERR)/4]=8;
            m.reg[R(EE_STATUS)/4]=M(EE_STATUS_ERROR);
            m.reg[R(TUNE_ACTIVE_ID)/4]=0x220;m.reg[R(CH1_ODMA_FRAME_COUNT)/4]=0x24ef;
            m.lsc_restart_mode=true;m.mesh_prepare_reads=32;m.hold_lsc_abort=true;
        }
        CHECK_EQ(neon_camera_session_init(&session,&c),NEON_CAMERA_OK);m.owner=&session;
        CHECK_EQ(neon_camera_session_start(&session),NEON_CAMERA_PENDING);mmio_recovery_done(&m,0);
        if(run) {
            (void)neon_camera_session_poll(&session);CHECK_EQ(m.lsc_aborts,1);
            for(unsigned n=0;n<4u;++n)(void)neon_camera_session_poll(&session);
            CHECK_EQ(m.lsc_clears,0);CHECK_EQ(b.phase,FX1_SETUP_RECOVERY);
            CHECK(!b.faulted);m.hold_lsc_abort=false;m.reg[R(LSC_LOAD_STATUS)/4]=0;
        }
        unsigned prep_waits=0;
        for(unsigned n=0;n<512u && !(m.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));++n) {
            (void)neon_camera_session_poll(&session);CHECK(!b.faulted);
            if(m.reg[R(LSC_PROFILE_STATUS)/4]&M(LSC_PROFILE_STATUS_PREP_BUSY)) {
                ++prep_waits;CHECK_EQ(m.reg[R(TUNE_MODE)/4],0);
                CHECK_EQ(m.reg[R(COMMON_CTRL)/4]&M(COMMON_CTRL_ISP_EN),0);
            }
        }
        CHECK(m.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));
        CHECK_EQ(m.reg[R(LSC_MESH_NODES)/4],17u|((run?13u:9u)<<8));
        CHECK_EQ(m.reg[R(LSC_ERROR)/4],0);CHECK_EQ(m.reg[R(TUNE_ERROR)/4],0);
        CHECK_EQ(m.reg[R(DMA_ERR)/4],0);CHECK_EQ(m.reg[R(EE_STATUS)/4]&M(EE_STATUS_ERROR),0);
        CHECK(m.reg[R(LSC_PROFILE_STATUS)/4]&(1u<<m.reg[R(LSC_PROFILE_SEL)/4]));
        if(run){CHECK(prep_waits>0);CHECK_EQ(m.lsc_clears,1);}
        mmio_admit(&m);CHECK_EQ(neon_camera_session_poll(&session),NEON_CAMERA_OK);
        CHECK_EQ(m.reg[R(TUNE_ACTIVE_ID)/4],7);shutdown_session(&session,&m);
    }
}
static void lsc_restart_unclearable_error(void)
{
    neon_camera_session_t s={0};fx1_isp_backend_t b;isp_mmio_t m;mmio_init(&m);
    fx1_isp_backend_port_t port=mmio_port(&m);CHECK_EQ(fx1_isp_backend_init(&b,&port),NEON_CAMERA_OK);
    neon_camera_session_config_t c=configuration(&b);
    m.lsc_restart_mode=true;m.fail_lsc_clear=true;m.reg[R(LSC_ERROR)/4]=2;
    CHECK_EQ(neon_camera_session_init(&s,&c),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING);mmio_recovery_done(&m,0);
    for(unsigned n=0;n<8u && !b.faulted;++n)(void)neon_camera_session_poll(&s);
    CHECK(b.faulted);CHECK_EQ(m.reg[R(LSC_ERROR)/4],2);
    CHECK_EQ(b.phase,FX1_SETUP_RECOVERY);CHECK_EQ(m.reg[R(TUNE_MODE)/4],0);
    CHECK_EQ(m.reg[R(COMMON_FRAME_WIDTH)/4],0);CHECK_EQ(m.inits[0],0);
    m.fail_lsc_clear=false;shutdown_session(&s,&m);
}
static void ch2_only_rgb_slots_and_vp_direct_ingress(void)
{
    static fx1_isp_profile_t p = FX1_ISP_PROFILE_INITIALIZER;
    neon_camera_session_t s = {0}; fx1_isp_backend_t b; isp_mmio_t m;
    mmio_init(&m);
    /* Emulate VP_FX1_V3.0 caps (bits 0..21 only; no TUNE_CAPS_INPUT_STREAM). */
    m.reg[R(TUNE_CAPS)/4] = 0x003FFFFFu;
    m.reg[R(CH2_GEOMETRY_STATUS)/4] = M(CH2_GEOMETRY_STATUS_VALID);
    m.reg[R(CH2_RESIZER_OUT_W)/4] = 640u; m.reg[R(CH2_RESIZER_OUT_H)/4] = 640u;
    fx1_isp_backend_port_t port = mmio_port(&m);
    CHECK_EQ(fx1_isp_backend_init(&b, &port), NEON_CAMERA_OK);
    b.vp_direct_ingress = true;
    neon_camera_session_config_t c = {
        .device = &b, .backend = fx1_isp_backend_ops(),
        .baseline = {&p, sizeof(p), 7},
        .stream = {.width = 1920, .height = 1080, .dma_alignment = 16,
                   .raw_depth = 10, .bayer_pattern = 0,
                   .source = NEON_ISP_SOURCE_STREAM, .input_policy = NEON_ISP_INPUT_PAD,
                   .stream_drop = true, .output_rgb888_640x640 = true}};
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_OK);
    m.owner = &s;
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    mmio_recovery_done(&m, 0);
    for (unsigned n = 0; n < 256 && !b.outputs_armed; ++n) (void)neon_camera_session_poll(&s);
    CHECK(b.outputs_armed); CHECK(b.ch2_only); CHECK(b.ch2_rgb); CHECK(!b.ch1_only);
    CHECK_EQ(m.reg[R(OUTPUT_ENABLE)/4], 4u);
    CHECK_EQ(m.reg[R(DMA_CTRL)/4], (63u << 8) | M(DMA_CTRL_ODMA_EN));
    CHECK_EQ(m.reg[R(ODMA_BUF_FREE)/4], 0u);
    CHECK_EQ(m.reg[R(CH1_ODMA_BUF_FREE)/4], 0u);
    CHECK_EQ(m.reg[R(CH2_ODMA_BUF_FREE)/4], 15u);
    CHECK_EQ(m.reg[R(CH2_ODMA_Y_STRIDE)/4], FX1_ISP_CH2_RGB_STRIDE);
    const uint32_t expected[4] = {0x81000000u, 0x8112C000u, 0x81258000u, 0x81384000u};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK_EQ(m.reg[(R(CH2_ODMA_Y_ADDR_L0) + 16u * i)/4], expected[i]);
        CHECK_EQ(m.reg[(R(CH2_ODMA_Y_ADDR_H0) + 16u * i)/4], 0u);
    }
    mmio_admit(&m); CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK(s.status.hardware.ingress_ready);

    /* Simulate 3 frames completing in CH2 slots 0..2 with frame IDs 10..12. */
    m.reg[R(CH2_ODMA_BUF_FREE)/4] = 8u; /* slot 3 still free, slots 0..2 done */
    m.reg[R(CH2_ODMA_BUF_DONE)/4] = 7u;
    for (unsigned i = 0; i < 3; ++i) {
        m.reg[(R(TUNE_CH2_BUF0_FRAME) + 4u * i)/4] = 10u + i;
        m.reg[(R(TUNE_CH2_BUF0_PROFILE) + 4u * i)/4] = 7u;
    }
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK_EQ(s.status.ready, 3u);

    /* Acquire newest frame (ID=12, slot 2): stale slots 0..1 unlocked, slot 2 locked. */
    neon_camera_frame_t frame = {0};
    CHECK_EQ(neon_camera_session_acquire_latest_rgb(&s, &frame), NEON_CAMERA_OK);
    CHECK_EQ(frame.slot, 2u);
    CHECK_EQ(frame.identity.ingress_frame, 12u);
    CHECK(frame.rgb.valid); CHECK_EQ(frame.rgb.address, 0x81258000u);
    CHECK_EQ(m.reg[R(CH2_ODMA_BUF_DONE)/4], 4u); /* only slot 2 held */
    CHECK_EQ(m.reg[R(CH2_ODMA_BUF_FREE)/4], 0xBu); /* slots 0,1,3 free; slot 2 locked */

    /* Unlock slot 2 after preprocess. */
    CHECK_EQ(neon_camera_session_return(&s, &frame), NEON_CAMERA_OK);
    CHECK_EQ(m.reg[R(CH2_ODMA_BUF_DONE)/4], 0u);
    CHECK_EQ(m.reg[R(CH2_ODMA_BUF_FREE)/4], 0xFu);
    shutdown_session(&s, &m);
}
int main(void)
{
    RUN(ch2_only_rgb_slots_and_vp_direct_ingress);
    RUN(lsc_restart_recovery);
    RUN(lsc_restart_unclearable_error);
    RUN(package_stride_constraints);
    RUN(exact_target_passed_during_preparation);
    RUN(recycle_bank_and_apply_progress);
    RUN(recycle_protection_and_failed_unseal);
    RUN(native_iq_tables_and_readback);
    RUN(unexpected_empty_recovery_quarantines);
    RUN(statistics_capture_not_discarded);
    RUN(geometry_and_direct_stream);
    RUN(native_raw10_input_domain); RUN(four_armed_batch_and_backpressure); RUN(irq_w1c_and_set_wins); RUN(profile_rotation_and_leases);
    RUN(fault_preserves_done_and_stable_records); RUN(stats_discard_and_timeout); RUN(capability_and_claim_exclusion); RUN(preparation_and_nonterminal_sources); RUN(seal_error_waits_for_check_completion);
    return TEST_REPORT();
}
