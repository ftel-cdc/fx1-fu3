/* Session policy tests with an explicit fake backend, not an MAS register oracle. */
#include "neon_camera_runtime.h"
#include "isp/neon_isp_claim.h"
#include "test_common.h"

static neon_camera_result_t test_submit(neon_camera_session_t *s, uint32_t tag)
{
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(s, &result) == NEON_CAMERA_OK) {}
    neon_isp_session_input_t input = {.slot = s->cursor, .tag = tag};
    return neon_camera_session_submit(s, &input);
}

typedef struct {
    neon_isp_session_observation_t observation;
    neon_camera_result_t begin_result, submit_result, release_result, apply_result;
    unsigned polls, releases, submits, applies, stops;
    uint32_t last_released_slots, released_slots_union;
    uint8_t slot;
    uint32_t tag;
    uint64_t serial;
} fake_t;
static const uint32_t profile = 123;
static neon_camera_result_t claim(void *d, const void *owner)
{ (void)d; return neon_isp_device_claim(owner) ? NEON_CAMERA_OK : NEON_CAMERA_BUSY; }
static void release(void *d, const void *owner)
{ ++((fake_t *)d)->releases; CHECK(neon_isp_device_release(owner)); }
static neon_camera_result_t begin(void *d, const neon_isp_session_config_t *c, const neon_isp_session_profile_t *p)
{ (void)c; (void)p; return ((fake_t *)d)->begin_result; }
static neon_camera_result_t poll(void *d, neon_isp_session_observation_t *o)
{
    fake_t *f = d; ++f->polls;
    if (!f->observation.flags) return NEON_CAMERA_NO_DATA;
    *o = f->observation; f->observation = (neon_isp_session_observation_t){0}; return NEON_CAMERA_OK;
}
static neon_camera_result_t submit(void *d, const neon_isp_session_request_t *request, size_t count)
{ CHECK_EQ(count,1); fake_t *f = d; ++f->submits; f->slot = request->input.slot; f->tag = request->input.tag; f->serial = request->serial; return f->submit_result; }
static neon_camera_result_t release_outputs(void *d, uint32_t slot)
{
    fake_t *f = d;
    f->last_released_slots = slot;
    f->released_slots_union |= slot;
    return f->release_result;
}
static neon_camera_result_t apply(void *d, const neon_isp_session_transaction_t *t)
{ fake_t *f = d; (void)t; ++f->applies; return f->apply_result; }
static neon_camera_result_t stop(void *d)
{ ++((fake_t *)d)->stops; return NEON_CAMERA_PENDING; }
static const neon_isp_session_backend_t backend = {
    .abi = NEON_ISP_SESSION_ABI, .capabilities = NEON_ISP_SESSION_REQUIRED_CAPS,
    .claim = claim, .release = release, .begin = begin, .poll = poll,
    .submit = submit, .release_outputs = release_outputs, .apply = apply, .stop = stop
};
static neon_camera_session_config_t config(fake_t *f)
{
    neon_camera_session_config_t c = {.device = f, .backend = &backend,
        .baseline = {&profile, sizeof(profile), 7},
        .stream = {.width = 64, .height = 48, .raw_depth = 12, .dma_alignment = 16,
            .raw_stride = 128, .y_stride = 64, .uv_stride = 64}};
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t base = 0x100000u + i * 0x10000u;
        c.stream.inputs[i] = (neon_isp_session_span_t){base, 6144};
        c.stream.outputs[i] = (neon_isp_session_buffer_t){{base + 0x2000u, 3072}, {base + 0x4000u, 1536}};
    }
    return c;
}
static void setup(neon_camera_session_t *s, fake_t *f)
{
    neon_camera_session_config_t c = config(f);
    CHECK_EQ(neon_camera_session_init(s, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(s), NEON_CAMERA_PENDING);
}
static void activate(neon_camera_session_t *s, fake_t *f, uint32_t id, uint32_t frame)
{
    f->observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_APPLIED,
        .applied_id = id, .applied_frame = frame};
    CHECK_EQ(neon_camera_session_poll(s), NEON_CAMERA_OK);
}
static void complete(neon_camera_session_t *s, fake_t *f, uint32_t frame, uint32_t id)
{
    f->observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_OUTPUT,
        .output_count = 1, .outputs = {{.slot = f->slot, .input_slot = f->slot, .request_serial = f->serial, .identity = {.valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE,
            .ingress_frame = frame, .profile_id = id, .tag = f->tag}}}};
    CHECK_EQ(neon_camera_session_poll(s), NEON_CAMERA_OK);
}
static void drain(neon_camera_session_t *s, fake_t *f, neon_camera_result_t expected)
{
    CHECK_EQ(neon_camera_session_stop(s), NEON_CAMERA_PENDING);
    f->observation.flags = NEON_ISP_OBS_DRAINED;
    CHECK_EQ(neon_camera_session_poll(s), expected);
}
static void validation(void)
{
    fake_t f = {0}; neon_camera_session_config_t c = config(&f), bad;
    neon_isp_session_backend_t b = backend;
    CHECK_EQ(neon_camera_session_validate(&c), NEON_CAMERA_OK);
    bad = c; bad.stream.width = 63; CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    bad = c; bad.stream.raw_stride = UINT32_MAX; CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    bad = c; bad.stream.outputs[3].uv.address = c.stream.inputs[0].address;
    CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    bad = c; bad.stream.inputs[2].address = 0xfffffff0u;
    CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    bad = c; bad.stream.outputs[1].y.bytes = 1;
    CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    bad = c; bad.stream.raw_depth = 10; CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_OK);
    bad.stream.raw_depth = 8; CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_UNSUPPORTED);
    b.capabilities = 0; bad = c; bad.backend = &b;
    CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_UNSUPPORTED);
    b = backend; b.poll = NULL;
    CHECK_EQ(neon_camera_session_validate(&bad), NEON_CAMERA_INVALID);
    CHECK_EQ(neon_camera_target_validate(NEON_ISP_APPLY_EXACT, 0, UINT32_MAX, true), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_target_validate(NEON_ISP_APPLY_EXACT, 0x80000000u, 0, true), NEON_CAMERA_INVALID);
    CHECK_EQ(neon_camera_target_validate(NEON_ISP_APPLY_EXACT, UINT32_MAX, 0, true), NEON_CAMERA_INVALID);
    CHECK_EQ(neon_camera_target_validate(NEON_ISP_APPLY_EXACT, 2, 1, false), NEON_CAMERA_INVALID);
    CHECK_EQ(neon_camera_target_validate(NEON_ISP_APPLY_EXACT, 1, 1, false), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_timestamp_span(UINT32_MAX - 1u, 2), 4);
}
static void claim_and_baseline(void)
{
    neon_camera_session_t s = {0}, other = {0}; fake_t f = {0}, g = {0};
    neon_camera_session_config_t c = config(&g);
    setup(&s, &f);
    CHECK_EQ(s.status.state, NEON_CAMERA_STARTING);
    CHECK_EQ(neon_camera_session_init(&other, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&other), NEON_CAMERA_BUSY);
    CHECK(!neon_isp_device_claim(&other));
    CHECK(!neon_isp_device_release(&other));
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_BUSY);
    /* Ingress must be allowed before baseline activation: baseline needs SOF. */
    CHECK_EQ(test_submit(&s, 77), NEON_CAMERA_OK);
    CHECK_EQ(test_submit(&s, 88), NEON_CAMERA_OK);
    activate(&s, &f, 7, 0xffffffffu);
    CHECK_EQ(s.status.state, NEON_CAMERA_RUNNING);
    drain(&s, &f, NEON_CAMERA_OK);
    CHECK_EQ(f.releases, 1);
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(&s, &result) == NEON_CAMERA_OK) {}
    CHECK_EQ(s.status.retired, 0); /* Aborted/discarded work is never successful output. */
    CHECK_EQ(neon_camera_session_start(&other), NEON_CAMERA_PENDING);
    drain(&other, &g, NEON_CAMERA_OK);
}
static void leases_and_history(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0};
    neon_camera_frame_t held[4], out, old;
    setup(&s, &f); activate(&s, &f, 7, 0);
    for (uint32_t n = 0; n < 4; ++n) {
        CHECK_EQ(test_submit(&s, 100u + n), NEON_CAMERA_OK);
        CHECK_EQ(f.slot, n);
        complete(&s, &f, n, 7);
        CHECK_EQ(neon_camera_session_acquire(&s, &held[n]), NEON_CAMERA_OK);
        CHECK_EQ(held[n].identity.ingress_frame, n); /* 0 is valid at wrap. */
        CHECK(held[n].observed_applied_valid);
        CHECK_EQ(held[n].observed_applied_frame,0);
        CHECK_EQ(held[n].effective.valid, 0);
    }
    CHECK_EQ(neon_camera_session_history(&s, s.status.generation, 1, &out), NEON_CAMERA_OK);
    CHECK_EQ(out.lease, held[1].lease);
    old = held[0];
    CHECK_EQ(neon_camera_session_return(&s, &held[0]), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s, &held[0]), NEON_CAMERA_STALE);
    for (unsigned i = 1; i < 4; ++i) CHECK_EQ(neon_camera_session_return(&s, &held[i]), NEON_CAMERA_OK);
    neon_isp_session_transaction_t switch_profile={{&profile,sizeof(profile),3},NEON_ISP_APPLY_NEXT,0};
    CHECK_EQ(neon_camera_session_apply(&s,&switch_profile,4),NEON_CAMERA_PENDING);
    activate(&s,&f,3,4);
    /* Many rotations exercise wrapped slots and stale leases. */
    for (uint32_t n = 4; n < 24; ++n) {
        CHECK_EQ(test_submit(&s, n + 100u), NEON_CAMERA_OK);
        complete(&s, &f, n, 3); /* Output is attributed to its observed profile epoch. */
        CHECK_EQ(neon_camera_session_acquire(&s, &out), NEON_CAMERA_OK);
        CHECK_EQ(out.identity.profile_id, 3);
        CHECK_EQ(neon_camera_session_return(&s, &out), NEON_CAMERA_OK);
    }
    CHECK_EQ(test_submit(&s, 123), NEON_CAMERA_OK);
    complete(&s, &f, 24, 3);
    CHECK_EQ(neon_camera_session_acquire(&s, &out), NEON_CAMERA_OK);
    drain(&s, &f, NEON_CAMERA_PENDING);
    CHECK_EQ(f.releases, 0); /* Drained hardware does not revoke consumer leases. */
    CHECK_EQ(neon_camera_session_return(&s, &out), NEON_CAMERA_OK);
    CHECK_EQ(f.releases, 1);
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(&s, &result) == NEON_CAMERA_OK) {}
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    CHECK_EQ(neon_camera_session_return(&s, &old), NEON_CAMERA_STALE);
    drain(&s, &f, NEON_CAMERA_OK);
}
static void pending_and_timeout(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0}; neon_camera_frame_t out;
    neon_isp_session_transaction_t t = {.profile = {&profile, sizeof(profile), 11},
        .mode = NEON_ISP_APPLY_EXACT, .target_frame = 0};
    setup(&s, &f); activate(&s, &f, 7, UINT32_MAX);
    CHECK_EQ(neon_camera_session_apply(&s, &t, UINT32_MAX), NEON_CAMERA_PENDING);
    CHECK_EQ(neon_camera_session_apply(&s, &t, UINT32_MAX), NEON_CAMERA_BUSY);
    CHECK_EQ(f.applies, 1);
    activate(&s, &f, 11, 0);
    CHECK(!s.status.profile_pending);
    CHECK_EQ(test_submit(&s, 4), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_timeout(&s), NEON_CAMERA_TIMEOUT);
    CHECK_EQ(s.status.state, NEON_CAMERA_FAULTED);
    CHECK(s.input_owned[f.slot]);
    CHECK_EQ(neon_camera_session_acquire(&s, &out), NEON_CAMERA_NO_DATA);
    CHECK_EQ(test_submit(&s, 5), NEON_CAMERA_BUSY);
    CHECK_EQ(f.releases, 0);
    drain(&s, &f, NEON_CAMERA_OK);
    CHECK_EQ(f.releases, 1);
    CHECK_EQ(s.status.last_error, NEON_CAMERA_TIMEOUT);
}
static void unsupported_and_bad_identity(void)
{
    neon_camera_session_t s = {0}; fake_t f = {.begin_result = NEON_CAMERA_UNSUPPORTED};
    neon_camera_session_config_t c = config(&f);
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_UNSUPPORTED);
    CHECK(!s.status.claimed); CHECK_EQ(s.status.state, NEON_CAMERA_CONFIGURED);
    f.begin_result = NEON_CAMERA_OK;
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(&s, &result) == NEON_CAMERA_OK) {}
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    activate(&s, &f, 7, 1);
    CHECK_EQ(test_submit(&s, 5), NEON_CAMERA_OK);
    f.observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_OUTPUT,
        .output_count = 1, .outputs = {{.slot = f.slot, .input_slot = f.slot, .request_serial = f.serial, .identity = {.valid = NEON_ISP_ID_PROFILE, .tag = 5}}},
        .hardware = {.valid = NEON_ISP_DIAG_DMA, .dma_error = 0x21}};
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_HW_ERROR);
    CHECK_EQ(s.status.hardware.dma_error, 0x21);
    CHECK_EQ(s.status.retired, 0);
    CHECK(s.status.claimed);
    drain(&s, &f, NEON_CAMERA_OK);
}
static void ready_stop_and_failed_return(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0}; neon_camera_frame_t out;
    setup(&s, &f); activate(&s, &f, 7, 1);
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_NO_DATA);
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_NO_DATA);
    CHECK_EQ(s.status.retired, 0); /* Wakeups cannot manufacture completions. */
    CHECK_EQ(test_submit(&s, 8), NEON_CAMERA_OK);
    complete(&s, &f, 1, 7);
    drain(&s, &f, NEON_CAMERA_PENDING);
    CHECK_EQ(s.status.ready, 1);
    CHECK_EQ(neon_camera_session_acquire(&s, &out), NEON_CAMERA_OK);
    f.release_result = NEON_CAMERA_BUSY;
    CHECK_EQ(neon_camera_session_return(&s, &out), NEON_CAMERA_BUSY);
    CHECK_EQ(s.status.consumer_held, 1);
    CHECK_EQ(f.releases, 0);
    f.release_result = NEON_CAMERA_OK;
    CHECK_EQ(neon_camera_session_return(&s, &out), NEON_CAMERA_OK);
    CHECK_EQ(f.releases, 1);
}
static void missed_exact_and_failed_begin(void)
{
    neon_camera_session_t s = {0}; fake_t f = {.begin_result = NEON_CAMERA_HW_ERROR};
    neon_camera_session_config_t c = config(&f);
    neon_isp_session_transaction_t t = {.profile = {&profile, sizeof(profile), 8},
        .mode = NEON_ISP_APPLY_EXACT, .target_frame = 3};
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_HW_ERROR);
    CHECK(s.status.claimed); CHECK_EQ(f.releases, 0);
    drain(&s, &f, NEON_CAMERA_OK);
    f.begin_result = NEON_CAMERA_OK;
    neon_camera_request_result_t result;
    while (neon_camera_session_collect_request(&s, &result) == NEON_CAMERA_OK) {}
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    activate(&s, &f, 7, 1);
    CHECK_EQ(neon_camera_session_apply(&s, &t, 2), NEON_CAMERA_PENDING);
    f.observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_APPLIED,
        .applied_id = 8, .applied_frame = 4};
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_HW_ERROR);
    CHECK(s.status.profile_pending); /* Never report a late EXACT as on target. */
    drain(&s, &f, NEON_CAMERA_OK);
}
static void ready_fifo_across_slot_wrap(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0}; neon_camera_frame_t a, b;
    setup(&s, &f); activate(&s, &f, 7, 0);
    for (uint32_t n = 0; n < 3; ++n) {
        CHECK_EQ(test_submit(&s, n), NEON_CAMERA_OK);
        complete(&s, &f, n, 7);
        CHECK_EQ(neon_camera_session_acquire(&s, &a), NEON_CAMERA_OK);
        CHECK_EQ(neon_camera_session_return(&s, &a), NEON_CAMERA_OK);
    }
    CHECK_EQ(test_submit(&s, 3), NEON_CAMERA_OK);
    CHECK_EQ(f.slot, 3); complete(&s, &f, 3, 7);
    CHECK_EQ(test_submit(&s, 4), NEON_CAMERA_OK);
    CHECK_EQ(f.slot, 0); complete(&s, &f, 4, 7);
    CHECK_EQ(neon_camera_session_acquire(&s, &a), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_acquire(&s, &b), NEON_CAMERA_OK);
    CHECK_EQ(a.identity.tag, 3); CHECK_EQ(b.identity.tag, 4);
    CHECK_EQ(neon_camera_session_return(&s, &a), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s, &b), NEON_CAMERA_OK);
    drain(&s, &f, NEON_CAMERA_OK);
}
static void batch_fault_and_invalid_apply_preserve_retirement(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0}; neon_camera_frame_t output;
    setup(&s, &f); activate(&s, &f, 7, 1);
    CHECK_EQ(test_submit(&s, 99), NEON_CAMERA_OK);
    neon_isp_session_transaction_t t = {{&profile,sizeof(profile),8},NEON_ISP_APPLY_EXACT,2};
    CHECK_EQ(neon_camera_session_apply(&s, &t, 2), NEON_CAMERA_PENDING);
    f.observation = (neon_isp_session_observation_t){
        .flags = NEON_ISP_OBS_FAULT | NEON_ISP_OBS_APPLIED | NEON_ISP_OBS_OUTPUT,
        .applied_id = 8, .applied_frame = 3, .output_count = 1, .outputs = {{.slot = f.slot, .input_slot = f.slot, .request_serial = f.serial, .identity = {.valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE, .ingress_frame = 1, .profile_id = 7, .tag = 99}}},
        .hardware = {.valid = NEON_ISP_DIAG_RECOVERY | NEON_ISP_DIAG_DMA,
            .dma_error = 8, .recovery_sequence = UINT32_MAX, .recovery_count = 1,
            .recovery_records = {{2,1}}}};
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_HW_ERROR);
    CHECK_EQ(s.status.state, NEON_CAMERA_FAULTED); CHECK_EQ(s.status.retired, 1);
    CHECK(s.status.profile_pending); /* Invalid EXACT cannot hide preserved output. */
    CHECK_EQ(neon_camera_session_acquire(&s, &output), NEON_CAMERA_OK);
    CHECK(output.recovery_sequence_valid); CHECK_EQ(output.recovery_sequence, UINT32_MAX);
    CHECK_EQ(s.status.hardware.recovery_records[0].ingress_frame, 2);
    drain(&s, &f, NEON_CAMERA_PENDING); CHECK(s.status.claimed);
    CHECK_EQ(neon_camera_session_return(&s, &output), NEON_CAMERA_OK); CHECK(!s.status.claimed);
}
static void request_outcomes_backpressure_and_payload_timeout(void)
{
    neon_camera_session_t s={0}; fake_t f={0}; setup(&s,&f);
    CHECK(s.pending_payload_live); CHECK_EQ(s.profiles.slots[s.pending_payload.slot].refs,1);
    activate(&s,&f,7,1); CHECK(!s.pending_payload_live);
    for (uint32_t i=0;i<NEON_CAMERA_REQUESTS;++i) {
        neon_isp_session_input_t input={.slot=s.cursor,.tag=i};
        CHECK_EQ(neon_camera_session_submit(&s,&input),NEON_CAMERA_OK);
        complete(&s,&f,i+1u,7);
        neon_camera_frame_t out; CHECK_EQ(neon_camera_session_acquire(&s,&out),NEON_CAMERA_OK);
        CHECK_EQ(out.request_serial,i+1u); CHECK_EQ(out.input_slot,input.slot);
        CHECK_EQ(neon_camera_session_return(&s,&out),NEON_CAMERA_OK);
    }
    neon_isp_session_input_t input={.slot=s.cursor,.tag=100};
    CHECK_EQ(neon_camera_session_submit(&s,&input),NEON_CAMERA_BUSY);
    neon_camera_request_result_t outcome;
    CHECK_EQ(neon_camera_session_collect_request(&s,&outcome),NEON_CAMERA_OK);
    CHECK_EQ(outcome.serial,1); CHECK_EQ(outcome.result,NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_submit(&s,&input),NEON_CAMERA_OK);
    uint32_t payload=789;
    neon_isp_session_transaction_t transaction={{&payload,sizeof(payload),8},NEON_ISP_APPLY_NEXT,0};
    CHECK_EQ(neon_camera_session_apply(&s,&transaction,9),NEON_CAMERA_PENDING);
    payload=999; CHECK_EQ(*(const uint32_t *)s.pending.profile.data,789);
    CHECK_EQ(neon_camera_session_timeout(&s),NEON_CAMERA_TIMEOUT); CHECK(s.pending_payload_live);
    CHECK_EQ(s.profiles.slots[s.pending_payload.slot].refs,1);
    drain(&s,&f,NEON_CAMERA_OK); CHECK(!s.pending_payload_live); CHECK(!s.status.claimed);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_BUSY); /* outcomes still borrowed */
    for (uint32_t i=2;i<=NEON_CAMERA_REQUESTS+1u;++i) {
        CHECK_EQ(neon_camera_session_collect_request(&s,&outcome),NEON_CAMERA_OK);
        CHECK_EQ(outcome.serial,i); CHECK_EQ(outcome.result,i<=NEON_CAMERA_REQUESTS?NEON_CAMERA_OK:NEON_CAMERA_TIMEOUT);
    }
    CHECK_EQ(neon_camera_session_collect_request(&s,&outcome),NEON_CAMERA_NO_DATA);
    CHECK_EQ(neon_camera_session_start(&s),NEON_CAMERA_PENDING); drain(&s,&f,NEON_CAMERA_OK);
}
static void profile_history_survives_reuse_and_repeated_id(void)
{
    neon_camera_session_t s={0}; fake_t f={0}; setup(&s,&f); activate(&s,&f,7,1);
    CHECK_EQ(test_submit(&s,1),NEON_CAMERA_OK); complete(&s,&f,1,7);
    neon_camera_frame_t old,current; CHECK_EQ(neon_camera_session_acquire(&s,&old),NEON_CAMERA_OK);
    uint32_t payload=456;
    neon_isp_session_transaction_t t={{&payload,sizeof(payload),7},NEON_ISP_APPLY_NEXT,0};
    CHECK_EQ(neon_camera_session_apply(&s,&t,2),NEON_CAMERA_PENDING); activate(&s,&f,7,2);
    CHECK_EQ(test_submit(&s,2),NEON_CAMERA_OK); complete(&s,&f,2,7);
    CHECK_EQ(neon_camera_session_acquire(&s,&current),NEON_CAMERA_OK);
    CHECK(old.profile_serial!=current.profile_serial);
    CHECK_EQ(old.observed_applied_frame,1); CHECK_EQ(current.observed_applied_frame,2);
    neon_camera_frame_t metadata;
    CHECK_EQ(neon_camera_session_history(&s,s.status.generation,1,&metadata),NEON_CAMERA_OK);
    CHECK_EQ(metadata.profile_serial,old.profile_serial);
    neon_camera_frame_t returns[2]={current,old};
    CHECK_EQ(neon_camera_session_return_batch(&s,returns,2),NEON_CAMERA_OK);
    for (uint32_t i=3;i<16;++i) {
        CHECK_EQ(test_submit(&s,i),NEON_CAMERA_OK); complete(&s,&f,i,7);
        CHECK_EQ(neon_camera_session_acquire(&s,&current),NEON_CAMERA_OK);
        CHECK_EQ(neon_camera_session_return(&s,&current),NEON_CAMERA_OK);
    }
    CHECK_EQ(neon_camera_session_history(&s,s.status.generation,1,&metadata),NEON_CAMERA_NO_DATA);
    CHECK_EQ(neon_camera_session_history(&s,s.status.generation,15,&metadata),NEON_CAMERA_OK);
    CHECK_EQ(metadata.profile_serial,current.profile_serial);
    CHECK_EQ(NEON_CAMERA_PROFILE_SLOTS,2);drain(&s,&f,NEON_CAMERA_OK);
}
static void acquire_latest_rgb_selects_newest_and_releases_stale(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0};
    neon_camera_session_config_t c = config(&f);
    c.stream.width = 1920; c.stream.height = 1080; c.stream.raw_depth = 10;
    c.stream.source = NEON_ISP_SOURCE_STREAM; c.stream.input_policy = NEON_ISP_INPUT_PAD;
    c.stream.raw_stride = 0; c.stream.y_stride = 0; c.stream.uv_stride = 0;
    c.stream.output_rgb888_640x640 = true;
    memset(c.stream.inputs, 0, sizeof(c.stream.inputs));
    memset(c.stream.outputs, 0, sizeof(c.stream.outputs));
    CHECK_EQ(neon_camera_session_validate(&c), NEON_CAMERA_OK);
    c.stream.outputs[0].y.bytes = 16;
    CHECK_EQ(neon_camera_session_validate(&c), NEON_CAMERA_INVALID);
    c.stream.outputs[0].y.bytes = 0;
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    activate(&s, &f, 7, 0xFFFFFFFDu);

    /* Publish 3 RGB frames across uint32 wraparound: 0xFFFFFFFE, 0xFFFFFFFF, 0x00000001. */
    const uint32_t frames[3] = {0xFFFFFFFEu, 0xFFFFFFFFu, 0x00000001u};
    const uint32_t addrs[3] = {0x81000000u, 0x8112C000u, 0x81258000u};
    f.observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_OUTPUT, .output_count = 3};
    for (unsigned i = 0; i < 3; ++i) {
        f.observation.outputs[i].slot = (uint8_t)i;
        f.observation.outputs[i].input_slot = NEON_ISP_NO_INPUT_SLOT;
        f.observation.outputs[i].identity = (neon_isp_frame_identity_t){
            .valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE,
            .ingress_frame = frames[i], .profile_id = 7};
        f.observation.outputs[i].rgb = (neon_isp_rgb_output_t){
            .valid = true, .address = addrs[i], .bytes = 0x0012C000u,
            .width = 640, .height = 640, .stride = 1920, .format = NEON_ISP_RGB_FORMAT_RGB888};
    }
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK_EQ(s.status.ready, 3);

    neon_camera_frame_t latest = {0};
    CHECK_EQ(neon_camera_session_acquire_latest_rgb(&s, &latest), NEON_CAMERA_OK);
    CHECK_EQ(latest.slot, 2);
    CHECK_EQ(latest.identity.ingress_frame, 0x00000001u);
    CHECK(latest.rgb.valid); CHECK_EQ(latest.rgb.address, 0x81258000u);
    CHECK_EQ(f.last_released_slots, 3u); /* slots 0 and 1 released immediately */
    CHECK_EQ(s.status.ready, 0); CHECK_EQ(s.status.consumer_held, 1);
    CHECK_EQ(neon_camera_session_acquire_latest_rgb(&s, &latest), NEON_CAMERA_NO_DATA);

    CHECK_EQ(neon_camera_session_return(&s, &latest), NEON_CAMERA_OK);
    CHECK_EQ(f.last_released_slots, 4u); /* slot 2 released after consumer finishes */
    CHECK_EQ(s.status.consumer_held, 0);
    drain(&s, &f, NEON_CAMERA_OK);
}
static void recycle_stale_rgb_preserves_newest_and_consumer_across_wrap(void)
{
    neon_camera_session_t s = {0}; fake_t f = {0};
    neon_camera_session_config_t c = config(&f);
    c.stream.width = 1920; c.stream.height = 1080; c.stream.raw_depth = 10;
    c.stream.source = NEON_ISP_SOURCE_STREAM; c.stream.input_policy = NEON_ISP_INPUT_PAD;
    c.stream.raw_stride = 0; c.stream.y_stride = 0; c.stream.uv_stride = 0;
    c.stream.output_rgb888_640x640 = true;
    memset(c.stream.inputs, 0, sizeof(c.stream.inputs));
    memset(c.stream.outputs, 0, sizeof(c.stream.outputs));
    CHECK_EQ(neon_camera_session_init(&s, &c), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_start(&s), NEON_CAMERA_PENDING);
    activate(&s, &f, 7, 0xFFFFFFFDu);

    const uint32_t addrs[4] = {0x81000000u, 0x8112C000u, 0x81258000u, 0x81384000u};
    f.observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_OUTPUT, .output_count = 2};
    for (unsigned i = 0; i < 2; ++i) {
        f.observation.outputs[i].slot = (uint8_t)i;
        f.observation.outputs[i].input_slot = NEON_ISP_NO_INPUT_SLOT;
        f.observation.outputs[i].identity = (neon_isp_frame_identity_t){
            .valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE,
            .ingress_frame = 0xFFFFFFFEu + i, .profile_id = 7};
        f.observation.outputs[i].rgb = (neon_isp_rgb_output_t){
            .valid = true, .address = addrs[i], .bytes = 0x0012C000u,
            .width = 640, .height = 640, .stride = 1920,
            .format = NEON_ISP_RGB_FORMAT_RGB888};
    }
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);

    neon_camera_frame_t consumer = {0}, newest = {0};
    CHECK_EQ(neon_camera_session_acquire_latest_rgb(&s, &consumer), NEON_CAMERA_OK);
    CHECK_EQ(consumer.slot, 1);
    CHECK_EQ(s.buffers[consumer.slot], NEON_CAMERA_BUFFER_CONSUMER);
    CHECK_EQ(f.last_released_slots, 1u);

    f.observation = (neon_isp_session_observation_t){.flags = NEON_ISP_OBS_OUTPUT, .output_count = 2};
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned slot = i + 2u;
        f.observation.outputs[i].slot = (uint8_t)slot;
        f.observation.outputs[i].input_slot = NEON_ISP_NO_INPUT_SLOT;
        f.observation.outputs[i].identity = (neon_isp_frame_identity_t){
            .valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE,
            .ingress_frame = i, .profile_id = 7};
        f.observation.outputs[i].rgb = (neon_isp_rgb_output_t){
            .valid = true, .address = addrs[slot], .bytes = 0x0012C000u,
            .width = 640, .height = 640, .stride = 1920,
            .format = NEON_ISP_RGB_FORMAT_RGB888};
    }
    CHECK_EQ(neon_camera_session_poll(&s), NEON_CAMERA_OK);
    CHECK_EQ(s.status.ready, 2);
    CHECK_EQ(neon_camera_session_recycle_stale_rgb(&s), NEON_CAMERA_OK);
    CHECK_EQ(f.last_released_slots, 1u << 2);
    CHECK_EQ(s.status.ready, 1);
    CHECK_EQ(s.status.consumer_held, 1);
    CHECK_EQ(s.buffers[1], NEON_CAMERA_BUFFER_CONSUMER);
    CHECK_EQ(s.buffers[2], NEON_CAMERA_BUFFER_ARMED);
    CHECK_EQ(s.buffers[3], NEON_CAMERA_BUFFER_READY);

    CHECK_EQ(neon_camera_session_acquire_latest_rgb(&s, &newest), NEON_CAMERA_OK);
    CHECK_EQ(newest.slot, 3);
    CHECK_EQ(newest.identity.ingress_frame, 1);
    CHECK_EQ(neon_camera_session_return(&s, &consumer), NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_session_return(&s, &newest), NEON_CAMERA_OK);
    CHECK_EQ(s.status.consumer_held, 0);
    drain(&s, &f, NEON_CAMERA_OK);
}
int main(void)
{
    RUN(acquire_latest_rgb_selects_newest_and_releases_stale);
    RUN(recycle_stale_rgb_preserves_newest_and_consumer_across_wrap);
    RUN(profile_history_survives_reuse_and_repeated_id); RUN(request_outcomes_backpressure_and_payload_timeout); RUN(validation); RUN(claim_and_baseline); RUN(leases_and_history);
    RUN(pending_and_timeout); RUN(unsupported_and_bad_identity);
    RUN(ready_stop_and_failed_return); RUN(missed_exact_and_failed_begin);
    RUN(ready_fifo_across_slot_wrap); RUN(batch_fault_and_invalid_apply_preserve_retirement);
    return TEST_REPORT();
}
