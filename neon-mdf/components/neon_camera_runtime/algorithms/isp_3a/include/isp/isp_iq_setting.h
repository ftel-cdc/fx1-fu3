#ifndef ISP_IQ_SETTING_H
#define ISP_IQ_SETTING_H

#include "isp_bin.h"
#include "isp_iq_interpolation.h"

/* Schema-4 per-frame IQ result, independent of FTEL register addresses.
 * BLC revision 3 selects/interpolates eight gain regions. CCM revision 2
 * selects or interpolates matrix/offset profiles using frame trigger context. */
typedef struct {
    uint8_t blc_bank;
    uint8_t blc_range_scale_enable;
    uint8_t blc_schema_revision;
    uint8_t blc_enable;
    uint8_t blc_profile_index; /* Lower region index when blending. */
    uint16_t blc_shared_pedestal;
    uint16_t blc_offset[4]; /* R/Gr/Gb/B, unsigned RAW12 channel trims. */
    uint32_t blc_scale_q16[4]; /* R/Gr/Gb/B, UQ2.16; 0x10000 = 1.0, no rescale. */
    uint8_t ccm_enable;
    uint16_t ccm_profile_id; /* 0xffff means the output blends profiles. */
    uint16_t wb_gain_q8[3]; /* R/G/B, 256 = 1x; green is fixed at unity. */
    int16_t ccm_matrix_q3_9[9];
    int16_t ccm_offset_q3_9[3]; /* Signed Q3.9 CCM coefficients and offsets. */
} isp_frame_iq_setting_t;

/* Validate BLC wire data and fill only BLC fields of out. Revision 3 holds
 * values within authored gain intervals and interpolates between them. Each
 * interval has one constant CCT leaf, so CCT selection folds to that leaf.
 * Gain is runtime Q8; 0 selects the first region for stopped initialization.
 * Revisions 1/2 retain their legacy discrete behavior. */
isp_status_t isp_iq_blc_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8,
                               isp_frame_iq_setting_t *out);

/* Validate resident LSC revision 1 or software mesh dictionary / Lux-CCT
 * tree revision 2, including every mesh point and inactive trigger leaf. */
isp_status_t isp_iq_lsc_validate(const isp_pipeline_block_view_t *block);

typedef struct {
    uint8_t enabled, nx, ny;
    uint32_t strength_q16;
    uint16_t mesh_id[4]; /* CCT left/right for Lux left/right. */
    uint32_t cct_weight_q16[2], lux_weight_q16;
} isp_lsc_setting_t;

/* Resolve software meshes from Lux/CCT without allocating a mesh-sized buffer.
 * Missing Lux uses the first Lux region; missing CCT uses the first mesh.
 * coefficient() evaluates one R/Gr/Gb/B interleaved gain for HAL upload. */
isp_status_t isp_iq_lsc_setting(const isp_pipeline_block_view_t *block,
    const isp_iq_trigger_context_t *triggers, isp_lsc_setting_t *out);
isp_status_t isp_iq_lsc_coefficient(const isp_pipeline_block_view_t *block,
    const isp_lsc_setting_t *setting, uint32_t index, uint32_t *coefficient_q18);

typedef struct {
    uint8_t enabled;
    uint16_t curve[256]; /* Shared R/G/B values ready for the target LUT. */
} isp_gamma_setting_t;

/* Pure calculation, no MMIO. Validate the full block, then resolve Lux Index
 * followed by CCT. Interpolate in gaps and clamp outside the authored regions.
 * Missing Lux uses the first Lux region with the supplied CCT; missing CCT
 * selects the first curve. Revision 1 is a fixed shared LUT;
 * revision 2 carries the compiler-generated curve dictionary and trigger tree.
 * Output is untouched on error. Hardware loading requires an idle pipeline. */
isp_status_t isp_iq_gamma_setting(const isp_pipeline_block_view_t *block,
                                 const isp_iq_trigger_context_t *triggers,
                                 isp_gamma_setting_t *out);

typedef struct {
    uint8_t enabled, color_threshold_enable, factory_enable, profile_index;
    /* Shared K/FLOOR, green K/FLOOR, RB K/FLOOR. K codes have 8 fraction bits. */
    uint16_t threshold[6];
    uint16_t factory_count;
    const uint8_t *factory_coordinates; /* Borrowed LE u16 x,y records. */
} isp_bpc_setting_t;

/* Validate the complete factory map and all profiles. Revision 4 holds values
 * within gain intervals and blends gaps; each has one constant CCT leaf.
 * Revision 3 retains discrete gain points. Gain 0 uses the first profile.
 * Coordinates must be unique, in raster order, and inside the active frame. */
isp_status_t isp_iq_bpc_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8,
                               uint32_t width, uint32_t height,
                               isp_bpc_setting_t *out);

typedef struct {
    uint8_t enabled, profile_index; /* Lower gain region when blending. */
    uint16_t chroma_threshold, luma_threshold, chroma_blend_q8;
    uint8_t mas_valid, radius; /* Revision 3 guided-filter controls. */
    uint16_t epsilon, blend_weight_q8;
} isp_cnf_setting_t;

/* Revision 3 carries MAS epsilon/radius/blend; radius selects the nearest region.
 * Revision 2 holds legacy thresholds inside gain intervals, blends gaps and clamps the
 * endpoints. One shared CCT leaf per interval. Validate the complete block;
 * gain 0 selects the first interval. Revision 1 remains a fixed threshold pair. */
isp_status_t isp_iq_cnf_setting(const isp_pipeline_block_view_t *block,
                               uint32_t analog_gain_q8, isp_cnf_setting_t *out);

