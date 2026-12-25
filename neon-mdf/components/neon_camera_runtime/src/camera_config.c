#include "camera_internal.h"
#include "isp/neon_isp_geometry.h"

neon_camera_result_t neon_camera_session_validate(const neon_camera_session_config_t *c)
{
    const neon_isp_session_config_t *v;
    neon_isp_session_span_t spans[NEON_ISP_SESSION_SLOTS * 3u];
    const neon_isp_session_backend_t *b;
    uint32_t width, height;
    unsigned span_count = 0;
    if (!c || !c->device || !c->backend || !c->baseline.data || !c->baseline.bytes || c->baseline.bytes > NEON_CAMERA_PROFILE_BYTES)
        return NEON_CAMERA_INVALID;
    b = c->backend;
    if (b->abi != NEON_ISP_SESSION_ABI ||
        (b->capabilities & NEON_ISP_SESSION_REQUIRED_CAPS) != NEON_ISP_SESSION_REQUIRED_CAPS)
        return NEON_CAMERA_UNSUPPORTED;
    if (!b->claim || !b->release || !b->begin || !b->poll || !b->submit ||
        !b->release_outputs || !b->apply || !b->stop) return NEON_CAMERA_INVALID;
    v = &c->stream;
    if (neon_isp_active_geometry(v, &width, &height) != NEON_CAMERA_OK ||
        !v->dma_alignment) return NEON_CAMERA_INVALID;
    if (v->stats_capture_mask & ~7u) return NEON_CAMERA_INVALID;
    if (v->stats_capture_mask && !b->read_stats) return NEON_CAMERA_UNSUPPORTED;
    if (v->raw_depth != 12u && v->raw_depth != 10u) return NEON_CAMERA_UNSUPPORTED;
    bool ch2_only = v->output_rgb888_640x640 && !v->y_stride && !v->uv_stride;
    if (!ch2_only && (v->y_stride < width || v->uv_stride < width ||
        v->y_stride % v->dma_alignment || v->uv_stride % v->dma_alignment))
        return NEON_CAMERA_INVALID;
    if (v->source == NEON_ISP_SOURCE_DDR &&
        ((uint64_t)v->raw_stride < (uint64_t)v->width * 2u ||
         v->raw_stride % v->dma_alignment)) return NEON_CAMERA_INVALID;
    if (v->source == NEON_ISP_SOURCE_STREAM && v->raw_stride) return NEON_CAMERA_INVALID;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) {
        const neon_isp_session_buffer_t *p = &v->outputs[i];
        if (ch2_only) {
            if (p->y.address || p->y.bytes || p->uv.address || p->uv.bytes) return NEON_CAMERA_INVALID;
        } else if ((uint64_t)p->y.bytes < (uint64_t)v->y_stride * height ||
                   (uint64_t)p->uv.bytes < (uint64_t)v->uv_stride * (height / 2u)) {
            return NEON_CAMERA_INVALID;
        }
        if (v->source == NEON_ISP_SOURCE_DDR) {
            if ((uint64_t)v->inputs[i].bytes < (uint64_t)v->raw_stride * v->height)
                return NEON_CAMERA_INVALID;
            spans[span_count++] = v->inputs[i];
        } else if (v->inputs[i].address || v->inputs[i].bytes) return NEON_CAMERA_INVALID;
        if (!ch2_only) { spans[span_count++] = p->y; spans[span_count++] = p->uv; }
    }
    for (unsigned i = 0; i < span_count; ++i) {
        uint64_t end = (uint64_t)spans[i].address + spans[i].bytes;
        if (end > (uint64_t)UINT32_MAX + 1u || spans[i].address % v->dma_alignment)
            return NEON_CAMERA_INVALID;
        for (unsigned j = 0; j < i; ++j)
            if ((uint64_t)spans[i].address < (uint64_t)spans[j].address + spans[j].bytes &&
                (uint64_t)spans[j].address < end) return NEON_CAMERA_INVALID;
    }
    return NEON_CAMERA_OK;
}

neon_camera_result_t neon_camera_session_init(neon_camera_session_t *s, const neon_camera_session_config_t *c)
{
    neon_camera_result_t r;
    if (!s) return NEON_CAMERA_INVALID;
    if (s->status.claimed || (s->status.state != NEON_CAMERA_UNINITIALIZED &&
        s->status.state != NEON_CAMERA_CONFIGURED)) return NEON_CAMERA_BUSY;
    r = neon_camera_session_validate(c);
    if (r != NEON_CAMERA_OK) return r;
    s->config = *c;
    s->status.state = NEON_CAMERA_CONFIGURED;
    s->status.last_error = NEON_CAMERA_OK;
    return NEON_CAMERA_OK;
}
