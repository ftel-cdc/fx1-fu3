#ifndef FPGA_NATIVE_H
#define FPGA_NATIVE_H
#include "isp/platform/fx1/fx1_isp_profile.h"
#include "isp/neon_isp_stats.h"
#include "isp/isp_3a.h"
#include "isp/isp_bin.h"
#include "isp/isp_iq_setting.h"
#include "imx274_control.h"
_Static_assert(ISP_3A_ABI_VERSION==3,"native 3A ABI");
/* Sensor feedback is IIC-acknowledged and latency-model gated; no readback proof. */
typedef struct {
 isp_package_t package;
 isp_aec_state_t ae;
 isp_awb_state_t awb;
 isp_controls_t initial, proposed, feedback;
 bool feedback_valid;
 isp_3a_debug_result_t debug;
 isp_aec_zone_stats_t aec[768];
 isp_awb_zone_stats_t rgb[768];
 uint32_t histogram[64];
 isp_stats_t stats;
 isp_frame_iq_setting_t iq;
 isp_gamma_setting_t gamma;
 isp_sharpness_setting_t sharpness;
 uint32_t calls, ae_results, awb_calls, awb_results, iq_calls, iq_results;
 uint32_t held, startup_native_gain, current_luma, source_profile, input_lines, input_gain, target, target_q16;
 int32_t startup_ei;
 uint32_t last_frame;
 uint64_t frame_sequence;
 bool ready,have_frame;
} native_state_t;
/* Gain-only SDK mapping; caller discards the scratch profile on false. */
bool native_gain_iq(native_state_t *,uint32_t analog_gain_q8,fx1_isp_profile_t *);
bool native_init(native_state_t *,fx1_isp_profile_t *);
bool native_map(native_state_t *,const neon_isp_aec_snapshot_t *,const neon_isp_awb_snapshot_t *);
bool native_process(native_state_t *,const neon_isp_aec_snapshot_t *,const neon_isp_awb_snapshot_t *,fx1_isp_profile_t *);
/* One selected frame per >=8 ingress frames; skip gaps, never replay/catch up. */
static inline bool native_due(uint32_t frame,uint32_t *anchor,bool *have)
{
 if(!*have) {*anchor=frame;*have=true;return false;}
 uint32_t delta=frame-*anchor;
 if(delta<8u || delta>=0x80000000u) return false;
 *anchor=frame;return true;
}
#endif
