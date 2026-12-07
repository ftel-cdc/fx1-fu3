#include "neon_camera_yuv_convert.h"
#include <string.h>

static bool range_end(uintptr_t start, size_t bytes, uintptr_t *end)
{
    if (bytes > UINTPTR_MAX - start) return false;
    *end = start + bytes;
    return true;
}

neon_camera_yuv_convert_result_t neon_camera_i420_layout(
    const neon_camera_yuv_convert_config_t *c, neon_camera_i420_layout_t *out)
{
    if (!c || !out || !c->frame || !c->uv || !c->width || !c->height ||
        ((c->width | c->height) & 1u) || c->uv_stride < c->width)
        return NEON_CAMERA_YUV_CONVERT_INVALID;
    if ((c->width & 15u) || c->width > 1920u || c->height > 1088u ||
        c->y_stride != c->width)
        return NEON_CAMERA_YUV_CONVERT_UNSUPPORTED;

    uint32_t coded_height = (c->height + 15u) & ~UINT32_C(15);
    size_t y_bytes = (size_t)c->width * coded_height;
    size_t chroma_bytes = y_bytes / 4u;
    size_t frame_bytes = y_bytes + 2u * chroma_bytes;
    size_t preceding_uv_rows = (size_t)c->height / 2u - 1u;
    if (preceding_uv_rows > (SIZE_MAX - c->width) / c->uv_stride)
        return NEON_CAMERA_YUV_CONVERT_OVERFLOW;
    size_t uv_span = preceding_uv_rows * c->uv_stride + c->width;
    if (c->frame_bytes < frame_bytes || c->uv_bytes < uv_span)
        return NEON_CAMERA_YUV_CONVERT_CAPACITY;

    uintptr_t frame_start = (uintptr_t)c->frame, uv_start = (uintptr_t)c->uv;
    uintptr_t frame_end, uv_end;
    if (!range_end(frame_start, frame_bytes, &frame_end) ||
        !range_end(uv_start, uv_span, &uv_end))
        return NEON_CAMERA_YUV_CONVERT_OVERFLOW;
    if (frame_start < uv_end && uv_start < frame_end)
        return NEON_CAMERA_YUV_CONVERT_OVERLAP;

    *out = (neon_camera_i420_layout_t){
        .y = c->frame, .u = c->frame + y_bytes,
        .v = c->frame + y_bytes + chroma_bytes,
        .coded_width = c->width, .coded_height = coded_height,
        .y_stride = c->width, .chroma_stride = c->width / 2u,
        .y_bytes = y_bytes, .chroma_bytes = chroma_bytes,
        .frame_bytes = frame_bytes};
    return NEON_CAMERA_YUV_CONVERT_OK;
}

static uint32_t visible_y_hash(const neon_camera_yuv_convert_config_t *c)
{
    uint32_t hash = UINT32_C(2166136261);
    size_t bytes = (size_t)c->width * c->height;
    for (size_t i = 0; i < bytes; ++i) {
        hash ^= c->frame[i];
        hash *= UINT32_C(16777619);
    }
    return hash;
}

static void check_pixels(const neon_camera_yuv_convert_config_t *c,
                         const neon_camera_i420_layout_t *l,
                         neon_camera_yuv_convert_report_t *r)
{
    uint32_t cw = l->chroma_stride, ch = c->height / 2u;
    for (uint32_t row = 0; row < ch; ++row) {
        const uint8_t *src = c->uv + (size_t)row * c->uv_stride;
        const uint8_t *u = l->u + (size_t)row * cw;
        const uint8_t *v = l->v + (size_t)row * cw;
        for (uint32_t x = 0; x < cw; ++x) {
            if (u[x] != src[2u * x]) ++r->uv_mismatches;
            if (v[x] != src[2u * x + 1u]) ++r->uv_mismatches;
        }
    }
    const uint8_t *last_y = l->y + (size_t)(c->height - 1u) * c->width;
    for (uint32_t row = c->height; row < l->coded_height; ++row)
        for (uint32_t x = 0; x < c->width; ++x)
            if (l->y[(size_t)row * c->width + x] != last_y[x]) ++r->padding_mismatches;
    const uint8_t *last_u = l->u + (size_t)(ch - 1u) * cw;
    const uint8_t *last_v = l->v + (size_t)(ch - 1u) * cw;
    for (uint32_t row = ch; row < l->coded_height / 2u; ++row)
        for (uint32_t x = 0; x < cw; ++x) {
            if (l->u[(size_t)row * cw + x] != last_u[x]) ++r->padding_mismatches;
            if (l->v[(size_t)row * cw + x] != last_v[x]) ++r->padding_mismatches;
        }
}

