#include "Vp1902Isp3a.h"

#include <limits.h>
#include <string.h>

#include "fx1_isp/fx1_isp_csr.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"

#define VP1902_ISP_3A_WIDTH  1920u
#define VP1902_ISP_3A_HEIGHT 1080u

extern const unsigned char native_sensor[];
extern const unsigned char native_sensor_end[];
extern const unsigned char native_tuning[];
extern const unsigned char native_tuning_end[];

static uint64_t norm_raw12_to_8(uint64_t sum, uint32_t count)
{
    const uint64_t n = sum >> 4;
    const uint64_t limit = (uint64_t)count * 255u;
    return n > limit ? limit : n;
}

/* Validates candidate IQ against exact CH2-only VP1902 stream geometry. */
static bool profile_valid_ch2(const fx1_isp_profile_t *p)
{
    const neon_isp_session_config_t config = {
        .width = VP1902_ISP_3A_WIDTH,
        .height = VP1902_ISP_3A_HEIGHT,
        .y_stride = 0u,
        .uv_stride = 0u,
        .dma_alignment = 16u,
        .raw_depth = 10u,
        .bayer_pattern = 0u,
        .source = NEON_ISP_SOURCE_STREAM,
        .input_policy = NEON_ISP_INPUT_PAD,
        .stream_drop = true,
        .output_rgb888_640x640 = true,
        .stats_capture_mask = p->statistics.engines,
    };
    return fx1_isp_iq_valid(p) && fx1_isp_iq_geometry(p, &config);
}

static bool native_due(uint32_t frame, uint32_t *anchor, bool *have)
{
    if (!*have) {
        *anchor = frame;
        *have = true;
        return false;
    }
    const int32_t delta = (int32_t)(frame - *anchor);
    if (delta < 8) return false;
    *anchor = frame;
    return true;
}

static void pump_if_active(Vp1902IspBridge *br)
{
    if (br && br->started && !br->returning) {
        vp1902_isp_pump(br);
    }
}

/* Gain-dependent IQ blocks: 2DNR (L1/L2/L3 + curve), Sharpness/EE, BPC, CNF (Rev3 MAS).
 * Mirrors FX1_MIPI_ISP_UART/src/native.c::native_gain_iq() 1:1. */
static bool apply_gain_iq(Vp1902Isp3a *n, uint32_t gain, fx1_isp_profile_t *p)
{
    isp_noise_setting_t noise;
    isp_bpc_setting_t bpc;
    isp_cnf_setting_t cnf;
    isp_sharpness_setting_t *ee = &n->sharpness;
#define BLOCK(id) isp_pipeline_block_find(&n->package.pipeline, ISP_PIPELINE_##id)
    if (!gain ||
        isp_iq_noise_setting(BLOCK(NOISE_2D), gain, &noise) != ISP_OK ||
        isp_iq_sharpness_setting(BLOCK(EE), gain, VP1902_ISP_3A_WIDTH, VP1902_ISP_3A_HEIGHT, ee) != ISP_OK ||
        isp_iq_bpc_setting(BLOCK(BPC), gain, VP1902_ISP_3A_WIDTH, VP1902_ISP_3A_HEIGHT, &bpc) != ISP_OK ||
        isp_iq_cnf_setting(BLOCK(CNF), gain, &cnf) != ISP_OK ||
        bpc.factory_count > FX1_ISP_IQ_BPC_MAX_POINTS ||
        (bpc.factory_count && !bpc.factory_coordinates)) {
        return false;
    }
#undef BLOCK

    fx1_isp_iq_payload_t *q = &p->iq;
    /* 2DNR (NOISE_2D) */
    q->noise.enabled = noise.enabled;
    q->noise.mode = noise.mode;
    q->noise.levels = noise.levels;
    q->noise.median_enabled = noise.median_prefilter_enabled;
    q->noise.manual_variance = noise.manual_variance;
    q->noise.variance_scale_q8 = noise.variance_scale_q8;
    q->noise.variance_min = noise.variance_min;
    q->noise.variance_max = noise.variance_max;
    q->noise.blend_q8 = noise.blend_q8;
    q->noise.seed_variance = noise.seed_variance;
    memcpy(q->noise.subband_scale_q8, noise.subband_scale_q8, sizeof(q->noise.subband_scale_q8));
    memcpy(q->noise.subband_l2_scale_q8, noise.subband_l2_scale_q8, sizeof(q->noise.subband_l2_scale_q8));
    memcpy(q->noise.subband_l3_scale_q8, noise.subband_l3_scale_q8, sizeof(q->noise.subband_l3_scale_q8));
    memcpy(q->noise.variance_curve, noise.variance_curve, sizeof(q->noise.variance_curve));

    /* Sharpness (Edge Enhancement / EE) */
    q->ee.enabled = ee->enabled;
    q->ee.activity_enabled = ee->activity_enable;
    q->ee.contrast_enabled = ee->contrast_enable;
    q->ee.radial_enabled = ee->radial_enable;
    q->ee.alpha_q15 = ee->alpha_q15;
    q->ee.beta_q15 = ee->beta_q15;
    q->ee.clamp_pos = ee->clamp_pos;
    q->ee.clamp_neg = ee->clamp_neg;
    memcpy(q->ee.center_x2, ee->radial_center_x2, sizeof(q->ee.center_x2));
    memcpy(q->ee.radial_r2_thresholds, ee->radial_r2_thresholds, sizeof(q->ee.radial_r2_thresholds));
    memcpy(q->ee.radial_gain_q15, ee->radial_gain_q15, sizeof(q->ee.radial_gain_q15));
    memcpy(q->ee.activity_q15, ee->activity_lut_q15, sizeof(q->ee.activity_q15));
    memcpy(q->ee.luma_q15, ee->luma_lut_q15, sizeof(q->ee.luma_q15));
    memcpy(q->ee.contrast_pos_q15, ee->contrast_pos_lut_q15, sizeof(q->ee.contrast_pos_q15));
    memcpy(q->ee.contrast_neg_q15, ee->contrast_neg_lut_q15, sizeof(q->ee.contrast_neg_q15));

    /* BPC */
    q->bpc.enabled = bpc.enabled;
    q->bpc.color_threshold_enabled = bpc.color_threshold_enable;
    q->bpc.factory_enabled = bpc.factory_enable;
    memcpy(q->bpc.threshold, bpc.threshold, sizeof(q->bpc.threshold));
    q->bpc.factory_count = bpc.factory_count;
    uint32_t previous = 0u;
    for (unsigned i = 0u; i < bpc.factory_count; ++i) {
        uint16_t x = 0u, y = 0u;
        if (isp_iq_bpc_coordinate(&bpc, i, &x, &y) != ISP_OK) return false;
        const uint32_t position = (uint32_t)y * VP1902_ISP_3A_WIDTH + x;
        if (x >= VP1902_ISP_3A_WIDTH || y >= VP1902_ISP_3A_HEIGHT || (i && position <= previous)) {
            return false;
        }
        q->bpc.points[i].x = x;
        q->bpc.points[i].y = y;
        previous = position;
    }

    /* CNF (Rev3 MAS guided-filter controls) */
    q->cnf.enabled = cnf.enabled;
    if (cnf.mas_valid) {
        q->cnf.mas_valid = 1u;
        q->cnf.updated = cnf.enabled;
        q->cnf.gf_eps = cnf.epsilon;
        q->cnf.gf_radius = cnf.radius;
        q->cnf.blend_q8 = cnf.blend_weight_q8;
    }
    q->cnf.tuning_chroma_threshold = cnf.chroma_threshold;
    q->cnf.tuning_luma_threshold = cnf.luma_threshold;
    q->cnf.tuning_blend_q8 = cnf.chroma_blend_q8;

    return profile_valid_ch2(p);
}

