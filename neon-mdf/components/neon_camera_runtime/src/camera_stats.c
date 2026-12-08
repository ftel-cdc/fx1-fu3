#include "neon_camera_stats.h"
neon_camera_result_t neon_camera_stats_validate(const neon_camera_stats_snapshot_t *s, uint32_t engines)
{
    if (!s || !s->key.generation || !engines || (engines & ~7u)) return NEON_CAMERA_INVALID;
    const neon_isp_stats_identity_t *ids[] = {&s->aec.identity, &s->awb.identity, &s->af.identity};
    const neon_isp_stats_identity_t *first = NULL;
    for (unsigned i = 0; i < 3; ++i) if (engines & (1u << i)) {
        const neon_isp_stats_identity_t *id = ids[i];
        if (!id->valid) return NEON_CAMERA_NO_DATA;
        if (id->overflow) return NEON_CAMERA_INVALID;
        if (id->frame != s->key.frame || id->profile != s->key.profile || id->context != s->key.context[i])
            return NEON_CAMERA_STALE;
        if (id->width < 32 || id->width > 3840 || id->height < 32 || id->height > 2160 || ((id->width | id->height) & 1u))
            return NEON_CAMERA_INVALID;
        if (first && (first->width != id->width || first->height != id->height)) return NEON_CAMERA_INVALID;
        first = id;
    }
    return NEON_CAMERA_OK;
}

#include <string.h>
static bool matching(const neon_camera_stats_pool_t *p, neon_camera_stats_lease_t l)
{ return p && l.serial && l.slot < NEON_CAMERA_STATS_SLOTS && p->slots[l.slot].serial == l.serial && p->slots[l.slot].state != NEON_CAMERA_STATS_FREE; }
neon_camera_result_t neon_camera_stats_pool_reset(neon_camera_stats_pool_t *p, uint64_t generation, uint32_t epoch)
{
    if (!p || !generation) return NEON_CAMERA_INVALID;
    p->generation = generation; p->recovery_epoch = epoch;
    for (unsigned i = 0; i < NEON_CAMERA_STATS_SLOTS; ++i)
        if (p->slots[i].state != NEON_CAMERA_STATS_HELD) p->slots[i].state = NEON_CAMERA_STATS_FREE;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_stats_begin(neon_camera_stats_pool_t *p, const neon_camera_stats_key_t *key,
    neon_camera_stats_lease_t *lease, neon_camera_stats_snapshot_t **out)
{
    if (!p || !key || !lease || !out || !key->generation || p->serial == UINT64_MAX) return NEON_CAMERA_INVALID;
    if (key->generation != p->generation || key->recovery_epoch != p->recovery_epoch) return NEON_CAMERA_STALE;
    for (unsigned i = 0; i < NEON_CAMERA_STATS_SLOTS; ++i) if (p->slots[i].state != NEON_CAMERA_STATS_FREE &&
        p->slots[i].snapshot.key.generation == key->generation && p->slots[i].snapshot.key.recovery_epoch == key->recovery_epoch &&
        p->slots[i].snapshot.key.frame == key->frame) return NEON_CAMERA_BUSY;
    for (uint8_t i = 0; i < NEON_CAMERA_STATS_SLOTS; ++i) if (p->slots[i].state == NEON_CAMERA_STATS_FREE) {
        p->slots[i].state = NEON_CAMERA_STATS_BUILDING; p->slots[i].serial = ++p->serial; p->slots[i].engines = 0;
        memset(&p->slots[i].snapshot, 0, sizeof(p->slots[i].snapshot)); p->slots[i].snapshot.key = *key;
        *lease = (neon_camera_stats_lease_t){p->serial,i}; *out = &p->slots[i].snapshot; return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_BUSY;
}
neon_camera_result_t neon_camera_stats_publish(neon_camera_stats_pool_t *p, neon_camera_stats_lease_t l, uint32_t engines)
{
    if (!matching(p,l) || p->slots[l.slot].state != NEON_CAMERA_STATS_BUILDING) return NEON_CAMERA_STALE;
    neon_camera_stats_snapshot_t *s = &p->slots[l.slot].snapshot;
    if (s->key.generation != p->generation || s->key.recovery_epoch != p->recovery_epoch) return NEON_CAMERA_STALE;
    neon_camera_result_t r = neon_camera_stats_validate(s, engines);
    if (r != NEON_CAMERA_OK) return r;
    p->slots[l.slot].engines = engines; p->slots[l.slot].state = NEON_CAMERA_STATS_READY; return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_stats_take(neon_camera_stats_pool_t *p, neon_camera_stats_lease_t *lease,
    const neon_camera_stats_snapshot_t **out)
{
    if (!p || !lease || !out) return NEON_CAMERA_INVALID;
    unsigned oldest = NEON_CAMERA_STATS_SLOTS;
    for (unsigned i = 0; i < NEON_CAMERA_STATS_SLOTS; ++i) if (p->slots[i].state == NEON_CAMERA_STATS_READY &&
        (oldest == NEON_CAMERA_STATS_SLOTS || p->slots[i].serial < p->slots[oldest].serial)) oldest = i;
    if (oldest == NEON_CAMERA_STATS_SLOTS) return NEON_CAMERA_NO_DATA;
    p->slots[oldest].state = NEON_CAMERA_STATS_HELD;
    *lease = (neon_camera_stats_lease_t){p->slots[oldest].serial,(uint8_t)oldest}; *out = &p->slots[oldest].snapshot;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_stats_release(neon_camera_stats_pool_t *p, neon_camera_stats_lease_t l)
{
    if (!matching(p,l)) return NEON_CAMERA_STALE;
    p->slots[l.slot].state = NEON_CAMERA_STATS_FREE; return NEON_CAMERA_OK;
}
