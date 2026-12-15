#ifndef FX1_ISP_PROFILE_H
#define FX1_ISP_PROFILE_H
#include <stdint.h>
#define FX1_ISP_IQ_LSC_MAX_COEFFICIENTS (32u * 32u * 4u)
#define FX1_ISP_IQ_BPC_MAX_POINTS 1024u
typedef struct {
    struct {
        uint8_t packing, rotation, flip;
        uint8_t bpp, bayer_pattern; /* bpp=0 permits legacy unconstrained profiles. */
        uint32_t stride_bytes;
        uint16_t width, height, crop_left, crop_right, crop_top, crop_bottom;
    } input;
    struct {
        uint8_t enabled, range_scale_enabled;
        uint16_t pedestal, offset[4];
        uint32_t scale_q16[4];
    } blc;
    struct {
        uint8_t enabled, nx, ny;
        uint32_t strength_q16;
        uint32_t gain_q18[FX1_ISP_IQ_LSC_MAX_COEFFICIENTS]; /* R/Gr/Gb/B per node */
    } lsc;
    struct {
        uint8_t enabled, color_threshold_enabled, factory_enabled;
        uint16_t threshold[6], factory_count;
        struct { uint16_t x, y; } points[FX1_ISP_IQ_BPC_MAX_POINTS];
    } bpc;
    struct { uint8_t enabled; uint16_t gain_q8[3]; } wb; /* R/G/B */
    struct { uint8_t enabled; uint16_t gain_q8; } dg;
    struct { uint16_t width, height, green_margin, rb_margin; } demosaic;
    struct {
        uint8_t enabled, updated;
        int16_t matrix_q3_9[9], offset_q3_9[3];
    } ccm;
    struct { uint8_t enabled; uint16_t curve[256]; } gamma;
    struct {
        uint8_t standard, full_range, look_enabled;
        uint16_t contrast_q8;
        int16_t brightness;
        int32_t chroma_matrix_q14[4];
    } csc;
    struct {
        uint8_t enabled, manual, roi_log2;
        uint16_t key_q8, lwhite_q8, ratio_q8[65];
    } gtm;
    struct {
        uint8_t enabled;
        uint16_t chroma_threshold, luma_threshold, blend_q8; /* thresholds are legacy; blend is MAS Q8 */
        uint8_t updated, mas_valid, gf_radius; /* Explicit MAS guided-filter controls. */
        uint16_t gf_eps;
        /* Decoded tuning metadata, never interpreted as guided-filter EPS. */
        uint16_t tuning_chroma_threshold, tuning_luma_threshold, tuning_blend_q8;
    } cnf;
    struct {
        uint8_t enabled, mode, median_enabled, levels;
        uint16_t manual_variance, variance_scale_q8, variance_min, variance_max;
        uint16_t subband_scale_q8[4], subband_l2_scale_q8[4], subband_l3_scale_q8[4];
        uint16_t blend_q8, seed_variance, variance_curve[17];
    } noise;
    struct {
        uint8_t enabled, activity_enabled, contrast_enabled, radial_enabled;
        uint8_t clamp_pos, clamp_neg;
        uint16_t alpha_q15, beta_q15, center_x2[2], radial_gain_q15[4];
        uint32_t radial_r2_thresholds[3];
        uint16_t activity_q15[64], luma_q15[64], contrast_pos_q15[32], contrast_neg_q15[32];
    } ee;
    struct { uint8_t enabled, mode, update; uint16_t input_width, input_height; } resizer;
    struct {
        uint8_t format, row_padding;
        uint16_t width, height, y_stride_bytes, uv_stride_bytes;
    } output;
} fx1_isp_iq_payload_t;

/* One native profile contract, including disabled-block diagnostic profiles.
 * Algorithm outputs are owned values; bank/resident allocation belongs to driver.
 * Statistics configuration is a board/package contract, not invented tuning. */
#define FX1_ISP_PROFILE_ABI 5u
typedef struct {
    uint32_t engines, context;
    uint16_t ae_columns, ae_rows, awb_columns, awb_rows;
    uint16_t ae_clip_min, ae_clip_max, ae_ue, ae_oe, awb_ue, awb_oe;
    uint8_t ae_source;
} fx1_isp_statistics_config_t;
typedef struct {
    uint32_t abi;
    fx1_isp_iq_payload_t iq;
    fx1_isp_statistics_config_t statistics;
} fx1_isp_profile_t;
#define FX1_ISP_PROFILE_INITIALIZER { .abi=FX1_ISP_PROFILE_ABI, \
    .iq={.wb={.enabled=1,.gain_q8={256,256,256}},.dg={.enabled=1,.gain_q8=256}} }
#endif