/* Static IQ blocks: WB, GTM, DG, CSC, Demosaic, Input Formatter. */
static bool apply_static_iq(Vp1902Isp3a *n, fx1_isp_profile_t *p)
{
    isp_gtm_setting_t g;
    isp_dg_setting_t d;
    isp_csc_setting_t c;
    isp_demosaic_setting_t m;
    isp_input_setting_t in;
    isp_wb_setting_t wb;
#define BLOCK(id) isp_pipeline_block_find(&n->package.pipeline, ISP_PIPELINE_##id)
    if (isp_iq_wb_setting(BLOCK(WB), &wb) != ISP_OK ||
        isp_iq_gtm_setting(BLOCK(GTM), &g) != ISP_OK ||
        isp_iq_dg_setting(BLOCK(DG), &d) != ISP_OK ||
        isp_iq_csc_setting(BLOCK(CSC), &c) != ISP_OK ||
        isp_iq_demosaic_setting(BLOCK(DEMOSAIC), &m) != ISP_OK ||
        isp_iq_input_setting(BLOCK(INPUT_FORMATTER), &in) != ISP_OK) {
        return false;
    }
#undef BLOCK
    if (in.bpp != 10u || in.bayer_pattern != 0u ||
        in.width != VP1902_ISP_3A_WIDTH || in.height != VP1902_ISP_3A_HEIGHT ||
        m.width != VP1902_ISP_3A_WIDTH || m.height != VP1902_ISP_3A_HEIGHT) {
        return false;
    }
    fx1_isp_iq_payload_t *q = &p->iq;
    q->wb.enabled = wb.enabled;
    memcpy(q->wb.gain_q8, wb.gain_q8, sizeof(q->wb.gain_q8));
    q->gtm.enabled = g.enabled;
    q->gtm.manual = g.manual;
    q->gtm.key_q8 = g.key_q8;
    q->gtm.lwhite_q8 = g.lwhite_q8;
    q->gtm.roi_log2 = g.roi_log2;
    memcpy(q->gtm.ratio_q8, g.ratio_q8, sizeof(q->gtm.ratio_q8));
    q->dg.enabled = d.enabled;
    q->dg.gain_q8 = d.gain_q8;
    q->csc.standard = c.standard;
    q->csc.full_range = c.full_range;
    q->csc.look_enabled = c.look_enabled;
    q->csc.contrast_q8 = c.contrast_q8;
    q->csc.brightness = c.brightness;
    memcpy(q->csc.chroma_matrix_q14, c.chroma_matrix_q14, sizeof(q->csc.chroma_matrix_q14));
    q->demosaic.width = m.width;
    q->demosaic.height = m.height;
    q->demosaic.green_margin = m.green_margin;
    q->demosaic.rb_margin = m.rb_margin;
    q->input.bpp = in.bpp;
    q->input.bayer_pattern = in.bayer_pattern;
    q->input.width = in.width;
    q->input.height = in.height;
    q->input.stride_bytes = in.stride_bytes;
    q->input.packing = in.packing;
    q->input.rotation = in.rotation;
    q->input.flip = in.flip;
    q->input.crop_left = in.crop[0];
    q->input.crop_right = in.crop[1];
    q->input.crop_top = in.crop[2];
    q->input.crop_bottom = in.crop[3];
    /* CH2-only output contract: keep NV12 strides 0 so CH1 remains strictly OFF. */
    q->output.y_stride_bytes = 0u;
    q->output.uv_stride_bytes = 0u;
    return profile_valid_ch2(p);
}

