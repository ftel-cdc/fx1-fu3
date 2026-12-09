#include "test_common.h"
#include "neon_camera_profiles.h"
#include <string.h>
static neon_camera_profile_pool_t pool;
static void immutable_payload_and_refs(void)
{
    uint32_t data=123;
    neon_isp_session_profile_t p={&data,sizeof(data),7},view;
    neon_camera_profile_lease_t leases[NEON_CAMERA_PROFILE_SLOTS],extra;
    for (unsigned i=0;i<NEON_CAMERA_PROFILE_SLOTS;++i) CHECK_EQ(neon_camera_profile_stage(&pool,&p,&leases[i]),NEON_CAMERA_OK);
    data=456;
    CHECK_EQ(neon_camera_profile_stage(&pool,&p,&extra),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_profile_view(&pool,leases[0],&view),NEON_CAMERA_OK);
    CHECK_EQ(*(const uint32_t *)view.data,123); CHECK_EQ(view.id,7);
    CHECK_EQ(neon_camera_profile_retain(&pool,leases[0]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_profile_release(&pool,leases[0]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_profile_stage(&pool,&p,&extra),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_profile_release(&pool,leases[0]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_profile_stage(&pool,&p,&extra),NEON_CAMERA_OK);
    CHECK_EQ(extra.slot,leases[0].slot); CHECK(extra.serial!=leases[0].serial);
    CHECK_EQ(neon_camera_profile_release(&pool,leases[0]),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_profile_view(&pool,extra,&view),NEON_CAMERA_OK);
    CHECK_EQ(*(const uint32_t *)view.data,456);
    for (unsigned i=1;i<NEON_CAMERA_PROFILE_SLOTS;++i) CHECK_EQ(neon_camera_profile_release(&pool,leases[i]),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_profile_release(&pool,extra),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_profile_release(&pool,extra),NEON_CAMERA_STALE);
    for (unsigned i=0;i<100;++i) {
        CHECK_EQ(neon_camera_profile_stage(&pool,&p,&extra),NEON_CAMERA_OK);
        CHECK_EQ(neon_camera_profile_release(&pool,extra),NEON_CAMERA_OK);
    }
    p.bytes=NEON_CAMERA_PROFILE_BYTES+1;
    CHECK_EQ(neon_camera_profile_stage(&pool,&p,&extra),NEON_CAMERA_INVALID);
}
int main(void) { RUN(immutable_payload_and_refs); return TEST_REPORT(); }
