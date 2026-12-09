#include "fx1_isp_profile_txn.h"
#include "fx1_isp_iq_loader.h"
#include "fx1_isp/fx1_isp_csr.h"
#include <string.h>
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
static uint32_t rd(fx1_isp_backend_t *b, uint32_t r) { return b->port.io.read(b->port.io.user, r); }
static void wr(fx1_isp_backend_t *b, uint32_t r, uint32_t v) { b->port.io.write(b->port.io.user, r, v); }
static void barrier(fx1_isp_backend_t *b) { b->port.io.barrier(b->port.io.user); }
/* BUSY includes the seal itself. Only a sealed, otherwise unowned bank
 * may bypass BUSY for UNSEAL; unexplained BUSY remains protected. */
static bool protected_bank(uint32_t s, unsigned bank)
{
    uint32_t valid = bank ? M(TUNE_STATUS_BANK1_VALID) : M(TUNE_STATUS_BANK0_VALID);
    uint32_t busy = bank ? M(TUNE_STATUS_BANK1_BUSY) : M(TUNE_STATUS_BANK0_BUSY);
    uint32_t pins = bank ? M(TUNE_STATUS_BANK1_PENDING) | M(TUNE_STATUS_BANK1_REFERENCED)
                         : M(TUNE_STATUS_BANK0_PENDING) | M(TUNE_STATUS_BANK0_REFERENCED);
    return (s & (M(TUNE_STATUS_PENDING) | M(TUNE_STATUS_CHECK_BUSY) | pins)) ||
        ((s & M(TUNE_STATUS_ACTIVE_VALID)) && (s & M(TUNE_STATUS_ACTIVE_BANK)) == bank) ||
        ((s & busy) && !(s & valid));
}
static neon_camera_result_t init_load(fx1_isp_backend_t *b)
{
    if (rd(b,R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_PREP_BUSY)) return NEON_CAMERA_PENDING;
    if (rd(b,R(LSC_ERROR))) return NEON_CAMERA_HW_ERROR;
    wr(b, R(TUNE_CMD), M(TUNE_CMD_INIT)); barrier(b);
    if (rd(b, R(TUNE_ERROR)) || rd(b,R(LSC_ERROR))) return NEON_CAMERA_HW_ERROR;
    b->phase = FX1_PROFILE_SCALARS;
    neon_camera_result_t r = fx1_isp_iq_load(b);
    if (r == NEON_CAMERA_OK) b->phase = FX1_PROFILE_TABLES;
    return r == NEON_CAMERA_OK ? NEON_CAMERA_PENDING : r;
}
bool fx1_isp_profile_valid(const neon_isp_session_profile_t *p)
{
    if (!p || !p->data || p->bytes != sizeof(fx1_isp_profile_t) ||
        (uintptr_t)p->data % _Alignof(fx1_isp_profile_t)) return false;
    return fx1_isp_iq_valid(p->data);
}
neon_camera_result_t fx1_isp_profile_queue(fx1_isp_backend_t *b, const neon_isp_session_transaction_t *t)
{
    if (!fx1_isp_profile_valid(&t->profile) || !fx1_isp_iq_geometry(t->profile.data,&b->config)) return NEON_CAMERA_UNSUPPORTED;
    uint32_t caps=fx1_isp_iq_caps(t->profile.data);
    if((b->capabilities&caps)!=caps) return NEON_CAMERA_UNSUPPORTED;
    if (b->phase || b->stopping || b->faulted) return NEON_CAMERA_BUSY;
    uint32_t s = rd(b, R(TUNE_STATUS));
    if (s & (M(TUNE_STATUS_PENDING) | M(TUNE_STATUS_CHECK_BUSY))) return NEON_CAMERA_BUSY;
    if (t->mode != NEON_ISP_APPLY_NEXT && t->mode != NEON_ISP_APPLY_EXACT) return NEON_CAMERA_INVALID;
    if (t->mode == NEON_ISP_APPLY_EXACT) {
        uint32_t d = t->target_frame - rd(b, R(TUNE_NEXT_FRAME));
        if (d >= UINT32_C(0x80000000) || (!(s & M(TUNE_STATUS_ACTIVE_VALID)) && d))
            return NEON_CAMERA_INVALID;
    }
    b->bank = (uint8_t)((s & M(TUNE_STATUS_ACTIVE_VALID)) ? (s & 1u) ^ 1u : 0u);
    if (protected_bank(s, b->bank)) return NEON_CAMERA_BUSY;
    b->transaction = *t;
    b->phase = FX1_PROFILE_LOAD;
    return NEON_CAMERA_PENDING;
}
neon_camera_result_t fx1_isp_profile_progress(fx1_isp_backend_t *b, neon_isp_session_observation_t *o)
{
    uint32_t s = rd(b, R(TUNE_STATUS));
    if (s & M(TUNE_STATUS_CHECK_BUSY)) return NEON_CAMERA_PENDING;
    if (rd(b, R(TUNE_ERROR))) return NEON_CAMERA_HW_ERROR;
    switch (b->phase) {
    case FX1_PROFILE_IDLE: return NEON_CAMERA_NO_DATA;
    case FX1_PROFILE_LOAD:
        /* Recheck at mutation time; queue acceptance is not an unlock. */
        if (protected_bank(s, b->bank)) return NEON_CAMERA_BUSY;
        wr(b, R(TUNE_BANK), b->bank);
        if (s & (b->bank ? M(TUNE_STATUS_BANK1_VALID) : M(TUNE_STATUS_BANK0_VALID))) {
            wr(b, R(TUNE_CMD), M(TUNE_CMD_UNSEAL)); barrier(b);
            b->phase = FX1_PROFILE_UNSEAL;
            return NEON_CAMERA_PENDING;
        }
        /* Editable status proves there is no seal or frame/pending owner.
         * This releases this bank's software pin only, never another bank's.
         * Hardware live references are still enforced by the resident loaders. */
        b->bank_resident_valid[b->bank] = false;
        return init_load(b);
    case FX1_PROFILE_UNSEAL:
        /* CHECK_BUSY/error were checked above. A rejected or ineffective
         * command must preserve the bank's resident ownership. */
        if (protected_bank(s, b->bank) ||
            (s & (b->bank ? M(TUNE_STATUS_BANK1_VALID) | M(TUNE_STATUS_BANK1_BUSY)
                         : M(TUNE_STATUS_BANK0_VALID) | M(TUNE_STATUS_BANK0_BUSY))))
            return NEON_CAMERA_HW_ERROR;
        b->bank_resident_valid[b->bank] = false;
        wr(b, R(TUNE_BANK), b->bank);
        return init_load(b);
    case FX1_PROFILE_SCALARS: {
        neon_camera_result_t loaded = fx1_isp_iq_load(b);
        if (loaded != NEON_CAMERA_OK) return loaded;
        b->phase = FX1_PROFILE_TABLES;
        return NEON_CAMERA_PENDING;
    }
    case FX1_PROFILE_TABLES: {
        neon_camera_result_t tables=fx1_isp_iq_tables(b);
        if(tables!=NEON_CAMERA_OK) return tables;
        barrier(b);
        if (rd(b, R(TUNE_ERROR))) return NEON_CAMERA_HW_ERROR;
        wr(b, R(TUNE_CMD), M(TUNE_CMD_SEAL)); barrier(b);
        b->phase = FX1_PROFILE_SEAL;
        return NEON_CAMERA_PENDING;
    }
    case FX1_PROFILE_SEAL:
        if (!(s & (b->bank ? M(TUNE_STATUS_BANK1_VALID) : M(TUNE_STATUS_BANK0_VALID))))
            return NEON_CAMERA_HW_ERROR;
        b->phase = FX1_PROFILE_APPLY;
        return NEON_CAMERA_PENDING;
    case FX1_PROFILE_APPLY: {
        uint32_t cmd = M(TUNE_CMD_APPLY);
        /* Hardware performs the final acceptance check; this second precheck
         * avoids emitting a known missed/ambiguous exact request. */
        if (b->transaction.mode == NEON_ISP_APPLY_EXACT) {
            uint32_t d = b->transaction.target_frame - rd(b, R(TUNE_NEXT_FRAME));
            if (d >= UINT32_C(0x80000000) || (!(s & M(TUNE_STATUS_ACTIVE_VALID)) && d))
                return NEON_CAMERA_HW_ERROR;
            wr(b, R(TUNE_APPLY_FRAME), b->transaction.target_frame);
            cmd |= M(TUNE_CMD_EXACT);
        }
        wr(b, R(TUNE_BANK), b->bank);
        wr(b, R(TUNE_CMD), cmd); barrier(b);
        if (rd(b, R(TUNE_ERROR))) return NEON_CAMERA_HW_ERROR;
        s = rd(b, R(TUNE_STATUS));
        /* Admission can win before readback. Either PENDING or the matching
         * activation proves the command was accepted; an empty status does not. */
        if (!(s & M(TUNE_STATUS_PENDING)) &&
            (!(s & M(TUNE_STATUS_ACTIVE_VALID)) || (s & M(TUNE_STATUS_ACTIVE_BANK)) != b->bank ||
             rd(b, R(TUNE_ACTIVE_ID)) != b->transaction.profile.id)) return NEON_CAMERA_HW_ERROR;
        o->flags |= NEON_ISP_OBS_APPLY_ARMED;
        b->phase = FX1_PROFILE_WAIT;
        return NEON_CAMERA_PENDING;
    }
    case FX1_PROFILE_WAIT:
        if (s & M(TUNE_STATUS_PENDING)) return NEON_CAMERA_PENDING;
        if (!(s & M(TUNE_STATUS_ACTIVE_VALID)) || (s & 1u) != b->bank ||
            rd(b, R(TUNE_ACTIVE_ID)) != b->transaction.profile.id) return NEON_CAMERA_HW_ERROR;
        o->flags |= NEON_ISP_OBS_APPLIED;
        o->applied_id = rd(b, R(TUNE_ACTIVE_ID));
        o->applied_frame = rd(b, R(TUNE_ACTIVE_FRAME));
        b->phase = FX1_PROFILE_IDLE;
        return NEON_CAMERA_OK;
    default: return NEON_CAMERA_PENDING;
    }
}