/* Per-frame triggered IQ: WB, BLC, CCM, LSC, Gamma + Gain-dependent (2DNR, EE, BPC, CNF). */
static bool apply_frame_iq(Vp1902Isp3a *n, fx1_isp_profile_t *p,
                           const isp_controls_t *controls,
                           const isp_iq_trigger_context_t *triggers,
                           Vp1902IspBridge *br)
{
    isp_lsc_setting_t lsc;
    const isp_pipeline_block_view_t *lb = isp_pipeline_block_find(&n->package.pipeline, ISP_PIPELINE_LSC);
    const isp_pipeline_block_view_t *gb = isp_pipeline_block_find(&n->package.pipeline, ISP_PIPELINE_GAMMA);

    isp_status_t st = isp_iq_frame_setting_with_triggers(
        &n->package.pipeline, controls, n->package.tuning.default_profile_id, triggers, &n->iq);
    pump_if_active(br);
    if (st != ISP_OK) return false;

    st = isp_iq_lsc_setting(lb, triggers, &lsc);
    pump_if_active(br);
    if (st != ISP_OK) return false;

    st = isp_iq_gamma_setting(gb, triggers, &n->gamma);
    pump_if_active(br);
    if (st != ISP_OK || 4u * lsc.nx * lsc.ny > FX1_ISP_IQ_LSC_MAX_COEFFICIENTS) return false;

    fx1_isp_iq_payload_t *q = &p->iq;
    /* WB from AWB */
    q->wb.gain_q8[0] = controls->wb_red_q8;
    q->wb.gain_q8[1] = 256u;
    q->wb.gain_q8[2] = controls->wb_blue_q8;
    /* BLC */
    q->blc.enabled = n->iq.blc_enable;
    q->blc.range_scale_enabled = n->iq.blc_range_scale_enable;
    q->blc.pedestal = n->iq.blc_shared_pedestal;
    memcpy(q->blc.offset, n->iq.blc_offset, sizeof(q->blc.offset));
    memcpy(q->blc.scale_q16, n->iq.blc_scale_q16, sizeof(q->blc.scale_q16));
    /* CCM */
    q->ccm.enabled = n->iq.ccm_enable;
    q->ccm.updated = 1u;
    memcpy(q->ccm.matrix_q3_9, n->iq.ccm_matrix_q3_9, sizeof(q->ccm.matrix_q3_9));
    memcpy(q->ccm.offset_q3_9, n->iq.ccm_offset_q3_9, sizeof(q->ccm.offset_q3_9));
    /* LSC */
    q->lsc.enabled = lsc.enabled;
    q->lsc.nx = lsc.nx;
    q->lsc.ny = lsc.ny;
    q->lsc.strength_q16 = lsc.strength_q16;
    if (lsc.enabled) {
        for (unsigned i = 0u; i < 4u * lsc.nx * lsc.ny; ++i) {
            if (isp_iq_lsc_coefficient(lb, &lsc, i, &q->lsc.gain_q18[i]) != ISP_OK) return false;
            if ((i & 127u) == 127u) pump_if_active(br);
        }
    }
    /* Gamma */
    q->gamma.enabled = n->gamma.enabled;
    memcpy(q->gamma.curve, n->gamma.curve, sizeof(q->gamma.curve));

    const bool ok = apply_gain_iq(n, controls->analog_gain_q8, p);
    pump_if_active(br);
    return ok;
}