neon_camera_yuv_convert_result_t neon_camera_nv12_to_i420(
    const neon_camera_yuv_convert_config_t *c, neon_camera_i420_layout_t *out,
    neon_camera_yuv_convert_report_t *report)
{
    neon_camera_i420_layout_t l;
    neon_camera_yuv_convert_result_t result = neon_camera_i420_layout(c, &l);
    if (result != NEON_CAMERA_YUV_CONVERT_OK) return result;
    neon_camera_yuv_convert_report_t r = {0};
    if (report) {
        r.layout = l;
        r.source_uv = (uintptr_t)c->uv;
        r.width = c->width; r.height = c->height; r.source_uv_stride = c->uv_stride;
        r.y_shared = l.y == c->frame;
        r.y_hash_before = visible_y_hash(c);
    }

    const uint8_t *last_y = c->frame + (size_t)(c->height - 1u) * c->width;
    for (uint32_t row = c->height; row < l.coded_height; ++row)
        memcpy(c->frame + (size_t)row * c->width, last_y, c->width);

    uint32_t cw = l.chroma_stride, ch = c->height / 2u;
    for (uint32_t row = 0; row < ch; ++row) {
        const uint8_t *src = c->uv + (size_t)row * c->uv_stride;
        uint8_t *u = l.u + (size_t)row * cw;
        uint8_t *v = l.v + (size_t)row * cw;
        for (uint32_t x = 0; x < cw; ++x) {
            u[x] = src[2u * x];
            v[x] = src[2u * x + 1u];
        }
    }
    const uint8_t *last_u = l.u + (size_t)(ch - 1u) * cw;
    const uint8_t *last_v = l.v + (size_t)(ch - 1u) * cw;
    for (uint32_t row = ch; row < l.coded_height / 2u; ++row) {
        memcpy(l.u + (size_t)row * cw, last_u, cw);
        memcpy(l.v + (size_t)row * cw, last_v, cw);
    }

    if (report) {
        r.y_hash_after = visible_y_hash(c);
        check_pixels(c, &l, &r);
        if (!r.y_shared || r.y_hash_before != r.y_hash_after ||
            r.uv_mismatches || r.padding_mismatches)
            result = NEON_CAMERA_YUV_CONVERT_MISMATCH;
        *report = r;
    }
    if (out) *out = l;
    return result;
}

void neon_camera_yuv_convert_log(const neon_camera_yuv_convert_report_t *r,
                            neon_camera_yuv_convert_log_fn log, void *user)
{
    if (!r || !log) return;
    log(user, "ISP_Y_CPU_ADDRESS", (uint64_t)(uintptr_t)r->layout.y);
    log(user, "ISP_UV_SOURCE_CPU_ADDRESS", (uint64_t)r->source_uv);
    log(user, "H264_U_CPU_ADDRESS", (uint64_t)(uintptr_t)r->layout.u);
    log(user, "H264_V_CPU_ADDRESS", (uint64_t)(uintptr_t)r->layout.v);
    log(user, "VISIBLE_WIDTH", r->width);
    log(user, "VISIBLE_HEIGHT", r->height);
    log(user, "CODED_HEIGHT", r->layout.coded_height);
    log(user, "Y_STRIDE", r->layout.y_stride);
    log(user, "UV_SOURCE_STRIDE", r->source_uv_stride);
    log(user, "CHROMA_STRIDE", r->layout.chroma_stride);
    log(user, "PLANAR_BYTES", (uint64_t)r->layout.frame_bytes);
    log(user, "Y_SHARED", r->y_shared ? 1u : 0u);
    log(user, "Y_HASH_BEFORE", r->y_hash_before);
    log(user, "Y_HASH_AFTER", r->y_hash_after);
    log(user, "UV_MISMATCHES", r->uv_mismatches);
    log(user, "PADDING_MISMATCHES", r->padding_mismatches);
    log(user, "PLANAR_CHECK_OK", r->y_shared && r->y_hash_before == r->y_hash_after &&
        !r->uv_mismatches && !r->padding_mismatches ? 1u : 0u);
}
