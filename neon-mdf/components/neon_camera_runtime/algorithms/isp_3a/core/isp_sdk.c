#include <string.h>
#include "isp/isp_sdk.h"
#include "isp/isp_iq.h"
#include "isp/isp_3a.h"

static int controls_valid(const isp_sensor_limits_t *limits, const isp_controls_t *c)
{
    return c->exposure_lines >= limits->min_exposure_lines &&
        c->exposure_lines <= limits->max_exposure_lines &&
        c->analog_gain_q8 >= limits->min_analog_gain_q8 &&
        c->analog_gain_q8 <= limits->max_analog_gain_q8 &&
        c->wb_red_q8 >= 128u && c->wb_red_q8 <= 1024u &&
        c->wb_blue_q8 >= 128u && c->wb_blue_q8 <= 1024u && c->focus_valid <= 1u;
}

static int sum_fits_u8_domain(uint64_t sum, uint32_t count)
{
    return count ? sum <= (uint64_t)count * 255u : sum == 0u;
}

static int stats_valid(const isp_stats_t *stats, const isp_tuning_t *tuning)
{
    const uint32_t known = ISP_STATS_VALID_AEC_GLOBAL | ISP_STATS_VALID_AEC_ZONES |
        ISP_STATS_VALID_AEC_HIST | ISP_STATS_VALID_AWB_GLOBAL |
        ISP_STATS_VALID_AWB_ZONES | ISP_STATS_VALID_AF_GRID;
    uint32_t i;
    if (stats->valid_mask == 0u) {
        /* Legacy aggregate input carries 8-bit means, not sums/counts. */
        return stats->red_sum <= 255u && stats->green_sum <= 255u &&
            stats->blue_sum <= 255u;
    }
    if (stats->valid_mask & ~known) return 0;
    if ((stats->valid_mask & ISP_STATS_VALID_AEC_GLOBAL) &&
        (!stats->aec_bayer_count || stats->aec_reserved_sum ||
         !sum_fits_u8_domain(stats->aec_bayer_sum, stats->aec_bayer_count) ||
         stats->aec_bayer_count > stats->aec_sample_count ||
         stats->aec_underexposed_count > stats->aec_sample_count ||
         stats->aec_saturated_count > stats->aec_sample_count)) return 0;
    if ((stats->valid_mask & ISP_STATS_VALID_AEC_HIST) &&
        (!stats->aec_histogram ||
         stats->histogram_bins != ISP_AEC_HISTOGRAM_MAX_BINS)) return 0;
    if (stats->valid_mask & ISP_STATS_VALID_AEC_ZONES) {
        uint32_t count;
        if (!stats->aec_zones || !stats->aec_grid_columns ||
            stats->aec_grid_columns > 32u || !stats->aec_grid_rows ||
            stats->aec_grid_rows > 24u) return 0;
        count = (uint32_t)stats->aec_grid_columns * stats->aec_grid_rows;
        if (stats->aec_zone_count != count) return 0;
        for (i = 0u; i < count; ++i) {
            const isp_aec_zone_stats_t *zone = &stats->aec_zones[i];
            if (!sum_fits_u8_domain(zone->bayer_sum, zone->bayer_count) ||
                zone->reserved_sum || zone->reserved_count ||
                zone->bayer_count > zone->sample_count ||
                zone->underexposed_count > zone->sample_count ||
                zone->saturated_count > zone->sample_count) return 0;
        }
        if ((tuning->version == ISP_TUNING_SCHEMA_V2 ||
             tuning->version == ISP_TUNING_SCHEMA_V3 ||
             ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version)) &&
            (stats->aec_grid_columns != tuning->aec.grid_columns ||
             stats->aec_grid_rows != tuning->aec.grid_rows)) return 0;
    }
    if ((stats->valid_mask & ISP_STATS_VALID_AWB_GLOBAL) &&
        (!stats->awb_red_count || !stats->awb_green_count || !stats->awb_blue_count ||
         !sum_fits_u8_domain(stats->awb_red_sum, stats->awb_red_count) ||
         !sum_fits_u8_domain(stats->awb_green_sum, stats->awb_green_count) ||
         !sum_fits_u8_domain(stats->awb_blue_sum, stats->awb_blue_count)))
        return 0;
    if (stats->valid_mask & ISP_STATS_VALID_AWB_ZONES) {
        uint32_t count;
        if (!stats->awb_zones || !stats->awb_grid_columns ||
            stats->awb_grid_columns > 32u || !stats->awb_grid_rows ||
            stats->awb_grid_rows > 24u) return 0;
        count = (uint32_t)stats->awb_grid_columns * stats->awb_grid_rows;
        if (stats->awb_zone_count != count) return 0;
        for (i = 0u; i < count; ++i) {
            const isp_awb_zone_stats_t *zone = &stats->awb_zones[i];
            if (!sum_fits_u8_domain(zone->red_sum, zone->red_count) ||
                !sum_fits_u8_domain(zone->green_sum, zone->green_count) ||
                !sum_fits_u8_domain(zone->blue_sum, zone->blue_count) ||
                zone->underexposed_count > zone->sample_count ||
                zone->saturated_count > zone->sample_count) return 0;
        }
        if ((tuning->version == ISP_TUNING_SCHEMA_V2 ||
             tuning->version == ISP_TUNING_SCHEMA_V3 ||
             ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version)) &&
            (stats->awb_grid_columns != tuning->awb.grid_columns ||
             stats->awb_grid_rows != tuning->awb.grid_rows)) return 0;
    }
    return 1;
}

