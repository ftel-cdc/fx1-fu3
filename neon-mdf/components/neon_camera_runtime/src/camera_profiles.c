#include "neon_camera_profiles.h"
#include <string.h>
static bool live(const neon_camera_profile_pool_t *p, neon_camera_profile_lease_t l)
{ return p && l.slot < NEON_CAMERA_PROFILE_SLOTS && l.serial && p->slots[l.slot].refs && p->slots[l.slot].serial == l.serial; }
neon_camera_result_t neon_camera_profile_reserve(neon_camera_profile_pool_t *p,size_t bytes,uint32_t id,neon_camera_profile_lease_t *out,void **data)
{
    if (!p || !out || !data || !bytes || bytes > NEON_CAMERA_PROFILE_BYTES || p->serial == UINT64_MAX) return NEON_CAMERA_INVALID;
    for (uint8_t i = 0; i < NEON_CAMERA_PROFILE_SLOTS; ++i) if (!p->slots[i].refs) {
        p->slots[i].serial = ++p->serial; p->slots[i].refs = 1;
        p->slots[i].id = id; p->slots[i].bytes = bytes;
        p->slots[i].applied = false; p->slots[i].generation = 0;
        *out = (neon_camera_profile_lease_t){p->serial, i}; *data=p->slots[i].payload;return NEON_CAMERA_OK;
    }
    return NEON_CAMERA_BUSY;
}
neon_camera_result_t neon_camera_profile_stage(neon_camera_profile_pool_t *p,const neon_isp_session_profile_t *v,neon_camera_profile_lease_t *out)
{
    if(!v || !v->data) return NEON_CAMERA_INVALID;
    void *data;
    neon_camera_result_t r=neon_camera_profile_reserve(p,v->bytes,v->id,out,&data);
    if(r==NEON_CAMERA_OK) memmove(data,v->data,v->bytes);
    return r;
}
neon_camera_result_t neon_camera_profile_view(const neon_camera_profile_pool_t *p, neon_camera_profile_lease_t l, neon_isp_session_profile_t *out)
{
    if (!out) return NEON_CAMERA_INVALID;
    if (!live(p,l)) return NEON_CAMERA_STALE;
    *out = (neon_isp_session_profile_t){p->slots[l.slot].payload,p->slots[l.slot].bytes,p->slots[l.slot].id};
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_profile_associate(const neon_camera_profile_pool_t *p, uint64_t generation,
    uint32_t frame, uint32_t id, neon_camera_profile_lease_t *out)
{
    if (!p || !generation || !out) return NEON_CAMERA_INVALID;
    unsigned selected = NEON_CAMERA_PROFILE_SLOTS;
    for (unsigned i = 0; i < NEON_CAMERA_PROFILE_SLOTS; ++i) if (p->slots[i].refs && p->slots[i].applied &&
        p->slots[i].generation == generation && frame - p->slots[i].association_anchor < 0x80000000u &&
        (selected == NEON_CAMERA_PROFILE_SLOTS || p->slots[i].serial > p->slots[selected].serial)) selected = i;
    if (selected == NEON_CAMERA_PROFILE_SLOTS || p->slots[selected].id != id) return NEON_CAMERA_NO_DATA;
    *out = (neon_camera_profile_lease_t){p->slots[selected].serial,(uint8_t)selected}; return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_profile_retain(neon_camera_profile_pool_t *p, neon_camera_profile_lease_t l)
{
    if (!live(p,l)) return NEON_CAMERA_STALE;
    if (p->slots[l.slot].refs == UINT32_MAX) return NEON_CAMERA_BUSY;
    ++p->slots[l.slot].refs; return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_profile_release(neon_camera_profile_pool_t *p, neon_camera_profile_lease_t l)
{
    if (!live(p,l)) return NEON_CAMERA_STALE;
    --p->slots[l.slot].refs; return NEON_CAMERA_OK;
}

/* Runtime ends only the backend payload borrow. Hardware table/bank protection
 * is enforced independently by the MAS backend. */
#include "camera_internal.h"
void camera_pending_release(neon_camera_session_t *s)
{
    if (s->pending_payload_live) {
        (void)neon_camera_profile_release(&s->profiles, s->pending_payload);
        s->pending_payload_live = false;
        s->pending.profile.data = NULL;
    }
}