bool vp1902_isp_3a_init(Vp1902Isp3a *ctx, fx1_isp_profile_t *profile, bool use_tpg)
{
    if (!ctx || !profile) return false;
    memset(ctx, 0, sizeof(*ctx));
    ctx->tpg_mode = use_tpg;
    ctx->next_id = 1u;

    isp_bin_view_t s, t;
    if (isp_bin_open(native_sensor, (size_t)(native_sensor_end - native_sensor), &s) != ISP_OK ||
        isp_bin_open(native_tuning, (size_t)(native_tuning_end - native_tuning), &t) != ISP_OK ||
        s.kind != ISP_BIN_SENSORMODULE || t.kind != ISP_BIN_TUNING ||
        isp_package_decode(&s, &t, &ctx->package) != ISP_OK) {
        return false;
    }

    const isp_sensor_mode_t *m = &ctx->package.sensor_mode;
    const isp_tuning_t *q = &ctx->package.tuning;
    if (ctx->package.sensor_id != 274u || ctx->package.mode_id != 0u ||
        m->width != VP1902_ISP_3A_WIDTH || m->height != VP1902_ISP_3A_HEIGHT ||
        m->raw_bits != 10u || m->bayer_pattern != 0u || !m->pixel_clock_hz || !m->line_length_pck ||
        q->version != 5u || q->aec_extended.revision != 6u || !q->aec_extended.valid ||
        q->aec.grid_columns != 16u || q->aec.grid_rows != 16u || q->aec.histogram_bins != 64u ||
        q->awb.grid_columns != 16u || q->awb.grid_rows != 16u ||
        !q->awb.screening_present || !q->awb.temporal_convergence_present ||
        isp_awb_screening_validate(&q->awb) != ISP_OK) {
        return false;
    }

    ctx->initial = (isp_controls_t){
        .exposure_lines = m->limits.min_exposure_lines,
        .analog_gain_q8 = m->limits.min_analog_gain_q8,
        .wb_red_q8 = 256u,
        .wb_blue_q8 = 256u,
    };
    int32_t startup_ei = 0;
    if (isp_ae_startup_controls(m, q, &ctx->initial) != ISP_OK ||
        isp_awb_startup_controls(q, &ctx->initial) != ISP_OK ||
        ctx->initial.exposure_lines < m->limits.min_exposure_lines ||
        ctx->initial.exposure_lines > m->limits.max_exposure_lines ||
        ctx->initial.analog_gain_q8 < m->limits.min_analog_gain_q8 ||
        ctx->initial.analog_gain_q8 > m->limits.max_analog_gain_q8 ||
        isp_ae_exposure_index_for_controls(m, q, &ctx->initial, &startup_ei) != ISP_OK) {
        return false;
    }

    /* Enable AEC 16x16 + AWB 16x16 hardware statistics on live sensor (disable in TPG mode). */
    if (!use_tpg) {
        profile->statistics = (fx1_isp_statistics_config_t){
            .engines = 3u,
            .context = 1u,
            .ae_columns = 16u,
            .ae_rows = 16u,
            .awb_columns = 16u,
            .awb_rows = 16u,
            .ae_clip_min = 0u,
            .ae_clip_max = 4095u,
            .ae_ue = q->awb.ue_threshold_raw12,
            .ae_oe = q->awb.oe_threshold_raw12,
            .awb_ue = q->awb.ue_threshold_raw12,
            .awb_oe = q->awb.oe_threshold_raw12,
            .ae_source = 0u,
        };
    } else {
        profile->statistics = (fx1_isp_statistics_config_t){0};
    }

    isp_iq_trigger_context_t startup = {
        .valid_mask = ISP_IQ_TRIGGER_VALID_GAIN | ISP_IQ_TRIGGER_VALID_CCT,
        .analog_gain_q8 = ctx->initial.analog_gain_q8,
        .cct_kelvin = q->awb.startup_cct_kelvin,
    };
    if (!apply_static_iq(ctx, profile) || !apply_frame_iq(ctx, profile, &ctx->initial, &startup, NULL)) {
        return false;
    }

    ctx->input_lines = ctx->initial.exposure_lines;
    ctx->input_gain = ctx->initial.analog_gain_q8;
    ctx->target = q->aec_extended.startup_enabled ? q->aec_extended.startup_luma_target : q->ae_target_luma;
    ctx->target_q16 = ctx->target * 65536u;
    ctx->proposed = ctx->initial;
    ctx->held = 9u;
    ctx->ready = true;
    return true;
}

bool vp1902_isp_3a_boot_sensor(Vp1902Isp3a *ctx, Vp1902IspBridge *br, const sensor_io_t *io)
{
    if (!ctx || !ctx->ready || ctx->tpg_mode || !io) return false;
    const isp_sensor_mode_t *m = &ctx->package.sensor_mode;
    if (!sensor_configure(&ctx->sensor, io, m->line_length_pck, m->pixel_clock_hz)) return false;
    ctx->sensor_request_lines = ctx->initial.exposure_lines;
    ctx->sensor_request_gain = ctx->initial.analog_gain_q8;
    ctx->processing = true;
    ctx->feedback_valid = false;
    pump_if_active(br);
    (void)sensor_apply(&ctx->sensor, ctx->sensor_request_lines, ctx->sensor_request_gain);
    ctx->processing = false;
    return true;
}

static bool frame_after_guard(const Vp1902Isp3a *ctx, uint32_t frame)
{
    if (!ctx->framing_guard_valid) return true;
    return (int32_t)(frame - ctx->framing_fence) > 0;
}

void vp1902_isp_3a_on_observation(Vp1902Isp3a *ctx, Vp1902IspBridge *br,
                                  const neon_isp_session_observation_t *o)
{
    if (!ctx || !ctx->ready || !o) return;
    if ((o->flags & NEON_ISP_OBS_APPLY_ARMED) && ctx->pending) {
        ++ctx->armed;
    }
    if (o->flags & NEON_ISP_OBS_APPLIED) {
        ctx->applied_id = o->applied_id;
        ctx->applied_frame = o->applied_frame;
        if (ctx->pending && o->applied_id == ctx->pending_id) {
            ++ctx->applied;
            if (br) br->profile = ctx->candidate;
            ctx->pending = false;
        }
    }
    ctx->last_errors = o->hardware.stream_error_seen;
    if (o->hardware.stream_error & 0x1Fu) {
        const uint32_t nf = br ? br->port.io.read(br->port.io.user, FX1_ISP_TUNE_NEXT_FRAME_OFFSET) : 0u;
        ctx->framing_fence = nf + NEON_ISP_SESSION_SLOTS;
        ctx->framing_guard_valid = true;
        ctx->held = 5u;
        ++ctx->framing_observations;
        ctx->have_ae = false;
        ctx->have_awb = false;
    }
    for (unsigned i = 0u; i < o->output_count; ++i) {
        ctx->retired[ctx->retired_head++ % 16u] = o->outputs[i].identity;
    }
}