static isp_status_t normalize(const isp_driver_ops_t *driver,
                               const isp_sensor_limits_t *limits, isp_controls_t *controls)
{
    isp_controls_t before = *controls;
    isp_status_t status;
    if (!controls_valid(limits, controls)) return ISP_EINVAL;
    if (driver->normalize_controls) {
        status = driver->normalize_controls(driver->user, controls);
        if (status != ISP_OK) return status;
    }
    if (!controls_valid(limits, controls) ||
        controls->wb_red_q8 != before.wb_red_q8 || controls->wb_blue_q8 != before.wb_blue_q8 ||
        controls->focus_valid != before.focus_valid || controls->focus_position != before.focus_position)
        return ISP_EINVAL;
    return ISP_OK;
}

isp_status_t isp_sdk_set_initial_controls(isp_sdk_t *sdk, const isp_controls_t *controls)
{
    isp_controls_t normalized;
    isp_status_t status;
    if (!sdk || sdk->state != ISP_SDK_READY) return ISP_ESTATE;
    if (!controls) return ISP_EINVAL;
    normalized = *controls;
    status = normalize(&sdk->driver, &sdk->package.sensor_mode.limits, &normalized);
    if (status != ISP_OK) return status;
    sdk->controls = normalized;
    return ISP_OK;
}

static void initial_iq_triggers(const isp_sdk_t *sdk, isp_iq_trigger_context_t *triggers)
{
    memset(triggers, 0, sizeof(*triggers));
    triggers->valid_mask = ISP_IQ_TRIGGER_VALID_GAIN;
    triggers->analog_gain_q8 = sdk->controls.analog_gain_q8;
    if (sdk->awb_cct_kelvin) {
        triggers->valid_mask |= ISP_IQ_TRIGGER_VALID_CCT;
        triggers->cct_kelvin = sdk->awb_cct_kelvin;
    }
    /* No measured luma exists before the first frame. Exposure Index must not
     * be mislabeled as a measured Lux Index to choose tuning regions. */
}

isp_status_t isp_sdk_initial_iq_triggers(const isp_sdk_t *sdk,
                                        isp_iq_trigger_context_t *triggers)
{
    if (!sdk || !triggers) return ISP_EINVAL;
    if (sdk->state != ISP_SDK_READY) return ISP_ESTATE;
    initial_iq_triggers(sdk, triggers);
    return ISP_OK;
}

