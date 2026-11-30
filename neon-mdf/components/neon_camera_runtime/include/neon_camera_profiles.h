#ifndef NEON_CAMERA_PROFILES_H
#define NEON_CAMERA_PROFILES_H
#include "isp/neon_isp_session.h"
/* RAM payload pool, unrelated to .bin storage, algorithm workspace, hardware
 * banks or resident/table pins. This bound supports the current scalar backend;
 * a future delivered full IQ ABI must qualify its maximum payload separately. */
#define NEON_CAMERA_PROFILE_SLOTS 14u /* 8 trace + 4 live outputs + active + pending */
#define NEON_CAMERA_PROFILE_BYTES 4096u
typedef struct { uint64_t serial; uint8_t slot; } neon_camera_profile_lease_t;
typedef struct {
    uint64_t serial;
    struct {
        uint64_t serial;
        uint32_t refs, id;
        size_t bytes;
        bool applied, exact;
        uint64_t generation;
        uint32_t applied_frame, association_anchor, target;
        _Alignas(max_align_t) unsigned char payload[NEON_CAMERA_PROFILE_BYTES];
    } slots[NEON_CAMERA_PROFILE_SLOTS];
} neon_camera_profile_pool_t;
/* Fixed zero-initialized storage. stage copies a complete immutable payload;
 * rejected operations transfer no reference. Retain for every asynchronous user.
 * Release only with that user's lifetime evidence, never on timeout. */
neon_camera_result_t neon_camera_profile_stage(neon_camera_profile_pool_t *, const neon_isp_session_profile_t *, neon_camera_profile_lease_t *);
neon_camera_result_t neon_camera_profile_view(const neon_camera_profile_pool_t *, neon_camera_profile_lease_t, neon_isp_session_profile_t *);
neon_camera_result_t neon_camera_profile_associate(const neon_camera_profile_pool_t *, uint64_t generation,
    uint32_t ingress_frame, uint32_t profile_id, neon_camera_profile_lease_t *);
neon_camera_result_t neon_camera_profile_retain(neon_camera_profile_pool_t *, neon_camera_profile_lease_t);
neon_camera_result_t neon_camera_profile_release(neon_camera_profile_pool_t *, neon_camera_profile_lease_t);
#endif
