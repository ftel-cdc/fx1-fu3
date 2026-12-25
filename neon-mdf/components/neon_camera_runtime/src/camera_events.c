#include "camera_internal.h"
neon_camera_result_t camera_observe(neon_camera_session_t *s, const neon_isp_session_observation_t *o)
{
    neon_camera_result_t result = (o->flags & NEON_ISP_OBS_FAULT) ? NEON_CAMERA_HW_ERROR : NEON_CAMERA_OK;
    if (o->flags & NEON_ISP_OBS_APPLY_ARMED) {
        if (!s->status.profile_pending) return NEON_CAMERA_HW_ERROR;
        s->status.profile_progress = NEON_CAMERA_PROFILE_ARMED;
    }
    if (o->flags & NEON_ISP_OBS_APPLIED) {
        if (!s->status.profile_pending || o->applied_id != s->pending.profile.id ||
            (s->pending.mode == NEON_ISP_APPLY_EXACT && o->applied_frame != s->pending.target_frame))
            result = NEON_CAMERA_HW_ERROR;
        else {
            if (s->active_payload_live) {
                s->previous_payload = s->active_payload; s->previous_payload_live = true;
            }
            s->active_payload = s->pending_payload; s->active_payload_live = true;
            s->pending_payload_live = false; /* backend borrow becomes active history pin */
            unsigned slot = s->active_payload.slot;
            s->profiles.slots[slot].applied = true; s->profiles.slots[slot].generation = s->status.generation;
            s->profiles.slots[slot].applied_frame = o->applied_frame;
            s->profiles.slots[slot].association_anchor = o->applied_frame;
            s->profiles.slots[slot].target = s->pending.target_frame;
            s->profiles.slots[slot].exact = s->pending.mode == NEON_ISP_APPLY_EXACT;
            s->pending.profile.data = NULL;
            s->status.profile_pending = false;
            s->status.profile_progress = NEON_CAMERA_PROFILE_APPLIED;
            s->status.profile_applied_frame = o->applied_frame;
            if (s->status.state == NEON_CAMERA_STARTING) s->status.state = NEON_CAMERA_RUNNING;
        }
        /* Applied frame belongs to this transaction, never to a guessed sensor latency. */
    }
    if (o->output_count > NEON_ISP_SESSION_SLOTS ||
        (!!(o->flags & NEON_ISP_OBS_OUTPUT) != !!o->output_count)) return NEON_CAMERA_HW_ERROR;
    bool stream = s->config.stream.source == NEON_ISP_SOURCE_STREAM;
    for (unsigned n = 0; n < o->output_count; ++n) {
        uint8_t slot = o->outputs[n].slot, input_slot = o->outputs[n].input_slot;
        const neon_isp_frame_identity_t *id = &o->outputs[n].identity;
        const neon_isp_rgb_output_t *rgb = &o->outputs[n].rgb;
        const uint32_t required = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE;
        if (slot >= NEON_ISP_SESSION_SLOTS || (!stream && input_slot >= NEON_ISP_SESSION_SLOTS) ||
            (stream && (input_slot != NEON_ISP_NO_INPUT_SLOT || o->outputs[n].request_serial)) ||
            (id->valid & required) != required || s->buffers[slot] != NEON_CAMERA_BUFFER_ARMED)
            return NEON_CAMERA_HW_ERROR;
        if (rgb->valid && (rgb->format != NEON_ISP_RGB_FORMAT_RGB888 || !rgb->address ||
            !rgb->width || !rgb->height || rgb->stride < (uint32_t)rgb->width * 3u ||
            (uint64_t)rgb->bytes < (uint64_t)rgb->stride * rgb->height ||
            (uint64_t)rgb->address + rgb->bytes > (uint64_t)UINT32_MAX + 1u))
            return NEON_CAMERA_HW_ERROR;
        unsigned request;
        for (request = 0; request < NEON_CAMERA_REQUESTS; ++request)
            if (s->requests[request].active && s->requests[request].request.serial == o->outputs[n].request_serial) break;
        if (!stream && (request == NEON_CAMERA_REQUESTS || !s->input_owned[input_slot] ||
            s->requests[request].request.input.slot != input_slot ||
            s->requests[request].request.input.tag != id->tag)) return NEON_CAMERA_HW_ERROR;
        for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i)
            if ((s->buffers[i] == NEON_CAMERA_BUFFER_READY || s->buffers[i] == NEON_CAMERA_BUFFER_CONSUMER) &&
                s->frames[i].identity.ingress_frame == id->ingress_frame) return NEON_CAMERA_HW_ERROR;
        if (s->next_lease == UINT64_MAX) return NEON_CAMERA_HW_ERROR;
        neon_camera_profile_lease_t payload;
        if (neon_camera_profile_associate(&s->profiles, s->status.generation, id->ingress_frame, id->profile_id, &payload) != NEON_CAMERA_OK)
            return NEON_CAMERA_HW_ERROR;
        neon_camera_frame_t *f = &s->frames[slot];
        *f = (neon_camera_frame_t){.generation = s->status.generation, .lease = ++s->next_lease,
            .slot = slot, .input_slot = input_slot, .request_serial = o->outputs[n].request_serial,
            .replay = !stream, .identity = *id, .rgb = *rgb};
        s->profiles.slots[payload.slot].association_anchor = id->ingress_frame;
        f->profile_serial = payload.serial;
        f->requested_target_valid = s->profiles.slots[payload.slot].exact;
        f->requested_target = s->profiles.slots[payload.slot].target;
        f->observed_applied_valid = true;
        f->observed_applied_frame = s->profiles.slots[payload.slot].applied_frame;
        f->recovery_sequence_valid = (o->hardware.valid & NEON_ISP_DIAG_RECOVERY) != 0;
        if (f->recovery_sequence_valid) f->recovery_sequence = o->hardware.recovery_sequence;
        if (!stream) {
        s->requests[request].result = (neon_camera_request_result_t){.generation = s->status.generation,
            .serial = s->requests[request].request.serial, .input = s->requests[request].request.input,
            .result = NEON_CAMERA_OK, .identity = *id};
        s->requests[request].complete = true;
        s->requests[request].active = false; s->input_owned[input_slot] = false;
        --s->outstanding;
        }
        s->buffers[slot] = NEON_CAMERA_BUFFER_READY;
        ++s->status.retired; ++s->status.ready;
        camera_history_add(s, f);
    }
    if (s->previous_payload_live) {
        (void)neon_camera_profile_release(&s->profiles, s->previous_payload); s->previous_payload_live = false;
    }
    if (o->flags & NEON_ISP_OBS_DRAINED) {
        if (!s->stop_requested) return NEON_CAMERA_HW_ERROR;
        s->status.drained = true;
        if (s->status.profile_pending) s->status.profile_progress = NEON_CAMERA_PROFILE_DRAINED;
        camera_pending_release(s);
        if (s->active_payload_live) {
            (void)neon_camera_profile_release(&s->profiles, s->active_payload); s->active_payload_live = false;
        }
        s->status.profile_pending = false;
        s->outstanding = 0;
        memset(s->input_owned, 0, sizeof(s->input_owned));
        for (unsigned i = 0; i < NEON_CAMERA_REQUESTS; ++i) if (s->requests[i].active) {
            s->requests[i].result = (neon_camera_request_result_t){.generation = s->status.generation,
                .serial = s->requests[i].request.serial, .input = s->requests[i].request.input,
                .result = s->status.last_error == NEON_CAMERA_OK ? NEON_CAMERA_CANCELLED : s->status.last_error};
            s->requests[i].active = false; s->requests[i].complete = true;
        }
        for (unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i)
            if (s->buffers[i]==NEON_CAMERA_BUFFER_ARMED) s->buffers[i]=NEON_CAMERA_BUFFER_FREE;
        s->status.state = NEON_CAMERA_DRAINING;
    }
    return result;
}