isp_status_t isp_sdk_init(isp_sdk_t *sdk, const isp_driver_ops_t *driver,
                          const isp_package_t *package, uint32_t actual_hw_id)
{
    isp_status_t status;
    isp_static_cfg_t initial_iq;
    isp_controls_t initial = {0};
    const isp_sensor_limits_t *limits;
    const isp_tuning_t *tuning;
    if (!sdk || !driver || !package || actual_hw_id == 0u ||
        package->hw_id != actual_hw_id || !driver->init ||
        !driver->start || !driver->stop || !driver->queue_frame)
        return ISP_EINVAL;
    limits = &package->sensor_mode.limits;
    tuning = &package->tuning;
    if ((tuning->version != ISP_TUNING_SCHEMA_V1 &&
         tuning->version != ISP_TUNING_SCHEMA_V2 &&
         tuning->version != ISP_TUNING_SCHEMA_V3 &&
         tuning->version != ISP_TUNING_SCHEMA_V4 &&
         tuning->version != ISP_TUNING_SCHEMA_V5) ||
        tuning->ae_target_luma == 0u ||
        tuning->ae_speed_percent > 100u || tuning->awb_speed_percent > 100u ||
        limits->min_exposure_lines == 0u ||
        limits->min_exposure_lines > limits->max_exposure_lines ||
        limits->min_analog_gain_q8 == 0u ||
        limits->min_analog_gain_q8 > limits->max_analog_gain_q8 ||
        package->sensor_mode.control_latency_frames == 0u ||
        tuning->default_profile_id >
            (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version) ? 255u : 7u))
        return ISP_EINVAL;
    if ((tuning->version == ISP_TUNING_SCHEMA_V2 ||
         tuning->version == ISP_TUNING_SCHEMA_V3 ||
         ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version)) &&
        (!tuning->aec.grid_columns || tuning->aec.grid_columns > 32u ||
         !tuning->aec.grid_rows || tuning->aec.grid_rows > 24u ||
         tuning->aec.histogram_bins != ISP_AEC_HISTOGRAM_MAX_BINS ||
         tuning->aec.anti_flicker_mask > 3u ||
         (tuning->aec.anti_flicker_hz != 0u &&
          ((tuning->aec.anti_flicker_hz == 50u &&
            !(tuning->aec.anti_flicker_mask & 1u)) ||
           (tuning->aec.anti_flicker_hz == 60u &&
            !(tuning->aec.anti_flicker_mask & 2u)) ||
           (tuning->aec.anti_flicker_hz != 50u &&
            tuning->aec.anti_flicker_hz != 60u))) ||
         tuning->aec.exposure_priority > ISP_AEC_GAIN_THEN_EXPOSURE_TIME ||
         !tuning->awb.grid_columns || tuning->awb.grid_columns > 32u ||
         !tuning->awb.grid_rows || tuning->awb.grid_rows > 24u ||
         tuning->awb.reject_underexposed > 1u || tuning->awb.reject_saturated > 1u ||
         !tuning->awb.illuminant_mask || (tuning->awb.illuminant_mask & ~0x0Fu) ||
         tuning->awb.min_gain_q8 < 128u || tuning->awb.max_gain_q8 > 1024u ||
         tuning->awb.min_gain_q8 > tuning->awb.max_gain_q8))
        return ISP_EINVAL;
    if (isp_awb_screening_validate(&tuning->awb) != ISP_OK) return ISP_EINVAL;
    if (tuning->version == ISP_TUNING_SCHEMA_V5 &&
        !tuning->aec_extended.valid) return ISP_EINVAL;
    if (ISP_TUNING_SCHEMA_HAS_PIPELINE(tuning->version) &&
        (package->pipeline.count != (tuning->version == ISP_TUNING_SCHEMA_V3 ?
                                     ISP_PIPELINE_BLOCK_V3_COUNT :
                                     ISP_PIPELINE_BLOCK_MAX) ||
         !driver->configure_pipeline))
        return ISP_EINVAL;
    initial.exposure_lines = limits->min_exposure_lines;
    initial.analog_gain_q8 = limits->min_analog_gain_q8;
    initial.wb_red_q8 = initial.wb_blue_q8 = 256u;
    status = isp_ae_startup_controls(&package->sensor_mode, tuning, &initial);
    if (status != ISP_OK) return status;
    status = isp_awb_startup_controls(tuning, &initial);
    if (status != ISP_OK) return status;
    status = normalize(driver, limits, &initial);
    if (status != ISP_OK) return status;
    memset(&initial_iq, 0, sizeof(initial_iq));
    if (!ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version)) {
        status = isp_iq_select(&package->iq, ISP_MODE_LINEAR, tuning->default_profile_id,
                               initial.analog_gain_q8, &initial_iq);
        if (status != ISP_OK) return status;
    }
    memset(sdk, 0, sizeof(*sdk));
    sdk->driver = *driver;
    sdk->package = *package;
    sdk->control_latency_frames = package->sensor_mode.control_latency_frames;
    sdk->mode = ISP_MODE_LINEAR;
    sdk->profile_id = tuning->default_profile_id;
    sdk->controls = initial;
    if (tuning->awb.startup_enabled) {
        sdk->awb_cct_kelvin = tuning->awb.startup_cct_kelvin;
        sdk->awb_cct_is_initial = 1u;
    }
    status = driver->init(driver->user, &package->sensor_mode, &initial_iq);
    if (status != ISP_OK) {
        sdk->state = ISP_SDK_FAULT;
        return status;
    }
    if (ISP_TUNING_SCHEMA_HAS_PIPELINE(tuning->version)) {
        if (sdk->driver.configure_baseline) {
            isp_frame_request_t baseline = {0};
            baseline.mode = sdk->mode;
            baseline.profile_id = sdk->profile_id;
            baseline.controls = sdk->controls;
            baseline.iq = initial_iq;
            baseline.pipeline = &sdk->package.pipeline;
            initial_iq_triggers(sdk, &baseline.iq_triggers);
            status = sdk->driver.configure_baseline(sdk->driver.user, &baseline);
            if (status != ISP_OK) {
                sdk->state = ISP_SDK_FAULT;
                return status;
            }
        }
        status = sdk->driver.configure_pipeline(sdk->driver.user,
                                                &sdk->package.pipeline);
        if (status != ISP_OK) {
            sdk->state = ISP_SDK_FAULT;
            return status;
        }
    }
    if (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(tuning->version) && sdk->driver.configure_statistics) {
        status = sdk->driver.configure_statistics(sdk->driver.user, &sdk->package.tuning);
        if (status != ISP_OK) {
            sdk->state = ISP_SDK_FAULT;
            return status;
        }
    }
    sdk->state = ISP_SDK_READY;
    return ISP_OK;
}

