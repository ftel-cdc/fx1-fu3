#ifndef VP1902_ISP_3A_H
#define VP1902_ISP_3A_H

#include <stdbool.h>
#include <stdint.h>

#include "Vp1902IspBridge.h"
#include "imx274_control.h"
#include "isp/isp_3a.h"
#include "isp/isp_bin.h"
#include "isp/isp_iq_setting.h"
#include "isp/neon_isp_stats.h"
#include "isp/platform/fx1/fx1_isp_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* Native 3A & IQ SDK state (mirrors FX1_MIPI_ISP_UART native.c + native_owner.inc) */
    isp_package_t package;
    isp_aec_state_t ae;
    isp_awb_state_t awb;
    isp_controls_t initial;
    isp_controls_t proposed;
    isp_controls_t feedback;
    bool feedback_valid;
    isp_3a_debug_result_t debug;
    isp_aec_zone_stats_t aec[256];
    isp_awb_zone_stats_t rgb[16];
    uint32_t histogram[64];
    isp_stats_t stats;
    isp_frame_iq_setting_t iq;
    isp_gamma_setting_t gamma;
    isp_sharpness_setting_t sharpness;

    /* Sensor I2C closed-loop controller */
    sensor_state_t sensor;
    uint32_t sensor_request_lines;
    uint32_t sensor_request_gain;

    /* Hardware stats bank snapshots & pinned candidate profile */
    neon_isp_stats_sample_t pair[2];
    fx1_isp_profile_t candidate;
    neon_isp_frame_identity_t retired[16];

    uint32_t retired_head;
    uint32_t anchor;
    uint32_t selected;
    uint32_t skipped;
    uint32_t invalid;
    uint32_t pair_miss;
    uint32_t fast_discard[2];
    uint32_t selected_frame;
    uint32_t selected_profile;
    uint32_t selected_context;
    uint32_t framing_fence;
    uint32_t framing_observations;
    uint32_t framing_held;
    uint32_t queued;
    uint32_t armed;
    uint32_t applied;
    uint32_t pending_id;
    uint32_t next_id;
    uint32_t applied_id;
    uint32_t applied_frame;

    uint32_t calls;
    uint32_t ae_results;
    uint32_t awb_calls;
    uint32_t awb_results;
    uint32_t iq_calls;
    uint32_t iq_results;
    uint32_t held;
    uint32_t current_luma;
    uint32_t target;
    uint32_t target_q16;
    uint32_t input_lines;
    uint32_t input_gain;
    uint32_t last_frame;
    uint64_t frame_sequence;
    uint32_t last_errors;

    bool ready;
    bool tpg_mode;
    bool have_frame;
    bool have_anchor;
    bool have_ae;
    bool have_awb;
    bool framing_guard_valid;
    bool processing;
    bool pending;
    bool paused; /* Set true during NPU inference / UART dump: fast-discards stats only */
} Vp1902Isp3a;

typedef struct {
    bool ready;
    bool tpg_mode;
    bool sensor_configured;
    uint32_t calls;
    uint32_t ae_results;
    uint32_t awb_results;
    uint32_t iq_results;
    uint32_t queued;
    uint32_t armed;
    uint32_t applied;
    uint32_t applied_id;
    uint32_t applied_frame;
    uint32_t held;
    uint32_t luma;
    uint32_t target;
    uint32_t lux_q16;
    uint32_t cct_kelvin;
    uint32_t wb_red_q8;
    uint32_t wb_green_q8;
    uint32_t wb_blue_q8;
    uint32_t sensor_lines;
    uint32_t sensor_gain_q8;
    uint32_t sensor_shr;
    uint32_t sensor_pgc;
    uint32_t sensor_dgain;
    uint32_t sensor_writes_ok;
    uint32_t sensor_writes_err;
    /* Active ISP IQ block summary (matches FX1_MIPI_ISP_UART) */
    uint8_t  blc_en;
    uint8_t  blc_range_scale;
    uint16_t blc_pedestal;
    uint16_t blc_ofs[4];
    uint8_t  wb_en;
    uint8_t  nr_en;
    uint8_t  nr_mode;
    uint8_t  nr_levels;
    uint8_t  nr_median;
    uint16_t nr_blend_q8;
    uint16_t nr_scale_q8;
    uint16_t nr_l1_ll;
    uint16_t nr_l2_ll;
    uint16_t nr_l3_ll;
    uint8_t  cnf_en;
    uint8_t  cnf_mas_valid;
    uint8_t  cnf_radius;
    uint16_t cnf_gf_eps;
    uint16_t cnf_blend_q8;
    uint8_t  ee_en;
    uint8_t  ee_act_en;
    uint8_t  ee_con_en;
    uint8_t  ee_rad_en;
    uint16_t ee_alpha_q15;
    uint16_t ee_beta_q15;
    uint8_t  ee_clamp_pos;
    uint8_t  ee_clamp_neg;
    uint8_t  ccm_en;
    uint8_t  lsc_en;
    uint8_t  gamma_en;
    uint8_t  gtm_en;
    uint8_t  bpc_en;
} Vp1902Isp3aStatus;

/* Decodes embedded IMX274 sensormodule + tuning binaries, populates startup IQ
 * (WB, BLC, 2DNR L1/L2/L3, CNF Rev3 MAS, Sharpness/EE, BPC, CCM, LSC, Gamma, GTM, CSC, Demosaic)
 * into profile (CH2-only: y_stride=0, uv_stride=0) and enables AEC+AWB 16x16 stats (engines=3).
 * Returns true on success. */
bool vp1902_isp_3a_init(Vp1902Isp3a *ctx, fx1_isp_profile_t *profile, bool use_tpg);

/* Boots the IMX274 closed-loop sensor controller with quantized startup exposure/gain.
 * Call right after ISP ingress_ready and IMX274 continuous stream-on (skip in TPG mode). */
bool vp1902_isp_3a_boot_sensor(Vp1902Isp3a *ctx, Vp1902IspBridge *br, const sensor_io_t *io);

/* Observation callback registered on Vp1902IspPort.on_observation. */
void vp1902_isp_3a_on_observation(Vp1902Isp3a *ctx, Vp1902IspBridge *br,
                                  const neon_isp_session_observation_t *o);

/* Drains hardware AEC/AWB stats banks (safe to call anytime; fast-discards when paused). */
void vp1902_isp_3a_drain(Vp1902Isp3a *ctx, Vp1902IspBridge *br);

/* Runs AEC -> AWB -> IQ (WB/BLC/2DNR/CNF/EE/CCM/LSC/Gamma) + IMX274 I2C + ISP profile apply
 * when a matched retired (AEC, AWB) pair is ready and not paused. Call in idle/between frames. */
void vp1902_isp_3a_worker(Vp1902Isp3a *ctx, Vp1902IspBridge *br);

/* Pauses heavy 3A math during NPU inference or binary UART transfer (keeps stats banks drained). */
void vp1902_isp_3a_set_paused(Vp1902Isp3a *ctx, bool paused);

/* Captures full live 3A + active ISP IQ block status (AWB, WB, BLC, 2DNR, CNF, Sharpness/EE). */
void vp1902_isp_3a_get_status(const Vp1902Isp3a *ctx, const fx1_isp_profile_t *active,
                              Vp1902Isp3aStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_ISP_3A_H */