static bool accept_stats_cb(void *user, unsigned engine, uint32_t frame, uint32_t profile, uint32_t context)
{
    Vp1902Isp3a *ctx = (Vp1902Isp3a *)user;
    if (!ctx || !ctx->ready || ctx->tpg_mode || engine >= 2u) return false;
    if (engine == 0u) {
        if (ctx->paused || ctx->processing || ctx->pending || !frame_after_guard(ctx, frame)) {
            ++ctx->skipped;
            return false;
        }
        if (!native_due(frame, &ctx->anchor, &ctx->have_anchor)) return false;
        ++ctx->selected;
        if (ctx->have_ae) ++ctx->pair_miss;
        ctx->have_ae = false;
        ctx->have_awb = false;
        ctx->selected_frame = frame;
        ctx->selected_profile = profile;
        ctx->selected_context = context;
        return true;
    }
    return !ctx->paused && !ctx->processing && !ctx->pending && ctx->have_ae &&
           frame == ctx->selected_frame && profile == ctx->selected_profile &&
           context == ctx->selected_context;
}

void vp1902_isp_3a_drain(Vp1902Isp3a *ctx, Vp1902IspBridge *br)
{
    if (!ctx || !ctx->ready || ctx->tpg_mode || !br || !br->started || br->returning || br->fault) return;
    if (!(br->config.stats_capture_mask & 3u)) return;

    for (unsigned round = 0u; round < 2u; ++round) {
        for (unsigned e = 0u; e < 2u; ++e) {
            if (!(br->config.stats_capture_mask & (1u << e))) continue;
            const neon_camera_result_t r =
                fx1_isp_backend_read_stats_selected(&br->backend, e, &ctx->pair[e], accept_stats_cb, ctx);
            if (r == NEON_CAMERA_CANCELLED) {
                ++ctx->fast_discard[e];
            } else if (r == NEON_CAMERA_INVALID) {
                ++ctx->invalid;
                ctx->have_ae = false;
                ctx->have_awb = false;
            } else if (r == NEON_CAMERA_OK) {
                if (e == 0u) ctx->have_ae = true;
                else ctx->have_awb = true;
            }
            pump_if_active(br);
            if (br->fault) return;
        }
    }
}

static bool id_ok(const neon_isp_stats_identity_t *i)
{
    return i->valid && !i->overflow && i->width == VP1902_ISP_3A_WIDTH && i->height == VP1902_ISP_3A_HEIGHT;
}

static bool zone_ok(const neon_isp_aec_zone_t *z, uint32_t pop)
{
    return z->count == pop && z->sum <= z->count * 4095u &&
           z->ue <= pop && z->oe <= pop && z->ue + z->oe <= pop;
}

