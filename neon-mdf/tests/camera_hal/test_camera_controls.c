#include "test_common.h"
#include "neon_camera_controls.h"
static void accepted_is_not_effective(void)
{
    neon_camera_control_history_t history={0}; uint64_t serial;
    neon_camera_control_frame_t source={.generation=1,.recovery_epoch=2,.source_sequence=100,.ingress_frame=9,.ingress_valid=true};
    neon_camera_controls_t proposal={.valid=3,.exposure_lines=100,.analogue_gain_q8=512};
    CHECK_EQ(neon_camera_control_propose(&history,&source,&proposal,&serial),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_accept(&history,serial,3,0),NEON_CAMERA_OK);
    neon_camera_control_record_t record;
    CHECK_EQ(neon_camera_control_get(&history,serial,&record),NEON_CAMERA_OK);
    CHECK_EQ(record.effective.valid,0); CHECK(!record.effective_observed);
    CHECK_EQ(neon_camera_control_release(&history,serial),NEON_CAMERA_BUSY);
    source.source_sequence=103; source.ingress_frame=77; /* measured source and ingress are distinct */
    neon_camera_controls_t observation={.valid=1,.exposure_lines=98};
    source.recovery_epoch=3;
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_STALE);
    source.recovery_epoch=2;
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_release(&history,serial),NEON_CAMERA_BUSY);
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_STALE);
    observation=(neon_camera_controls_t){.valid=2,.analogue_gain_q8=500};
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_get(&history,serial,&record),NEON_CAMERA_OK);
    CHECK_EQ(record.proposed.exposure_lines,100); CHECK_EQ(record.effective.exposure_lines,98);
    CHECK_EQ(record.proposed.analogue_gain_q8,512); CHECK_EQ(record.effective.analogue_gain_q8,500);
    CHECK_EQ(record.effective_frame.source_sequence,103); CHECK_EQ(record.effective_frame.ingress_frame,77);
    CHECK_EQ(neon_camera_control_release(&history,serial),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_get(&history,serial,&record),NEON_CAMERA_STALE);
    CHECK_EQ(neon_camera_control_propose(&history,&source,&proposal,&serial),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_accept(&history,serial,1,-5),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_get(&history,serial,&record),NEON_CAMERA_OK);
    CHECK_EQ(record.accepted,1); CHECK_EQ(record.rejected,2); CHECK_EQ(record.driver_error,-5); CHECK_EQ(record.effective.valid,0);
    CHECK_EQ(neon_camera_control_propose(&history,&source,&proposal,&serial),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_accept(&history,serial,3,0),NEON_CAMERA_OK);
    source.source_sequence=110; observation=(neon_camera_controls_t){.valid=1,.exposure_lines=99};
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_OK);
    source.source_sequence=111; source.ingress_frame=88;
    observation=(neon_camera_controls_t){.valid=2,.analogue_gain_q8=490};
    CHECK_EQ(neon_camera_control_observe(&history,serial,&source,&observation),NEON_CAMERA_OK);
    CHECK_EQ(neon_camera_control_get(&history,serial,&record),NEON_CAMERA_OK);
    CHECK_EQ(record.observed,3); CHECK_EQ(record.effective.valid,2); CHECK_EQ(record.effective.exposure_lines,0);
    CHECK_EQ(record.field_frame[0].source_sequence,110); CHECK_EQ(record.field_value[0],99);
    CHECK_EQ(record.field_frame[1].source_sequence,111); CHECK_EQ(record.field_value[1],490);
    CHECK_EQ(neon_camera_control_release(&history,serial),NEON_CAMERA_OK);
}
int main(void) { RUN(accepted_is_not_effective); return TEST_REPORT(); }
