/** @file fpt_iq.h
 * Standalone IQ distribution ABI. The caller owns the aligned context, input
 * binaries and output profile. The two binaries must outlive the context.
 * Serialize calls on a context. The library performs no I/O or allocation.
 */
#ifndef FPT_IQ_H
#define FPT_IQ_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FPT_IQ_ABI_VERSION 1u
#define FPT_IQ_GAIN_VALID (1u << 0)
#define FPT_IQ_LUX_VALID  (1u << 1)
#define FPT_IQ_CCT_VALID  (1u << 2)
#define FPT_IQ_WB_VALID   (1u << 3)
#define FPT_IQ_LSC_MAX_COEFFICIENTS (32u * 32u * 4u)
#define FPT_IQ_BPC_MAX_POINTS 1024u

typedef enum {
    FPT_IQ_OK = 0, FPT_IQ_E_PARAM = -1, FPT_IQ_E_BINARY = -2,
    FPT_IQ_E_MODE = -3, FPT_IQ_E_UNSUPPORTED = -4, FPT_IQ_E_STATE = -5
} fpt_iq_status_t;

/* ABI v1 supports the full sensor-sized active raster of the typed package.
 * Width/height and native depth/CFA must match the binary's sensor mode.
 * Bayer encoding matches fpt_3a.h.
 */
typedef struct {
    uint32_t abi_version, width, height, raw_bits, bayer_pattern;
} fpt_iq_config_t;

typedef struct {
    uint32_t valid, analog_gain_q8;
    int32_t lux_index_q16_16;
    uint32_t cct_kelvin;
    uint32_t wb_red_q8, wb_blue_q8;
} fpt_iq_triggers_t;

/* Resolved settings in algorithm units. No CSR values, hardware bank IDs or
 * borrowed pointers. The caller chooses bank/resident and programs hardware.
 */
typedef struct {
    struct {
        uint8_t packing, rotation, flip;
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
        uint32_t gain_q18[FPT_IQ_LSC_MAX_COEFFICIENTS]; /* R/Gr/Gb/B per node */
    } lsc;
    struct {
        uint8_t enabled, color_threshold_enabled, factory_enabled;
        uint16_t threshold[6], factory_count;
        struct { uint16_t x, y; } points[FPT_IQ_BPC_MAX_POINTS];
    } bpc;
    struct { uint8_t enabled; uint16_t gain_q8[3]; } wb; /* R/G/B */
    struct { uint8_t enabled; uint16_t gain_q8; } dg;
    struct { uint16_t width, height, green_margin, rb_margin; } demosaic;
    struct {
        uint8_t enabled;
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
        uint16_t chroma_threshold, luma_threshold, blend_q8;
    } cnf;
    struct {
        uint8_t enabled, mode, median_enabled;
        uint16_t manual_variance, variance_scale_q8, variance_min, variance_max;
        uint16_t subband_scale_q8[4], blend_q8, seed_variance, variance_curve[17];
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
} fpt_iq_profile_t;

size_t fpt_iq_context_size(void);
size_t fpt_iq_context_alignment(void);
fpt_iq_status_t fpt_iq_init(void *memory, size_t bytes, const fpt_iq_config_t *config,
    const void *sensor_bin, size_t sensor_bytes, const void *tuning_bin, size_t tuning_bytes);
/* NULL triggers selects the authored startup WB and library defaults.
 * Set optional trigger bits only for valid values. Discard out on error.
 * A successful output remains valid independently of the context and binaries.
 */
fpt_iq_status_t fpt_iq_resolve(const void *memory, const fpt_iq_triggers_t *triggers,
    fpt_iq_profile_t *out);
void fpt_iq_reset(void *memory);

#ifdef __cplusplus
}
#endif
#endif