static bool map_stats(Vp1902Isp3a *n, const neon_isp_aec_snapshot_t *a,
                      const neon_isp_awb_snapshot_t *w, Vp1902IspBridge *br)
{
    if (!id_ok(&a->identity) || !id_ok(&w->identity) ||
        a->identity.frame != w->identity.frame || a->identity.profile != w->identity.profile ||
        a->identity.context != w->identity.context || a->identity.context != 1u ||
        a->source != 0u || a->domain != 1u || a->native_depth != 1u ||
        a->columns != 16u || a->rows != 16u || a->zone_width != 120u || a->zone_height != 68u ||
        w->columns != 16u || w->rows != 16u ||
        !zone_ok(&a->global, VP1902_ISP_3A_WIDTH * VP1902_ISP_3A_HEIGHT)) {
        return false;
    }

    uint64_t total = 0u, sum = 0u, ue = 0u, oe = 0u, hist = 0u, red = 0u, green = 0u, blue = 0u, cells = 0u;
    memset(n->rgb, 0, sizeof(n->rgb));
    for (unsigned y = 0u; y < 16u; ++y) {
        if (y == 8u) pump_if_active(br);
        for (unsigned x = 0u; x < 16u; ++x) {
            const unsigned idx = y * 16u + x;
            uint32_t h = VP1902_ISP_3A_HEIGHT - y * 68u;
            if (h > 68u) h = 68u;
            const neon_isp_aec_zone_t *z = &a->zones[idx];
            if (!zone_ok(z, 120u * h)) return false;
            n->aec[idx] = (isp_aec_zone_stats_t){
                .bayer_sum = norm_raw12_to_8(z->sum, (uint32_t)z->count),
                .bayer_count = (uint32_t)z->count,
                .sample_count = 120u * h,
                .underexposed_count = (uint32_t)z->ue,
                .saturated_count = (uint32_t)z->oe,
            };
            total += z->count; sum += z->sum; ue += z->ue; oe += z->oe;

            const neon_isp_awb_zone_t *c = &w->zones[idx];
            const uint32_t cellrows = ((y + 1u) * (VP1902_ISP_3A_HEIGHT / 2u) / 16u) -
                                      (y * (VP1902_ISP_3A_HEIGHT / 2u) / 16u);
            if (c->cells > 60u * cellrows ||
                c->red > (uint64_t)c->cells * 4095u ||
                c->green > (uint64_t)c->cells * 4095u ||
                c->blue > (uint64_t)c->cells * 4095u) {
                return false;
            }
            isp_awb_zone_stats_t *r = &n->rgb[x];
            r->red_sum += c->red;
            r->green_sum += c->green;
            r->blue_sum += c->blue;
            r->red_count += c->cells;
            r->green_count += c->cells;
            r->blue_count += c->cells;
            r->sample_count += (uint32_t)z->count;
            r->underexposed_count += (uint32_t)z->ue;
            r->saturated_count += (uint32_t)z->oe;
            red += c->red; green += c->green; blue += c->blue; cells += c->cells;
        }
    }
    for (unsigned i = 0u; i < 64u; ++i) {
        if (a->histogram[i] > UINT32_MAX) return false;
        n->histogram[i] = (uint32_t)a->histogram[i];
        hist += a->histogram[i];
    }
    if (total != a->global.count || sum != a->global.sum || ue != a->global.ue || oe != a->global.oe ||
        hist != total || red != w->global.red || green != w->global.green ||
        blue != w->global.blue || cells != w->global.cells) {
        return false;
    }
    for (unsigned x = 0u; x < 16u; ++x) {
        isp_awb_zone_stats_t *r = &n->rgb[x];
        r->red_sum = norm_raw12_to_8(r->red_sum, r->red_count);
        r->green_sum = norm_raw12_to_8(r->green_sum, r->green_count);
        r->blue_sum = norm_raw12_to_8(r->blue_sum, r->blue_count);
    }
    n->stats = (isp_stats_t){
        .frame_id = a->identity.frame,
        .context_id = a->identity.context,
        .valid_mask = ISP_STATS_VALID_AEC_GLOBAL | ISP_STATS_VALID_AEC_ZONES |
                      ISP_STATS_VALID_AEC_HIST | ISP_STATS_VALID_AWB_ZONES,
        .aec_grid_columns = 16u,
        .aec_grid_rows = 16u,
        .histogram_bins = 64u,
        .aec_bayer_sum = norm_raw12_to_8(sum, (uint32_t)total),
        .aec_bayer_count = (uint32_t)total,
        .aec_sample_count = (uint32_t)total,
        .aec_underexposed_count = (uint32_t)ue,
        .aec_saturated_count = (uint32_t)oe,
        .aec_zones = n->aec,
        .aec_zone_count = 256u,
        .aec_histogram = n->histogram,
        .awb_grid_columns = 16u,
        .awb_grid_rows = 1u,
        .awb_zones = n->rgb,
        .awb_zone_count = 16u,
    };
    return true;
}

static bool process_3a_pair(Vp1902Isp3a *n, const neon_isp_aec_snapshot_t *a,
                            const neon_isp_awb_snapshot_t *w, fx1_isp_profile_t *cand,
                            const fx1_isp_profile_t *active, Vp1902IspBridge *br)
{
    memset(&n->debug, 0, sizeof(n->debug));
    n->current_luma = 0u;
    const int32_t sdelta = (int32_t)(a->identity.frame - n->last_frame);
    if (n->have_frame && (sdelta <= 0 || n->frame_sequence > UINT64_MAX - (uint32_t)sdelta)) {
        n->held = 8u;
        return false;
    }
    const uint32_t delta = (uint32_t)sdelta;
    pump_if_active(br);
    *cand = *active;
    const bool mapped = n->ready && map_stats(n, a, w, br);
    pump_if_active(br);
    if (!mapped) { n->held = 1u; return false; }

    const uint64_t sequence = n->have_frame ? (n->frame_sequence + delta) : (uint64_t)a->identity.frame;
    n->stats.frame_id = sequence;
    if (!n->feedback_valid) { n->held = 10u; return false; }

    n->proposed = n->feedback;
    n->proposed.wb_red_q8 = cand->iq.wb.gain_q8[0];
    n->proposed.wb_blue_q8 = cand->iq.wb.gain_q8[2];
    n->input_lines = n->proposed.exposure_lines;
    n->input_gain = n->proposed.analog_gain_q8;
    memset(&n->debug, 0, sizeof(n->debug));
    ++n->calls;

    isp_ae_update_for_mode_stateful(&n->stats, &n->package.sensor_mode, &n->package.tuning,
                                    &n->proposed, &n->ae, &n->debug);
    pump_if_active(br);
    n->current_luma = n->ae.current_luma;
    if (!(n->debug.valid_mask & ISP_3A_DEBUG_VALID_LUX_INDEX) || n->ae.final_luma_target_q16_16 == 0u) {
        n->held = 2u;
        return false;
    }
    n->target_q16 = n->ae.final_luma_target_q16_16;
    n->target = (n->target_q16 + 32768u) >> 16;
    n->last_frame = a->identity.frame;
    n->frame_sequence = sequence;
    n->have_frame = true;
    ++n->ae_results;
    ++n->awb_calls;

    isp_awb_update_for_lux_stateful_debug(&n->stats, &n->package.tuning, &n->proposed,
                                          n->debug.lux_index_q16_16, &n->awb, &n->debug);
    pump_if_active(br);
    if (!(n->debug.valid_mask & ISP_3A_DEBUG_VALID_CCT) ||
        (n->debug.valid_mask & ISP_3A_DEBUG_CCT_INITIAL)) {
        n->held = 3u;
        return false;
    }
    ++n->awb_results;
    ++n->iq_calls;

    const isp_iq_trigger_context_t trigger = {
        .valid_mask = ISP_IQ_TRIGGER_VALID_GAIN | ISP_IQ_TRIGGER_VALID_LUX | ISP_IQ_TRIGGER_VALID_CCT,
        .analog_gain_q8 = n->input_gain,
        .lux_index_q16_16 = n->debug.lux_index_q16_16,
        .cct_kelvin = n->debug.cct_kelvin,
        .source_frame_id = n->stats.frame_id,
        .source_context_id = a->identity.context,
    };
    isp_controls_t iqcontrols = n->proposed;
    iqcontrols.exposure_lines = n->input_lines;
    iqcontrols.analog_gain_q8 = n->input_gain;

    const bool iq_ready = apply_frame_iq(n, cand, &iqcontrols, &trigger, br);
    pump_if_active(br);
    if (!iq_ready) { n->held = 4u; return false; }
    ++n->iq_results;
    n->held = 0u;
    return true;
}

