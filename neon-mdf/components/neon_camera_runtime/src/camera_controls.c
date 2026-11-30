#include "neon_camera_controls.h"
static unsigned find_record(const neon_camera_control_history_t *h, uint64_t serial)
{
    if (h && serial) for (unsigned i=0;i<NEON_CAMERA_CONTROL_RECORDS;++i)
        if (h->records[i].live && h->records[i].serial==serial) return i;
    return NEON_CAMERA_CONTROL_RECORDS;
}
neon_camera_result_t neon_camera_control_propose(neon_camera_control_history_t *h,
    const neon_camera_control_frame_t *frame, const neon_camera_controls_t *proposal, uint64_t *serial)
{
    if (!h || !frame || !proposal || !serial || !frame->generation || !proposal->valid ||
        (proposal->valid & ~NEON_CAMERA_CONTROL_ALL) || h->serial==UINT64_MAX) return NEON_CAMERA_INVALID;
    for (unsigned i=0;i<NEON_CAMERA_CONTROL_RECORDS;++i) if (!h->records[i].live) {
        h->records[i]=(neon_camera_control_record_t){.serial=++h->serial,.measured=*frame,.proposed=*proposal,.live=true};
        *serial=h->serial; return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_BUSY;
}
neon_camera_result_t neon_camera_control_accept(neon_camera_control_history_t *h, uint64_t serial,
    uint32_t accepted, int32_t error)
{
    unsigned i=find_record(h,serial);
    if (i==NEON_CAMERA_CONTROL_RECORDS || h->records[i].acceptance_recorded) return NEON_CAMERA_STALE;
    neon_camera_control_record_t *r=&h->records[i];
    if (accepted & ~r->proposed.valid) return NEON_CAMERA_INVALID;
    r->acceptance_recorded=true; r->accepted=accepted; r->rejected=r->proposed.valid & ~accepted; r->driver_error=error;
    /* An accepted write never supplies effective validity or a frame ID. */
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_control_observe(neon_camera_control_history_t *h, uint64_t serial,
    const neon_camera_control_frame_t *frame, const neon_camera_controls_t *effective)
{
    unsigned i=find_record(h,serial);
    if (i==NEON_CAMERA_CONTROL_RECORDS) return NEON_CAMERA_STALE;
    neon_camera_control_record_t *r=&h->records[i];
    if (!frame || !effective || !r->acceptance_recorded || !r->accepted ||
        !effective->valid || (effective->valid & ~r->accepted)) return NEON_CAMERA_INVALID;
    if (frame->generation!=r->measured.generation || frame->recovery_epoch!=r->measured.recovery_epoch ||
        frame->source_sequence<r->measured.source_sequence) return NEON_CAMERA_STALE;
    if (r->effective_observed) {
        if (frame->source_sequence < r->effective_frame.source_sequence) return NEON_CAMERA_STALE;
        if (frame->source_sequence == r->effective_frame.source_sequence) {
            if (frame->ingress_valid!=r->effective_frame.ingress_valid ||
                (frame->ingress_valid && frame->ingress_frame!=r->effective_frame.ingress_frame)) return NEON_CAMERA_STALE;
            if (r->effective.valid & effective->valid) return NEON_CAMERA_STALE;
        } else r->effective=(neon_camera_controls_t){0};
    }
    if (effective->valid & NEON_CAMERA_CONTROL_EXPOSURE) r->effective.exposure_lines=effective->exposure_lines;
    if (effective->valid & NEON_CAMERA_CONTROL_ANALOGUE_GAIN) r->effective.analogue_gain_q8=effective->analogue_gain_q8;
    if (effective->valid & NEON_CAMERA_CONTROL_DIGITAL_GAIN) r->effective.digital_gain_q8=effective->digital_gain_q8;
    if (effective->valid & NEON_CAMERA_CONTROL_WB_RED) r->effective.wb_red_q8=effective->wb_red_q8;
    if (effective->valid & NEON_CAMERA_CONTROL_WB_BLUE) r->effective.wb_blue_q8=effective->wb_blue_q8;
    const uint32_t values[]={effective->exposure_lines,effective->analogue_gain_q8,effective->digital_gain_q8,
        effective->wb_red_q8,effective->wb_blue_q8};
    for (unsigned field=0;field<5;++field) if (effective->valid & (1u<<field)) {
        r->field_frame[field]=*frame; r->field_value[field]=values[field];
    }
    r->observed|=effective->valid;
    r->effective.valid|=effective->valid; r->effective_frame=*frame; r->effective_observed=true;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_control_get(const neon_camera_control_history_t *h, uint64_t serial,
    neon_camera_control_record_t *out)
{
    if (!out) return NEON_CAMERA_INVALID;
    unsigned i=find_record(h,serial); if (i==NEON_CAMERA_CONTROL_RECORDS) return NEON_CAMERA_STALE;
    *out=h->records[i]; return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_control_release(neon_camera_control_history_t *h, uint64_t serial)
{
    unsigned i=find_record(h,serial); if (i==NEON_CAMERA_CONTROL_RECORDS) return NEON_CAMERA_STALE;
    const neon_camera_control_record_t *r=&h->records[i];
    if (r->accepted && (!r->effective_observed || (r->observed & r->accepted)!=r->accepted)) return NEON_CAMERA_BUSY;
    h->records[i].live=false; return NEON_CAMERA_OK;
}