isp_status_t isp_sdk_set_3a(isp_sdk_t *sdk, const isp_3a_ops_t *algorithm)
{
    if (!sdk || sdk->state != ISP_SDK_READY) return ISP_ESTATE;
    if (!algorithm ||
        (algorithm->abi_version != ISP_3A_ABI_VERSION &&
         algorithm->abi_version != ISP_3A_ABI_VERSION_LEGACY) ||
        (algorithm->abi_version == ISP_3A_ABI_VERSION_LEGACY &&
         !algorithm->process) ||
        (algorithm->abi_version == ISP_3A_ABI_VERSION &&
         !algorithm->process && !algorithm->process_with_debug)) return ISP_EINVAL;

    /* ABI v2 callers may pass the shorter pre-debug structure. Copy its
     * original fields explicitly and only read the appended callback for v3. */
    memset(&sdk->algorithm, 0, sizeof(sdk->algorithm));
    sdk->algorithm.abi_version = algorithm->abi_version;
    sdk->algorithm.user = algorithm->user;
    sdk->algorithm.process = algorithm->process;
    if (algorithm->abi_version == ISP_3A_ABI_VERSION)
        sdk->algorithm.process_with_debug = algorithm->process_with_debug;
    return ISP_OK;
}

isp_status_t isp_sdk_start(isp_sdk_t *sdk)
{
    isp_status_t status;
    if (!sdk || sdk->state != ISP_SDK_READY) return ISP_ESTATE;
    status = sdk->driver.start(sdk->driver.user);
    if (status != ISP_OK) {
        sdk->state = ISP_SDK_FAULT;
        return status;
    }
    sdk->have_frame = 0u;
    memset(&sdk->aec_state, 0, sizeof(sdk->aec_state));
    memset(&sdk->awb_state, 0, sizeof(sdk->awb_state));
    sdk->state = ISP_SDK_STREAMING;
    return ISP_OK;
}