typedef struct {
    uint8_t enabled, mode, median_prefilter_enabled, profile_index;
    uint16_t manual_variance, variance_scale_q8, variance_min, variance_max;
    uint8_t levels; /* Revision 3: 1..3, nearest region; legacy defaults to 3. */
    uint16_t subband_scale_q8[4]; /* Level 1: LL, LH, HL, HH. */
    uint16_t subband_l2_scale_q8[4], subband_l3_scale_q8[4];
    uint16_t blend_q8, seed_variance, variance_curve[17];
} isp_noise_setting_t;

/* Revision 3 adds nearest-region levels and interpolated L2/L3 scales.
 * Revision 2: eight gain intervals, each with one constant CCT leaf. Numeric
 * values blend across gaps; median uses the nearest region (upper at midpoint).
 * Mode is global. Validate every region, including inactive mode inputs.
 * Gain 0 selects the first interval. Revision 1 retains legacy defaults.
 * This pure selector does not program or activate a hardware profile. */
isp_status_t isp_iq_noise_setting(const isp_pipeline_block_view_t *block,
                                 uint32_t analog_gain_q8, isp_noise_setting_t *out);

typedef struct {
    uint8_t enabled, profile_index, resident_profile;
    uint8_t activity_enable, contrast_enable, radial_enable;
    uint8_t clamp_pos, clamp_neg;
    uint16_t alpha_q15, beta_q15, radial_center_x2[2], radial_gain_q15[4];
    uint32_t radial_r2_thresholds[3];
    uint16_t activity_lut_q15[64], luma_lut_q15[64];
    uint16_t contrast_pos_lut_q15[32], contrast_neg_lut_q15[32];
} isp_sharpness_setting_t;

/* Revision 2: eight independent gain/CCT profiles; interpolate numeric values
 * in gain gaps and select tuning flags from the nearer region (upper at tie).
 * Radial interpolation is performed on compiled doubled/squared coordinates.
 * Software profiles load into resident 0; revision 1 retains its default slot.
 * Validate all profiles and radial centers against the pre-resizer frame.
 * Gain 0 selects the first interval. This does not activate a hardware slot. */
isp_status_t isp_iq_sharpness_setting(const isp_pipeline_block_view_t *block,
                                     uint32_t analog_gain_q8,
                                     uint32_t width, uint32_t height,
                                     isp_sharpness_setting_t *out);

/* Revisions below contain compiler-folded constant Lux/CCT leaves. There is
 * no trigger tree on wire; selection at any trigger returns the same values.
 * All selectors validate exact size/revision and leave output untouched on error. */
typedef struct {
    uint8_t enabled, manual, roi_log2;
    uint16_t key_q8, lwhite_q8, ratio_q8[65];
} isp_gtm_setting_t;
typedef struct { uint8_t enabled; uint16_t gain_q8; } isp_dg_setting_t;
typedef struct { uint8_t enabled; uint16_t gain_q8[3]; } isp_wb_setting_t;
isp_status_t isp_iq_wb_setting(const isp_pipeline_block_view_t *, isp_wb_setting_t *);
/* Coordinates belong to the borrowed validated BPC setting. */
isp_status_t isp_iq_bpc_coordinate(const isp_bpc_setting_t *, uint32_t index,
                                  uint16_t *x, uint16_t *y);
typedef struct {
    uint8_t standard, full_range, look_enabled;
    uint16_t contrast_q8;
    int16_t brightness;
    int32_t chroma_matrix_q14[4];
} isp_csc_setting_t;
typedef struct { uint16_t width, height, green_margin, rb_margin; } isp_demosaic_setting_t;
typedef struct {
    uint8_t bpp, bayer_pattern, packing, rotation, flip;
    uint16_t width, height, crop[4]; /* left, right, top, bottom */
    uint32_t stride_bytes;
} isp_input_setting_t;
isp_status_t isp_iq_gtm_setting(const isp_pipeline_block_view_t *, isp_gtm_setting_t *);
isp_status_t isp_iq_dg_setting(const isp_pipeline_block_view_t *, isp_dg_setting_t *);
isp_status_t isp_iq_csc_setting(const isp_pipeline_block_view_t *, isp_csc_setting_t *);
isp_status_t isp_iq_demosaic_setting(const isp_pipeline_block_view_t *, isp_demosaic_setting_t *);
isp_status_t isp_iq_input_setting(const isp_pipeline_block_view_t *, isp_input_setting_t *);

/* Pure calculation: validate the required block views and select one frame's
 * settings. Input gains must be nonzero Q8 values; WB R/B controls are 128..1024
 * Q8. Output WB is Q8; CCM matrix/offset are signed Q3.9. No MMIO, allocation
 * or retained pointers. The caller owns frame timing and converts this typed
 * result to its CSR command sequence. */
isp_status_t isp_iq_frame_setting(const isp_pipeline_block_set_t *blocks,
                                  const isp_controls_t *controls,
                                  uint32_t profile_id,
                                  isp_frame_iq_setting_t *out);

/* Schema-2 CCM uses frame triggers from AEC/AWB. Gain is Q8 (256 = 1x), Lux
 * is signed Q16.16, and CCT is Kelvin (1000..20000). Missing required valid
 * bits select the compiled default profile; malformed present values return
 * ISP_EINVAL. Schema-1 remains profile-ID based. */
isp_status_t isp_iq_frame_setting_with_triggers(
    const isp_pipeline_block_set_t *blocks, const isp_controls_t *controls,
    uint32_t fallback_profile_id, const isp_iq_trigger_context_t *triggers,
    isp_frame_iq_setting_t *out);

#endif
