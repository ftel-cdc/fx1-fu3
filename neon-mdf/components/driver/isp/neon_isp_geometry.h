#ifndef NEON_ISP_GEOMETRY_H
#define NEON_ISP_GEOMETRY_H
#include "neon_isp_session.h"
/* MAS 6.6.3.5/6.7.3.3. External geometry is allocation/source geometry;
 * active geometry is the normalized RGGB domain used by IQ/stats/outputs.
 * DDR PAD has IDMA parity-row replay; the direct stream does not. */
static inline neon_camera_result_t neon_isp_active_geometry(
    const neon_isp_session_config_t *c, uint32_t *width, uint32_t *height)
{
    if (!c || !width || !height || (unsigned)c->source > NEON_ISP_SOURCE_STREAM ||
        (unsigned)c->input_policy > NEON_ISP_INPUT_CROP || c->bayer_pattern > 3u ||
        c->width < 32u || c->height < 32u || c->width > 3842u || c->height > 2162u ||
        ((c->width | c->height) & 1u)) return NEON_CAMERA_INVALID;
    uint32_t sh = c->bayer_pattern & 1u, sv = (c->bayer_pattern >> 1) & 1u;
    uint32_t w = c->width, h = c->height;
    if (c->input_policy == NEON_ISP_INPUT_CROP) { w -= sh; h -= sv; }
    else {
        if (w > 3840u) w = 3840u;
        if (c->source == NEON_ISP_SOURCE_STREAM) h -= sv;
        if (h > 2160u) h = 2160u;
    }
    w &= ~1u; h &= ~1u;
    if (w < 32u || h < 32u || w > 3840u || h > 2160u) return NEON_CAMERA_INVALID;
    *width = w; *height = h;
    return NEON_CAMERA_OK;
}
#endif
