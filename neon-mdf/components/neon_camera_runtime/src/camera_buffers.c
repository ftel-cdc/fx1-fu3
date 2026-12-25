#include "camera_internal.h"
neon_camera_result_t neon_camera_session_submit_batch(neon_camera_session_t *s, const neon_isp_session_input_t *inputs, size_t count)
{
    if (s && s->config.stream.source == NEON_ISP_SOURCE_STREAM) return NEON_CAMERA_UNSUPPORTED;

    if (!s || !inputs || !count || count > NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_INVALID;
    if ((s->status.state != NEON_CAMERA_RUNNING && s->status.state != NEON_CAMERA_STARTING) || s->stop_requested)
        return NEON_CAMERA_BUSY;
    if (UINT64_MAX - s->next_request < count) return NEON_CAMERA_INVALID;
    neon_isp_session_request_t staged[NEON_ISP_SESSION_SLOTS];
    unsigned records[NEON_ISP_SESSION_SLOTS], free_count = 0;
    for (unsigned n = 0; n < NEON_CAMERA_REQUESTS && free_count < count; ++n)
        if (!s->requests[n].active && !s->requests[n].complete) records[free_count++] = n;
    if (free_count < count) return NEON_CAMERA_BUSY;
    for (size_t n = 0; n < count; ++n) {
        if (inputs[n].slot >= NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_INVALID;
        if (inputs[n].capture_time_valid && inputs[n].timebase != NEON_ISP_TIMEBASE_CORE_COUNTER) return NEON_CAMERA_UNSUPPORTED;
        if (inputs[n].slot != (s->cursor + n) % NEON_ISP_SESSION_SLOTS || s->input_owned[inputs[n].slot]) return NEON_CAMERA_BUSY;
        staged[n] = (neon_isp_session_request_t){.serial = s->next_request + n + 1u, .input = inputs[n]};
    }
    neon_camera_result_t r = s->config.backend->submit(s->config.device, staged, count);
    bool uncertain = r == NEON_CAMERA_HW_ERROR || r == NEON_CAMERA_TIMEOUT;
    if (r != NEON_CAMERA_OK && r != NEON_CAMERA_PENDING && !uncertain) return r;
    /* Commit acceptance for the whole bounded batch. An uncertain device error
     * pins every potentially transferred buffer until retirement/recovery. */
    for (size_t n = 0; n < count; ++n) {
        s->requests[records[n]].request = staged[n]; s->requests[records[n]].active = true;
        s->input_owned[inputs[n].slot] = true; ++s->outstanding; ++s->next_request;
        ++s->status.submitted;
    }
    s->cursor = (uint8_t)((s->cursor + count) % NEON_ISP_SESSION_SLOTS);
    return uncertain ? camera_fail(s,r) : NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_submit(neon_camera_session_t *s, const neon_isp_session_input_t *input)
{ return neon_camera_session_submit_batch(s, input, 1); }
neon_camera_result_t neon_camera_session_collect_request(neon_camera_session_t *s, neon_camera_request_result_t *out)
{
    if (!s || !out) return NEON_CAMERA_INVALID;
    unsigned oldest = NEON_CAMERA_REQUESTS;
    for (unsigned i = 0; i < NEON_CAMERA_REQUESTS; ++i) if (s->requests[i].complete &&
        (oldest == NEON_CAMERA_REQUESTS || s->requests[i].result.serial < s->requests[oldest].result.serial)) oldest = i;
    if (oldest == NEON_CAMERA_REQUESTS) return NEON_CAMERA_NO_DATA;
    *out = s->requests[oldest].result; s->requests[oldest].complete = false;
    (void)camera_finish_stop(s);
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_acquire(neon_camera_session_t *s, neon_camera_frame_t *out)
{
    if (!s || !out) return NEON_CAMERA_INVALID;
    unsigned oldest = NEON_ISP_SESSION_SLOTS;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i)
        if (s->buffers[i] == NEON_CAMERA_BUFFER_READY &&
            (oldest == NEON_ISP_SESSION_SLOTS || s->frames[i].lease < s->frames[oldest].lease)) oldest = i;
    if (oldest != NEON_ISP_SESSION_SLOTS) {
        s->buffers[oldest] = NEON_CAMERA_BUFFER_CONSUMER;
        --s->status.ready; ++s->status.consumer_held;
        *out = s->frames[oldest];
        return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_NO_DATA;
}
neon_camera_result_t neon_camera_session_recycle_stale_rgb(neon_camera_session_t *s)
{
    if (!s || !s->config.backend || !s->config.backend->release_outputs)
        return NEON_CAMERA_INVALID;

    unsigned ready_count = 0;
    unsigned newest = NEON_ISP_SESSION_SLOTS;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) {
        if (s->buffers[i] != NEON_CAMERA_BUFFER_READY || !s->frames[i].rgb.valid) continue;
        const uint32_t required_identity = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE;
        if ((s->frames[i].identity.valid & required_identity) != required_identity)
            return NEON_CAMERA_HW_ERROR;
        ++ready_count;
        if (newest == NEON_ISP_SESSION_SLOTS ||
            (int32_t)(s->frames[i].identity.ingress_frame -
                      s->frames[newest].identity.ingress_frame) > 0)
            newest = i;
    }
    if (ready_count < 2u || newest == NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_NO_DATA;

    uint32_t stale = 0;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i)
        if (i != newest && s->buffers[i] == NEON_CAMERA_BUFFER_READY && s->frames[i].rgb.valid)
            stale |= 1u << i;
    if (!stale) return NEON_CAMERA_NO_DATA;

    neon_camera_result_t r = s->config.backend->release_outputs(s->config.device, stale);
    if (r != NEON_CAMERA_OK) return r;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) if (stale & (1u << i)) {
        s->buffers[i] = s->status.claimed && !s->stop_requested &&
            s->status.state != NEON_CAMERA_FAULTED ?
            NEON_CAMERA_BUFFER_ARMED : NEON_CAMERA_BUFFER_FREE;
        --s->status.ready;
    }
    (void)camera_finish_stop(s);
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_acquire_latest_rgb(neon_camera_session_t *s, neon_camera_frame_t *out)
{
    if (!s || !out) return NEON_CAMERA_INVALID;
    unsigned newest = NEON_ISP_SESSION_SLOTS;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) {
        if (s->buffers[i] != NEON_CAMERA_BUFFER_READY || !s->frames[i].rgb.valid) continue;
        /* A completed RGB buffer without its hardware-published ingress frame
         * identity cannot safely participate in latest-frame selection. */
        const uint32_t required_identity = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE;
        if ((s->frames[i].identity.valid & required_identity) != required_identity)
            return NEON_CAMERA_HW_ERROR;
        if (newest == NEON_ISP_SESSION_SLOTS ||
            (int32_t)(s->frames[i].identity.ingress_frame -
                      s->frames[newest].identity.ingress_frame) > 0)
            newest = i;
    }
    if (newest == NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_NO_DATA;

    uint32_t stale = 0;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i)
        if (i != newest && s->buffers[i] == NEON_CAMERA_BUFFER_READY && s->frames[i].rgb.valid)
            stale |= 1u << i;
    if (stale) {
        neon_camera_result_t r = s->config.backend->release_outputs(s->config.device, stale);
        if (r != NEON_CAMERA_OK) return r;
        for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) if (stale & (1u << i)) {
            s->buffers[i] = s->status.claimed && !s->stop_requested && s->status.state != NEON_CAMERA_FAULTED ?
                NEON_CAMERA_BUFFER_ARMED : NEON_CAMERA_BUFFER_FREE;
            --s->status.ready;
        }
    }
    s->buffers[newest] = NEON_CAMERA_BUFFER_CONSUMER;
    --s->status.ready; ++s->status.consumer_held;
    *out = s->frames[newest];
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_return_batch(neon_camera_session_t *s, const neon_camera_frame_t *frames, size_t count)
{
    if (!s || !frames || !count || count > NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_INVALID;
    uint32_t slots = 0;
    for (size_t i = 0; i < count; ++i) {
        const neon_camera_frame_t *f = &frames[i];
        if (f->slot >= NEON_ISP_SESSION_SLOTS || (slots & (1u << f->slot))) return NEON_CAMERA_INVALID;
        if (f->generation != s->status.generation || s->buffers[f->slot] != NEON_CAMERA_BUFFER_CONSUMER ||
            f->lease != s->frames[f->slot].lease) return NEON_CAMERA_STALE;
        slots |= 1u << f->slot;
    }
    neon_camera_result_t r = s->config.backend->release_outputs(s->config.device, slots);
    if (r != NEON_CAMERA_OK) return r;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) if (slots & (1u << i)) {
        s->buffers[i] = s->status.claimed && !s->stop_requested && s->status.state != NEON_CAMERA_FAULTED ?
            NEON_CAMERA_BUFFER_ARMED : NEON_CAMERA_BUFFER_FREE;
        --s->status.consumer_held;
    }
    (void)camera_finish_stop(s);
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_return(neon_camera_session_t *s, const neon_camera_frame_t *f)
{ return neon_camera_session_return_batch(s, f, 1); }
