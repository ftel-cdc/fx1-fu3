#include "camera_internal.h"
neon_camera_result_t neon_camera_target_validate(neon_isp_apply_mode_t mode, uint32_t target, uint32_t next, bool active)
{
    uint32_t d = target - next;
    if (mode == NEON_ISP_APPLY_NEXT) return NEON_CAMERA_OK;
    if (mode != NEON_ISP_APPLY_EXACT || d >= UINT32_C(0x80000000) || (!active && d))
        return NEON_CAMERA_INVALID;
    return NEON_CAMERA_OK;
}
neon_camera_result_t neon_camera_session_apply_staged(neon_camera_session_t *s,neon_camera_profile_lease_t lease,
    neon_isp_apply_mode_t mode,uint32_t target,uint32_t next)
{
    if(!s) return NEON_CAMERA_INVALID;
    if(s->status.state!=NEON_CAMERA_RUNNING || s->status.profile_pending) return NEON_CAMERA_BUSY;
    neon_camera_result_t r=neon_camera_target_validate(mode,target,next,true);
    if(r!=NEON_CAMERA_OK) return r;
    neon_isp_session_transaction_t copied={.mode=mode,.target_frame=target};
    r=neon_camera_profile_view(&s->profiles,lease,&copied.profile);
    if(r!=NEON_CAMERA_OK) return r;
    r=s->config.backend->apply(s->config.device,&copied);
    if(r==NEON_CAMERA_OK || r==NEON_CAMERA_PENDING || r==NEON_CAMERA_HW_ERROR || r==NEON_CAMERA_TIMEOUT) {
        s->pending=copied;s->pending_payload=lease;s->pending_payload_live=true;s->status.profile_pending=true;
        s->status.profile_progress=NEON_CAMERA_PROFILE_PREPARING;
        s->status.profile_serial=lease.serial;s->status.profile_id=copied.profile.id;
        s->status.profile_applied_frame=0;
        return (r==NEON_CAMERA_OK || r==NEON_CAMERA_PENDING)?NEON_CAMERA_PENDING:camera_fail(s,r);
    }
    return r;
}
neon_camera_result_t neon_camera_session_apply(neon_camera_session_t *s,const neon_isp_session_transaction_t *t,uint32_t next)
{
    if(!s || !t || !t->profile.data || !t->profile.bytes) return NEON_CAMERA_INVALID;
    if(s->status.state!=NEON_CAMERA_RUNNING || s->status.profile_pending) return NEON_CAMERA_BUSY;
    neon_camera_result_t r=neon_camera_target_validate(t->mode,t->target_frame,next,true);
    if(r!=NEON_CAMERA_OK) return r;
    neon_camera_profile_lease_t lease;
    r=neon_camera_profile_stage(&s->profiles,&t->profile,&lease);
    if(r!=NEON_CAMERA_OK) return r;
    r=neon_camera_session_apply_staged(s,lease,t->mode,t->target_frame,next);
    if(r!=NEON_CAMERA_PENDING && r!=NEON_CAMERA_HW_ERROR && r!=NEON_CAMERA_TIMEOUT)
        (void)neon_camera_profile_release(&s->profiles,lease);
    return r;
}