isp_status_t isp_sdk_on_stats(isp_sdk_t *sdk, const isp_stats_t *stats)
{
    if (!sdk) return ISP_ESTATE;
    return isp_sdk_on_stats_with_controls(sdk, stats, &sdk->controls);
}

isp_status_t isp_sdk_on_stats_with_controls(isp_sdk_t *sdk, const isp_stats_t *stats,
                                           const isp_controls_t *effective)
{
    return isp_sdk_on_stats_with_controls_debug(sdk, stats, effective, NULL);
}

isp_status_t isp_sdk_on_stats_with_controls_debug(
    isp_sdk_t *sdk, const isp_stats_t *stats, const isp_controls_t *effective,
    isp_3a_debug_result_t *debug_result)
{
    isp_frame_request_t request;
    isp_status_t status;
    isp_3a_debug_result_t local_debug = {0};
    isp_aec_state_t next_aec_state;
    isp_awb_state_t next_awb_state;
    uint32_t next_cct;
    uint8_t next_cct_is_initial;
    isp_3a_debug_result_t *result_debug = debug_result ? debug_result : &local_debug;
    if (debug_result) memset(debug_result, 0, sizeof(*debug_result));
    if (!sdk || !stats || sdk->state != ISP_SDK_STREAMING) return ISP_ESTATE;
    if (!effective) return ISP_EINVAL;
    if (!stats_valid(stats, &sdk->package.tuning)) return ISP_EINVAL;
    next_aec_state = sdk->aec_state;
    next_awb_state = sdk->awb_state;
    next_cct = sdk->awb_cct_kelvin;
    next_cct_is_initial = sdk->awb_cct_is_initial;
    if ((sdk->have_frame && stats->frame_id <= sdk->last_frame_id) ||
        stats->frame_id > UINT64_MAX - sdk->control_latency_frames)
        return ISP_EINVAL;
    request.target_frame_id = stats->frame_id + sdk->control_latency_frames;
    request.context_id = (uint32_t)request.target_frame_id;
    request.controls = *effective;
    memset(&request.iq_triggers, 0, sizeof(request.iq_triggers));
    request.iq_triggers.source_frame_id = stats->frame_id;
    request.iq_triggers.source_context_id = stats->context_id;
    request.mode = sdk->mode;
    request.profile_id = sdk->profile_id;
    request.pipeline = &sdk->package.pipeline;
    if (sdk->algorithm.process_with_debug) {
        status = sdk->algorithm.process_with_debug(sdk->algorithm.user, stats,
                     &sdk->package.sensor_mode.limits, &sdk->package.tuning,
                     &request.controls, result_debug);
        if (status != ISP_OK) return status;
    } else if (sdk->algorithm.process) {
        status = sdk->algorithm.process(sdk->algorithm.user, stats,
                     &sdk->package.sensor_mode.limits, &sdk->package.tuning,
                     &request.controls);
        if (status != ISP_OK) return status;
    } else {
        isp_ae_update_for_mode_stateful(stats, &sdk->package.sensor_mode,
                                     &sdk->package.tuning, &request.controls,
                                     &next_aec_state, result_debug);
        isp_awb_update_for_lux_stateful_debug(stats, &sdk->package.tuning, &request.controls,
            (result_debug->valid_mask & ISP_3A_DEBUG_VALID_LUX_INDEX) ?
                result_debug->lux_index_q16_16 : 0, &next_awb_state, result_debug);
    }
    if (result_debug->valid_mask & ISP_3A_DEBUG_VALID_LUX_INDEX) {
        request.iq_triggers.valid_mask |= ISP_IQ_TRIGGER_VALID_LUX;
        request.iq_triggers.lux_index_q16_16 = result_debug->lux_index_q16_16;
    } else if (result_debug->valid_mask & ISP_3A_DEBUG_VALID_EXPOSURE_INDEX) {
        int32_t lux_index;
        if (isp_3a_compute_lux_index_q16_16(result_debug->exposure_index,
                stats->mean_luma, sdk->package.tuning.ae_target_luma,
                &lux_index) == ISP_OK) {
            request.iq_triggers.valid_mask |= ISP_IQ_TRIGGER_VALID_LUX;
            request.iq_triggers.lux_index_q16_16 = lux_index;
            result_debug->valid_mask |= ISP_3A_DEBUG_VALID_LUX_INDEX;
            result_debug->lux_index_q16_16 = lux_index;
        }
    }
    if (!(result_debug->valid_mask & ISP_3A_DEBUG_VALID_CCT) && next_cct) {
        result_debug->valid_mask |= ISP_3A_DEBUG_VALID_CCT;
        if (next_cct_is_initial) result_debug->valid_mask |= ISP_3A_DEBUG_CCT_INITIAL;
        result_debug->cct_kelvin = next_cct;
    }
    if (result_debug->valid_mask & ISP_3A_DEBUG_VALID_CCT) {
        if (result_debug->cct_kelvin < 1000u || result_debug->cct_kelvin > 20000u)
            return ISP_EINVAL;
        request.iq_triggers.valid_mask |= ISP_IQ_TRIGGER_VALID_CCT;
        request.iq_triggers.cct_kelvin = result_debug->cct_kelvin;
        next_cct = result_debug->cct_kelvin;
        next_cct_is_initial = (result_debug->valid_mask & ISP_3A_DEBUG_CCT_INITIAL) != 0u;
    }
    status = normalize(&sdk->driver, &sdk->package.sensor_mode.limits, &request.controls);
    if (status != ISP_OK) return status;
    /* Lux/CCT describe the scene measured in stats frame N. Gain-dependent
     * IQ must match the sensor controls requested for N + latency, including
     * the sensor's quantization, rather than reuse the gain of frame N. */
    request.iq_triggers.valid_mask |= ISP_IQ_TRIGGER_VALID_GAIN;
    request.iq_triggers.analog_gain_q8 = request.controls.analog_gain_q8;
    memset(&request.iq, 0, sizeof(request.iq));
    if (!ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(sdk->package.tuning.version)) {
        status = isp_iq_select(&sdk->package.iq, request.mode, request.profile_id,
                               request.controls.analog_gain_q8, &request.iq);
        if (status != ISP_OK) return status;
    }
    status = sdk->driver.queue_frame(sdk->driver.user, &request);
    if (status != ISP_OK) return status;
    sdk->controls = request.controls;
    sdk->aec_state = next_aec_state;
    sdk->awb_state = next_awb_state;
    sdk->awb_cct_kelvin = next_cct;
    sdk->awb_cct_is_initial = next_cct_is_initial;
    sdk->last_frame_id = stats->frame_id;
    sdk->have_frame = 1u;
    return ISP_OK;
}

isp_status_t isp_sdk_stop(isp_sdk_t *sdk)
{
    isp_status_t status;
    if (!sdk || sdk->state != ISP_SDK_STREAMING) return ISP_ESTATE;
    status = sdk->driver.stop(sdk->driver.user);
    sdk->state = status == ISP_OK ? ISP_SDK_READY : ISP_SDK_FAULT;
    return status;
}
