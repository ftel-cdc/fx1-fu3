#include "fx1_isp_stats.h"
#include "fx1_isp/fx1_isp_csr.h"
#include <string.h>
#define R(n) FX1_ISP_##n##_OFFSET
static uint32_t read32(const fx1_isp_io_t *io, uint32_t r) { return io->read(io->user, r); }
static void write32(const fx1_isp_io_t *io, uint32_t r, uint32_t v)
{ io->write(io->user, r, v); io->barrier(io->user); }
static bool valid_io(const fx1_isp_io_t *io)
{ return io && io->read && io->write && io->barrier; }
static neon_camera_result_t acquire(const fx1_isp_io_t *io, uint32_t status, uint32_t cmd, bool awb)
{
    uint32_t s = read32(io, status), leased = awb ? 4u : 1u, ready = awb ? 3u : 6u;
    if (s & leased) return NEON_CAMERA_BUSY;
    if (!(s & ready)) return NEON_CAMERA_NO_DATA; /* BUSY/FILLED are not READY. */
    write32(io, cmd, 1);
    s = read32(io, status);
    if (!(s & leased)) return NEON_CAMERA_HW_ERROR; /* ownership changed after READY */
    return NEON_CAMERA_OK;
}
static neon_camera_result_t release(const fx1_isp_io_t *io, uint32_t status, uint32_t cmd, bool awb)
{
    write32(io, cmd, 2);
    return read32(io, status) & (awb ? 4u : 1u) ? NEON_CAMERA_HW_ERROR : NEON_CAMERA_OK;
}
static uint64_t indexed(const fx1_isp_io_t *io, uint32_t index, uint32_t lo, uint32_t hi, uint32_t n)
{
    write32(io, index, n);
    uint32_t l = read32(io, lo); /* LO snapshots both halves; HI must follow. */
    return ((uint64_t)read32(io, hi) << 32) | l;
}
static uint64_t ae(const fx1_isp_io_t *io, uint32_t n)
{ return indexed(io, R(TUNE_AEC_INDEX), R(TUNE_AEC_DATA_LO), R(TUNE_AEC_DATA_HI), n); }
static uint64_t af(const fx1_isp_io_t *io, uint32_t n)
{ return indexed(io, R(TUNE_AF_INDEX), R(TUNE_AF_DATA_LO), R(TUNE_AF_DATA_HI), n); }
static void dimensions(neon_isp_stats_identity_t *id, uint32_t v)
{ id->width = v & 0x1fffu; id->height = (v >> 16) & 0x1fffu; }
static bool geometry(const neon_isp_stats_identity_t *id)
{ return id->width >= 32 && id->width <= 3840 && id->height >= 32 && id->height <= 2160 && !((id->width | id->height) & 1u); }
static neon_isp_aec_zone_t ae_zone(const fx1_isp_io_t *io, uint32_t base)
{
    neon_isp_aec_zone_t z;
    z.sum = ae(io, base); z.count = ae(io, base + 1); z.oe = ae(io, base + 2);
    z.ue = ae(io, base + 3); z.minimum = ae(io, base + 4); z.maximum = ae(io, base + 5);
    return z;
}
neon_camera_result_t fx1_isp_stats_aec_selected(const fx1_isp_io_t *io, neon_isp_aec_snapshot_t *s,
    fx1_isp_stats_select_fn select,void *user)
{
    if (!valid_io(io) || !s) return NEON_CAMERA_INVALID;
    if(!select) s->identity.valid = false;
    const uint32_t required = FX1_ISP_TUNE_CAPS_AEC_LEASE_MASK | FX1_ISP_TUNE_CAPS_LEASE_GEOMETRY_MASK;
    if ((read32(io, R(TUNE_CAPS)) & required) != required) return NEON_CAMERA_UNSUPPORTED;
    neon_camera_result_t r = acquire(io, R(TUNE_AEC_STATUS), R(TUNE_AEC_CMD), false);
    if (r != NEON_CAMERA_OK) return r;
    if(select && !select(user,0,read32(io,R(TUNE_AEC_FRAME)),read32(io,R(TUNE_AEC_PROFILE)),read32(io,R(AEC_RESULT_CONTEXT_ID)))) {
        r=release(io,R(TUNE_AEC_STATUS),R(TUNE_AEC_CMD),false);
        return r==NEON_CAMERA_OK?NEON_CAMERA_CANCELLED:r;
    }
    memset(s, 0, sizeof(*s));
    s->identity.frame = read32(io, R(TUNE_AEC_FRAME));
    s->identity.context = read32(io, R(AEC_RESULT_CONTEXT_ID));
    s->identity.profile = read32(io, R(TUNE_AEC_PROFILE));
    s->identity.drops = read32(io, R(TUNE_AEC_DROPS));
    dimensions(&s->identity, read32(io, R(TUNE_AE_FRAME_SIZE)));
    uint32_t g = read32(io, R(TUNE_AE_GRID)), z = read32(io, R(TUNE_AE_ZONE_SIZE));
    s->columns = g & 63u; s->rows = (g >> 16) & 31u;
    s->zone_width = z & 65535u; s->zone_height = z >> 16;
    uint32_t meta = read32(io, R(TUNE_AEC_RESULT_META));
    s->source = meta & 1u; s->domain = (meta >> 4) & 15u; s->native_depth = (meta >> 8) & 3u;
    bool ok = geometry(&s->identity) && (meta & 0x80000000u) && s->columns && s->rows &&
        s->columns <= 32 && s->rows <= 24 && s->zone_width && s->zone_height &&
        (s->columns - 1u) * s->zone_width < s->identity.width && s->columns * s->zone_width >= s->identity.width &&
        (s->rows - 1u) * s->zone_height < s->identity.height && s->rows * s->zone_height >= s->identity.height;
    if (ok) {
        s->global = ae_zone(io, 0); s->weighted_total = ae(io, 6); s->weighted_sum = ae(io, 7);
        s->identity.overflow = ae(io, 8) != 0;
        s->percent_q8 = read32(io, R(AEC_GLOBAL_OE_UE_PERCENT));
        s->roi_start = (uint32_t)ae(io, 0x10); s->roi_end = (uint32_t)ae(io, 0x11); s->steps = (uint32_t)ae(io, 0x12);
        for (uint32_t i = 0; i < 64; ++i) { s->histogram[i] = ae(io, 0x100u + i); s->weighted_histogram[i] = ae(io, 0x140u + i); }
        for (uint32_t i = 0; i < s->columns * s->rows; ++i) s->zones[i] = ae_zone(io, 0x200u + 8u * i);
    }
    ok = ok && read32(io, R(TUNE_AEC_FRAME)) == s->identity.frame && (read32(io, R(TUNE_AEC_STATUS)) & 1u);
    r = release(io, R(TUNE_AEC_STATUS), R(TUNE_AEC_CMD), false);
    s->identity.valid = ok && r == NEON_CAMERA_OK;
    return r != NEON_CAMERA_OK ? r : ok ? NEON_CAMERA_OK : NEON_CAMERA_INVALID;
}
static uint64_t awb_sum(const fx1_isp_io_t *io, uint32_t lo, uint32_t hi)
{ uint32_t l = read32(io, lo); return ((uint64_t)(read32(io, hi) & 7u) << 32) | l; }
static neon_isp_awb_zone_t awb_zone(const fx1_isp_io_t *io, bool global)
{
    neon_isp_awb_zone_t z;
    z.red = awb_sum(io, global ? R(AWB_GLOBAL_SUM_R_L) : R(AWB_ZONE_SUM_R_L), global ? R(AWB_GLOBAL_SUM_R_H) : R(AWB_ZONE_SUM_R_H));
    z.green = awb_sum(io, global ? R(AWB_GLOBAL_SUM_G_L) : R(AWB_ZONE_SUM_G_L), global ? R(AWB_GLOBAL_SUM_G_H) : R(AWB_ZONE_SUM_G_H));
    z.blue = awb_sum(io, global ? R(AWB_GLOBAL_SUM_B_L) : R(AWB_ZONE_SUM_B_L), global ? R(AWB_GLOBAL_SUM_B_H) : R(AWB_ZONE_SUM_B_H));
    z.cells = read32(io, global ? R(AWB_GLOBAL_COUNT) : R(AWB_ZONE_COUNT)) & 0x7fffffu;
    return z;
}
neon_camera_result_t fx1_isp_stats_awb_selected(const fx1_isp_io_t *io, neon_isp_awb_snapshot_t *s,
    fx1_isp_stats_select_fn select,void *user)
{
    if (!valid_io(io) || !s) return NEON_CAMERA_INVALID;
    if(!select) s->identity.valid = false;
    const uint32_t required = FX1_ISP_TUNE_CAPS_AWB_COLOR_MASK | FX1_ISP_TUNE_CAPS_LEASE_GEOMETRY_MASK;
    if ((read32(io, R(TUNE_CAPS)) & required) != required) return NEON_CAMERA_UNSUPPORTED;
    neon_camera_result_t r = acquire(io, R(AWB_RESULT_STATUS), R(AWB_RESULT_CTRL), true);
    if (r != NEON_CAMERA_OK) return r;
    if(select && !select(user,1,read32(io,R(AWB_FRAME_ID)),read32(io,R(TUNE_AWB_PROFILE)),read32(io,R(AWB_RESULT_CONTEXT_ID)))) {
        r=release(io,R(AWB_RESULT_STATUS),R(AWB_RESULT_CTRL),true);
        return r==NEON_CAMERA_OK?NEON_CAMERA_CANCELLED:r;
    }
    memset(s, 0, sizeof(*s));
    uint32_t status = read32(io, R(AWB_RESULT_STATUS));
    s->identity.frame = read32(io, R(AWB_FRAME_ID)); s->identity.context = read32(io, R(AWB_RESULT_CONTEXT_ID));
    s->identity.profile = read32(io, R(TUNE_AWB_PROFILE)); s->identity.drops = read32(io, R(AWB_DROP_COUNT));
    dimensions(&s->identity, read32(io, R(TUNE_AWB_FRAME_SIZE)));
    s->columns = (status >> 8) & 127u; s->rows = (status >> 16) & 63u;
    bool ok = (status & 8u) && geometry(&s->identity) && s->columns && s->rows && s->columns <= 64 && s->rows <= 32 &&
        s->columns <= s->identity.width / 2u && s->rows <= s->identity.height / 2u;
    if (ok) {
        s->global = awb_zone(io, true);
        for (uint32_t i = 0; i < s->columns * s->rows; ++i) {
            write32(io, R(AWB_ZONE_ADDR), i);
            /* Separate CSR transaction provides the synchronous zone-read delay. */
            if (read32(io, R(AWB_ZONE_ADDR)) != i) { ok = false; break; }
            s->zones[i] = awb_zone(io, false);
        }
    }
    ok = ok && read32(io, R(AWB_FRAME_ID)) == s->identity.frame && (read32(io, R(AWB_RESULT_STATUS)) & 12u) == 12u;
    r = release(io, R(AWB_RESULT_STATUS), R(AWB_RESULT_CTRL), true);
    s->identity.valid = ok && r == NEON_CAMERA_OK;
    return r != NEON_CAMERA_OK ? r : ok ? NEON_CAMERA_OK : NEON_CAMERA_INVALID;
}
neon_camera_result_t fx1_isp_stats_af_selected(const fx1_isp_io_t *io, neon_isp_af_snapshot_t *s,
    fx1_isp_stats_select_fn select,void *user)
{
    if (!valid_io(io) || !s) return NEON_CAMERA_INVALID;
    if(!select) s->identity.valid = false;
    const uint32_t required = FX1_ISP_TUNE_CAPS_AF_LEASE_MASK | FX1_ISP_TUNE_CAPS_LEASE_GEOMETRY_MASK;
    if ((read32(io, R(TUNE_CAPS)) & required) != required) return NEON_CAMERA_UNSUPPORTED;
    neon_camera_result_t r = acquire(io, R(TUNE_AF_STATUS), R(TUNE_AF_CMD), false);
    if (r != NEON_CAMERA_OK) return r;
    if(select && !select(user,2,read32(io,R(TUNE_AF_FRAME)),read32(io,R(TUNE_AF_PROFILE)),read32(io,R(AF_RESULT_CONTEXT_ID)))) {
        r=release(io,R(TUNE_AF_STATUS),R(TUNE_AF_CMD),false);
        return r==NEON_CAMERA_OK?NEON_CAMERA_CANCELLED:r;
    }
    memset(s, 0, sizeof(*s));
    s->identity.frame = read32(io, R(TUNE_AF_FRAME)); s->identity.context = read32(io, R(AF_RESULT_CONTEXT_ID));
    s->identity.profile = read32(io, R(TUNE_AF_PROFILE)); s->identity.drops = read32(io, R(TUNE_AF_DROPS));
    s->identity.overflow = af(io, 0) != 0;
    uint64_t w = af(io, 0x10), h = af(io, 0x11), mask = af(io, 0x12), mode = af(io, 0x13);
    s->identity.width = (uint32_t)w; s->identity.height = (uint32_t)h; s->mask = (uint32_t)mask; s->mode = (uint32_t)mode;
    bool ok = w <= UINT32_MAX && h <= UINT32_MAX && mask <= 65535 && mode <= 1 && geometry(&s->identity);
    for (uint32_t i = 0; ok && i < 16; ++i) {
        neon_isp_af_window_t *v = &s->windows[i];
        v->focus = af(io, 0x100u + 4u * i); v->luma = af(io, 0x101u + 4u * i); v->count = af(io, 0x102u + 4u * i);
        v->start = (uint32_t)af(io, 0x200u + 2u * i); v->end = (uint32_t)af(io, 0x201u + 2u * i);
        if ((s->mask & (1u << i)) && ((v->start & 65535u) >= (v->end & 65535u) ||
            (v->start >> 16) >= (v->end >> 16) || (v->end & 65535u) > w || (v->end >> 16) > h)) ok = false;
    }
    ok = ok && read32(io, R(TUNE_AF_FRAME)) == s->identity.frame && (read32(io, R(TUNE_AF_STATUS)) & 1u);
    r = release(io, R(TUNE_AF_STATUS), R(TUNE_AF_CMD), false);
    s->identity.valid = ok && r == NEON_CAMERA_OK;
    return r != NEON_CAMERA_OK ? r : ok ? NEON_CAMERA_OK : NEON_CAMERA_INVALID;
}

neon_camera_result_t fx1_isp_stats_aec(const fx1_isp_io_t *io,neon_isp_aec_snapshot_t *s)
{ return fx1_isp_stats_aec_selected(io,s,NULL,NULL); }

neon_camera_result_t fx1_isp_stats_awb(const fx1_isp_io_t *io,neon_isp_awb_snapshot_t *s)
{ return fx1_isp_stats_awb_selected(io,s,NULL,NULL); }

neon_camera_result_t fx1_isp_stats_af(const fx1_isp_io_t *io,neon_isp_af_snapshot_t *s)
{ return fx1_isp_stats_af_selected(io,s,NULL,NULL); }