void vp1902_isp_3a_worker(Vp1902Isp3a *ctx, Vp1902IspBridge *br)
{
    if (!ctx || !ctx->ready || ctx->tpg_mode || !br || !br->started || br->returning || br->fault ||
        !ctx->sensor.configured || ctx->processing || ctx->paused || br->backend.stopping ||
        !ctx->have_ae || !ctx->have_awb) {
        return;
    }
    const neon_isp_aec_snapshot_t *aec = &ctx->pair[0].data.aec;
    const neon_isp_awb_snapshot_t *awb = &ctx->pair[1].data.awb;
    if (aec->identity.frame != awb->identity.frame || aec->identity.profile != awb->identity.profile) {
        if ((int32_t)(awb->identity.frame - aec->identity.frame) >= 0) {
            ctx->have_ae = false;
            ++ctx->pair_miss;
        }
        return;
    }

    const neon_isp_frame_identity_t *retired = NULL;
    for (unsigned i = 0u; i < 16u; ++i) {
        const neon_isp_frame_identity_t *id = &ctx->retired[i];
        if ((id->valid & (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE)) == (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE) &&
            id->ingress_frame == aec->identity.frame && id->profile_id == aec->identity.profile) {
            retired = id;
        }
    }
    if (!retired) return;
    ctx->have_ae = false;

    if (!frame_after_guard(ctx, aec->identity.frame) ||
        (!ctx->framing_guard_valid && ((retired->stream_errors | ctx->last_errors) & 0x1Fu))) {
        ctx->held = 5u;
        ++ctx->invalid;
        ++ctx->framing_held;
        return;
    }
    if (ctx->pending) {
        ++ctx->skipped;
        return;
    }

    ctx->processing = true;
    sensor_controls_t feedback;
    if (!sensor_feedback(&ctx->sensor, aec->identity.frame, &feedback)) {
        ctx->held = 10u;
        if (!ctx->sensor.have_commit || ctx->sensor.uncertain) {
            ctx->feedback_valid = false;
            (void)sensor_apply(&ctx->sensor, ctx->sensor_request_lines, ctx->sensor_request_gain);
        }
        ctx->processing = false;
        return;
    }

    ctx->feedback = ctx->initial;
    ctx->feedback.exposure_lines = feedback.exposure_lines;
    ctx->feedback.analog_gain_q8 = feedback.analog_gain_q8;
    ctx->feedback_valid = true;

    const uint32_t ae_before = ctx->ae_results;
    const bool result = process_3a_pair(ctx, aec, awb, &ctx->candidate, &br->profile, br);
    pump_if_active(br);

    if (br->fault || br->returning || br->backend.stopping || !frame_after_guard(ctx, aec->identity.frame)) {
        ctx->held = 5u;
        ++ctx->invalid;
        ++ctx->framing_held;
        ctx->processing = false;
        return;
    }

    const bool ae_updated = (ctx->ae_results != ae_before);
    sensor_result_t written = SENSOR_NOT_ATTEMPTED;
    if (ae_updated) {
        ctx->sensor_request_lines = ctx->proposed.exposure_lines;
        ctx->sensor_request_gain = ctx->proposed.analog_gain_q8;
        ctx->feedback_valid = false;
        written = sensor_apply(&ctx->sensor, ctx->sensor_request_lines, ctx->sensor_request_gain);
        if (written != SENSOR_OK && written != SENSOR_SKIPPED_UNCHANGED) {
            if (result) ctx->held = 11u;
            ctx->processing = false;
            return;
        }
    }

    if (result && ae_updated && (written == SENSOR_OK || written == SENSOR_SKIPPED_UNCHANGED)) {
        if (fx1_isp_iq_valid(&ctx->candidate) && fx1_isp_iq_geometry(&ctx->candidate, &br->config)) {
            pump_if_active(br);
            if (!br->fault && !br->backend.stopping && !br->returning &&
                frame_after_guard(ctx, aec->identity.frame)) {
                neon_isp_session_transaction_t tx = {
                    .profile = {&ctx->candidate, sizeof(ctx->candidate), ++ctx->next_id},
                    .mode = NEON_ISP_APPLY_NEXT,
                };
                const neon_camera_result_t r = br->ops->apply(&br->backend, &tx);
                if (r == NEON_CAMERA_OK || r == NEON_CAMERA_PENDING) {
                    ctx->pending = true;
                    ctx->pending_id = tx.profile.id;
                    ++ctx->queued;
                } else if (r == NEON_CAMERA_BUSY) {
                    ++ctx->skipped;
                    ctx->held = 6u;
                }
            }
        } else {
            ctx->held = 7u;
            ++ctx->invalid;
        }
        pump_if_active(br);
    }
    ctx->processing = false;
}

