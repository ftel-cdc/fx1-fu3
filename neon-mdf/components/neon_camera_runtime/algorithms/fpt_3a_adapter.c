#include "neon_camera_3a.h"
#include <string.h>
fpt_3a_status_t neon_fpt_3a_init(neon_fpt_3a_adapter_t *a, void *workspace, size_t bytes,
    const fpt_3a_config_t *c, const void *sensor, size_t sensor_bytes,
    const void *tuning, size_t tuning_bytes, uint64_t generation, uint32_t epoch)
{
    if (!a || a->initialized || !workspace || !c || !sensor || !sensor_bytes || !tuning || !tuning_bytes || !generation ||
        c->abi_version != FPT_3A_ABI_VERSION || (c->flags & ~FPT_3A_REPLAY)) return FPT_3A_E_PARAM;
    size_t alignment = fpt_3a_context_alignment();
    if (!alignment || (uintptr_t)workspace % alignment || bytes < fpt_3a_context_size()) return FPT_3A_E_PARAM;
    /* Do not parse or invent a common binary header; init validates the actual
     * sensor/tuning formats and mode in the handed-off distribution. */
    fpt_3a_info_t info = {0};
    fpt_3a_status_t r = fpt_3a_init(workspace, bytes, c, sensor, sensor_bytes, tuning, tuning_bytes, &info);
    if (r != FPT_3A_OK) { fpt_3a_reset(workspace); return r; }
    *a = (neon_fpt_3a_adapter_t){.workspace = workspace, .workspace_bytes = bytes,
        .sensor_bin = sensor, .sensor_bytes = sensor_bytes, .tuning_bin = tuning, .tuning_bytes = tuning_bytes,
        .config = *c, .info = info, .generation = generation, .recovery_epoch = epoch, .initialized = true};
    return FPT_3A_OK;
}
void neon_fpt_3a_reset(neon_fpt_3a_adapter_t *a)
{
    if (!a) return;
    if (a->initialized) fpt_3a_reset(a->workspace);
    memset(a, 0, sizeof(*a));
}
static bool fits(uint64_t v) { return v <= UINT32_MAX; }
neon_camera_result_t neon_fpt_3a_process(neon_fpt_3a_adapter_t *a,
    const neon_camera_stats_snapshot_t *s, const fpt_3a_controls_t *effective, bool effective_valid,
    fpt_3a_result_t *out, fpt_3a_status_t *library_status)
{
    if (library_status) *library_status = FPT_3A_E_STATE;
    if (!a || !a->initialized || !s || !effective || !out || !library_status) return NEON_CAMERA_INVALID;
    if (!effective_valid) return NEON_CAMERA_NO_DATA;
    if (s->key.generation != a->generation || s->key.recovery_epoch != a->recovery_epoch ||
        (a->have_frame && (s->key.frame - a->last_frame == 0 || s->key.frame - a->last_frame >= 0x80000000u))) return NEON_CAMERA_STALE;
    neon_camera_result_t r = neon_camera_stats_validate(s, NEON_CAMERA_STATS_AEC | NEON_CAMERA_STATS_AWB);
    if (r != NEON_CAMERA_OK) return r;
    const neon_isp_aec_snapshot_t *ae = &s->aec;
    const neon_isp_awb_snapshot_t *awb = &s->awb;
    if (ae->identity.width != a->config.width || ae->identity.height != a->config.height ||
        ae->source != 0 || ae->domain != 1 || ae->native_depth != (a->config.raw_bits == 10u ? 1u : 0u) || /* public package calibrated for normalized BPC RAW12 */
        ae->columns != a->info.aec_columns || ae->rows != a->info.aec_rows ||
        awb->columns != a->info.awb_columns || awb->rows != a->info.awb_rows ||
        !ae->columns || !ae->rows || ae->columns > 32 || ae->rows > 24 ||
        !awb->columns || !awb->rows || awb->columns > 64 || awb->rows > 32 ||
        awb->columns * awb->rows > FPT_3A_MAX_ZONES || !ae->zone_width || !ae->zone_height ||
        (ae->columns - 1u) * ae->zone_width >= a->config.width || ae->columns * ae->zone_width < a->config.width ||
        (ae->rows - 1u) * ae->zone_height >= a->config.height || ae->rows * ae->zone_height < a->config.height)
        return NEON_CAMERA_UNSUPPORTED;
    if (!fits(ae->global.count) || !fits(ae->global.ue) || !fits(ae->global.oe)) return NEON_CAMERA_INVALID;
    for (uint32_t i = 0; i < ae->columns * ae->rows; ++i) {
        const neon_isp_aec_zone_t *z = &ae->zones[i];
        if (!fits(z->count) || !fits(z->ue) || !fits(z->oe)) return NEON_CAMERA_INVALID;
        uint32_t x = i % ae->columns * ae->zone_width, y = i / ae->columns * ae->zone_height;
        uint32_t w = a->config.width - x, h = a->config.height - y;
        if (w > ae->zone_width) w = ae->zone_width;
        if (h > ae->zone_height) h = ae->zone_height;
        a->aec[i] = (fpt_3a_aec_zone_t){z->sum, (uint32_t)z->count, w * h, (uint32_t)z->ue, (uint32_t)z->oe};
    }
    for (uint32_t i = 0; i < awb->columns * awb->rows; ++i) {
        uint32_t x = i % awb->columns, y = i / awb->columns, w = a->config.width / 2u, h = a->config.height / 2u;
        /* MAS 6.23: boundaries floor(k*cells/N), not ceil. Count remains
         * qualified cells; sample_count is the complete scalar ROI population. */
        uint32_t cells = ((x + 1u) * w / awb->columns - x * w / awb->columns) *
            ((y + 1u) * h / awb->rows - y * h / awb->rows);
        const neon_isp_awb_zone_t *z = &awb->zones[i];
        a->awb[i] = (fpt_3a_awb_zone_t){.red_sum = z->red, .green_sum = z->green, .blue_sum = z->blue,
            .count = z->cells, .sample_count = 4u * cells};
    }
    for (unsigned i = 0; i < 64; ++i) {
        if (!fits(ae->histogram[i])) return NEON_CAMERA_INVALID;
        a->histogram[i] = (uint32_t)ae->histogram[i];
    }
    fpt_3a_stats_t stats = {.frame_id = s->key.frame, .context_id = ae->identity.context,
        .aec_sum = ae->global.sum, .aec_count = (uint32_t)ae->global.count,
        .sample_count = a->config.width * a->config.height, .ue_count = (uint32_t)ae->global.ue, .oe_count = (uint32_t)ae->global.oe,
        .aec_zone_count = ae->columns * ae->rows, .awb_zone_count = awb->columns * awb->rows,
        .aec_zones = a->aec, .awb_zones = a->awb, .histogram = a->histogram, .awb_populations_valid = 0};
    fpt_3a_result_t result = {0};
    *library_status = fpt_3a_process(a->workspace, &stats, effective, &result);
    if (*library_status != FPT_3A_OK) return *library_status == FPT_3A_E_STATS ? NEON_CAMERA_UNSUPPORTED : NEON_CAMERA_INVALID;
    a->last_frame = s->key.frame; a->have_frame = true;
    *out = result; /* Preserve held/valid/replay flags exactly as exported. */
    return NEON_CAMERA_OK;
}