void vp1902_isp_3a_set_paused(Vp1902Isp3a *ctx, bool paused)
{
    if (!ctx) return;
    ctx->paused = paused;
    if (paused) {
        ctx->have_ae = false;
        ctx->have_awb = false;
    }
}

void vp1902_isp_3a_get_status(const Vp1902Isp3a *ctx, const fx1_isp_profile_t *active,
                              Vp1902Isp3aStatus *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (ctx) {
        out->ready = ctx->ready;
        out->tpg_mode = ctx->tpg_mode;
        out->sensor_configured = ctx->sensor.configured;
        out->calls = ctx->calls;
        out->ae_results = ctx->ae_results;
        out->awb_results = ctx->awb_results;
        out->iq_results = ctx->iq_results;
        out->queued = ctx->queued;
        out->armed = ctx->armed;
        out->applied = ctx->applied;
        out->applied_id = ctx->applied_id;
        out->applied_frame = ctx->applied_frame;
        out->held = ctx->held;
        out->luma = ctx->current_luma;
        out->target = ctx->target;
        out->lux_q16 = (uint32_t)ctx->debug.lux_index_q16_16;
        out->cct_kelvin = (ctx->debug.valid_mask & ISP_3A_DEBUG_VALID_CCT) ? ctx->debug.cct_kelvin : 0u;
        out->sensor_lines = ctx->sensor.have_commit ? ctx->sensor.committed.exposure_lines : ctx->input_lines;
        out->sensor_gain_q8 = ctx->sensor.have_commit ? ctx->sensor.committed.analog_gain_q8 : ctx->input_gain;
        out->sensor_shr = ctx->sensor.committed.shr;
        out->sensor_pgc = ctx->sensor.committed.pgc;
        out->sensor_dgain = ctx->sensor.committed.digital_code;
        out->sensor_writes_ok = ctx->sensor.writes_ok;
        out->sensor_writes_err = ctx->sensor.writes_err;
    }
    if (active) {
        const fx1_isp_iq_payload_t *q = &active->iq;
        out->wb_en = q->wb.enabled;
        out->wb_red_q8 = q->wb.gain_q8[0];
        out->wb_green_q8 = q->wb.gain_q8[1];
        out->wb_blue_q8 = q->wb.gain_q8[2];
        out->blc_en = q->blc.enabled;
        out->blc_range_scale = q->blc.range_scale_enabled;
        out->blc_pedestal = q->blc.pedestal;
        for (unsigned i = 0u; i < 4u; ++i) out->blc_ofs[i] = q->blc.offset[i];
        out->nr_en = q->noise.enabled;
        out->nr_mode = q->noise.mode;
        out->nr_levels = q->noise.levels;
        out->nr_median = q->noise.median_enabled;
        out->nr_blend_q8 = q->noise.blend_q8;
        out->nr_scale_q8 = q->noise.variance_scale_q8;
        out->nr_l1_ll = q->noise.subband_scale_q8[0];
        out->nr_l2_ll = q->noise.subband_l2_scale_q8[0];
        out->nr_l3_ll = q->noise.subband_l3_scale_q8[0];
        out->cnf_en = q->cnf.enabled;
        out->cnf_mas_valid = q->cnf.mas_valid;
        out->cnf_radius = q->cnf.gf_radius;
        out->cnf_gf_eps = q->cnf.gf_eps;
        out->cnf_blend_q8 = q->cnf.blend_q8;
        out->ee_en = q->ee.enabled;
        out->ee_act_en = q->ee.activity_enabled;
        out->ee_con_en = q->ee.contrast_enabled;
        out->ee_rad_en = q->ee.radial_enabled;
        out->ee_alpha_q15 = q->ee.alpha_q15;
        out->ee_beta_q15 = q->ee.beta_q15;
        out->ee_clamp_pos = q->ee.clamp_pos;
        out->ee_clamp_neg = q->ee.clamp_neg;
        out->ccm_en = q->ccm.enabled;
        out->lsc_en = q->lsc.enabled;
        out->gamma_en = q->gamma.enabled;
        out->gtm_en = q->gtm.enabled;
        out->bpc_en = q->bpc.enabled;
    }
}
