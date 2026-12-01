/* Executes the handed-off RV32 archive, without ISP MMIO or sensor feedback. */
#include "neon_camera_jobs.h"
#include "fpt_iq.h"
#include "neon_camera_iq.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "fx1_fw.h"
#include <stdalign.h>
#include <string.h>
extern const unsigned char camera_sensor_bin[], camera_sensor_bin_end[];
extern const unsigned char camera_tuning_bin[], camera_tuning_bin_end[];
static alignas(16) unsigned char workspace[512u * 1024u];
static unsigned char corrupt[32768];
static neon_fpt_3a_adapter_t adapter;
static neon_camera_stats_snapshot_t statistics;
static neon_camera_pipeline_t pipeline;
static fpt_iq_profile_t iq_profile;
static fx1_isp_profile_t native_profile;
static unsigned pending_samples;
static neon_camera_result_t fixture_read(void *device,unsigned engine,struct neon_isp_stats_sample *sample)
{
    (void)device;
    if(engine>1 || !(pending_samples&(1u<<engine))) return NEON_CAMERA_NO_DATA;
    pending_samples &= ~(1u<<engine); sample->engine=(neon_isp_stats_engine_t)engine;
    if(engine==0) sample->data.aec=statistics.aec; else sample->data.awb=statistics.awb;
    return NEON_CAMERA_OK;
}
static void check(bool pass, uint32_t code) { if (!pass) fx1_fail(code); }

static void probe_iq(const fpt_3a_info_t *info, size_t sensor_bytes, size_t tuning_bytes)
{
    fpt_iq_config_t config = {
        .abi_version = FPT_IQ_ABI_VERSION, .width = info->sensor_width,
        .height = info->sensor_height, .raw_bits = info->sensor_raw_bits,
        .bayer_pattern = info->sensor_bayer_pattern
    };
    check(fpt_iq_context_size() <= sizeof(workspace), 0xc320);
    check(fpt_iq_init(workspace, sizeof(workspace), &config, camera_sensor_bin, sensor_bytes,
        camera_tuning_bin, tuning_bytes) == FPT_IQ_OK, 0xc321);
    check(fpt_iq_resolve(workspace, NULL, &iq_profile) == FPT_IQ_OK, 0xc322);
    check(iq_profile.blc.enabled && iq_profile.lsc.enabled && iq_profile.wb.enabled &&
        iq_profile.ccm.enabled && iq_profile.gamma.enabled && iq_profile.ee.enabled &&
        !iq_profile.bpc.enabled && !iq_profile.dg.enabled && !iq_profile.noise.enabled &&
        iq_profile.lsc.gain_q18[0] && iq_profile.gamma.curve[255] &&
        iq_profile.output.width == config.width && iq_profile.output.height == config.height, 0xc323);

    const fpt_iq_triggers_t triggers = {
        .valid = FPT_IQ_GAIN_VALID | FPT_IQ_LUX_VALID | FPT_IQ_CCT_VALID | FPT_IQ_WB_VALID,
        .analog_gain_q8 = 768, .lux_index_q16_16 = 100 * 65536, .cct_kelvin = 5000,
        .wb_red_q8 = 384, .wb_blue_q8 = 448
    };
    check(fpt_iq_resolve(workspace, &triggers, &iq_profile) == FPT_IQ_OK &&
        iq_profile.wb.gain_q8[0] == triggers.wb_red_q8 &&
        iq_profile.wb.gain_q8[2] == triggers.wb_blue_q8, 0xc324);
    fpt_iq_reset(workspace);
    check(fpt_iq_resolve(workspace, NULL, &iq_profile) == FPT_IQ_E_STATE, 0xc325);
    neon_fpt_iq_adapter_t iq_adapter={0};
    check(neon_fpt_iq_init(&iq_adapter,workspace,sizeof(workspace),&config,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes)==FPT_IQ_OK,0xc326);
    check(neon_fpt_iq_startup(&iq_adapter,info,&native_profile.iq)==FPT_IQ_OK,0xc327);
    native_profile.abi=FX1_ISP_PROFILE_ABI;
    check(native_profile.iq.wb.gain_q8[0]==info->initial.wb_red_q8 &&
        native_profile.iq.wb.gain_q8[2]==info->initial.wb_blue_q8,0xc328);
    check(fx1_isp_iq_valid(&native_profile),0xc329);
    fpt_3a_result_t proposal={.flags=FPT_3A_RESULT_LUX_VALID|FPT_3A_RESULT_CCT_VALID,
        .lux_index_q16_16=100*65536,.cct_kelvin=5000,.proposed=info->initial};
    proposal.proposed.analog_gain_q8=1024;
    check(neon_fpt_iq_resolve(&iq_adapter,&proposal,&info->initial,&native_profile.iq)==FPT_IQ_OK,0xc32a);
    check(fx1_isp_iq_valid(&native_profile),0xc32b);
    neon_fpt_iq_reset(&iq_adapter);config.width+=2;
    check(neon_fpt_iq_init(&iq_adapter,workspace,sizeof(workspace),&config,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes)==FPT_IQ_E_MODE,0xc32c);
    fx1_puts("[PASS] IQ_ADAPTER: authored startup WB, measured-gain resolve, native validation, wrong-mode refusal\n");
    fx1_log_hex("IQ_PROFILE_BYTES", sizeof(iq_profile));
    fx1_puts("[PASS] IQ_PACKAGE_PROBE: baseline, triggers and reset via release ABI\n");
}

int main(void)
{
    size_t sensor_bytes = (size_t)(camera_sensor_bin_end - camera_sensor_bin);
    size_t tuning_bytes = (size_t)(camera_tuning_bin_end - camera_tuning_bin);
    fx1_log_hex("3A_WORKSPACE_BYTES", (uint32_t)fpt_3a_context_size());
    fx1_log_hex("3A_WORKSPACE_ALIGNMENT", (uint32_t)fpt_3a_context_alignment());
    check(fpt_3a_context_size() <= sizeof(workspace), 0xc301);
    fpt_3a_config_t c = {FPT_3A_ABI_VERSION,64,48,12,0,FPT_3A_REPLAY};
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes,1,0) == FPT_3A_OK, 0xc302);
    fpt_3a_info_t info = adapter.info;
    fx1_log_hex("3A_SENSOR_WIDTH",info.sensor_width); fx1_log_hex("3A_SENSOR_HEIGHT",info.sensor_height);
    fx1_log_hex("3A_SENSOR_RAW_BITS",info.sensor_raw_bits); fx1_log_hex("3A_SENSOR_BAYER",info.sensor_bayer_pattern);
    fx1_log_hex("3A_AWB_UE_RAW12",info.awb_ue_raw12); fx1_log_hex("3A_AWB_OE_RAW12",info.awb_oe_raw12);
    fx1_log_hex("3A_AEC_COLUMNS",info.aec_columns); fx1_log_hex("3A_AEC_ROWS",info.aec_rows);
    fx1_log_hex("3A_AWB_COLUMNS",info.awb_columns); fx1_log_hex("3A_AWB_ROWS",info.awb_rows);
    /* Synthetic ABI exercise only: these are test-fixture samples/controls,
     * not measurements from the ISP or evidence of sensor feedback. */
    statistics.key=(neon_camera_stats_key_t){.generation=1,.frame=1,.profile=7,.context={10,20,30}};
    statistics.aec.identity=(neon_isp_stats_identity_t){.frame=1,.context=10,.profile=7,.width=64,.height=48,.valid=true};
    statistics.awb.identity=statistics.aec.identity; statistics.awb.identity.context=20;
    statistics.aec.columns=info.aec_columns; statistics.aec.rows=info.aec_rows;
    statistics.aec.zone_width=64u/info.aec_columns; statistics.aec.zone_height=48u/info.aec_rows;
    check(statistics.aec.zone_width*info.aec_columns==64u && statistics.aec.zone_height*info.aec_rows==48u,0xc308);
    statistics.aec.domain=1; statistics.aec.global.sum=UINT64_C(3072000); statistics.aec.global.count=3072;
    statistics.aec.histogram[15]=3072;
    for (uint32_t i=0;i<info.aec_columns*info.aec_rows;++i) {
        statistics.aec.zones[i].count=statistics.aec.zone_width*statistics.aec.zone_height;
        statistics.aec.zones[i].sum=statistics.aec.zones[i].count*1000u;
    }
    statistics.awb.columns=info.awb_columns; statistics.awb.rows=info.awb_rows;
    for (uint32_t i=0;i<info.awb_columns*info.awb_rows;++i) {
        statistics.awb.zones[i]=(neon_isp_awb_zone_t){1000,1000,1000,1};
    }
    fpt_3a_result_t result; fpt_3a_status_t library_status;
    check(neon_fpt_3a_process(&adapter,&statistics,&info.initial,true,&result,&library_status)==NEON_CAMERA_OK,0xc309);
    check((result.flags&FPT_3A_RESULT_REPLAY)!=0,0xc30a);
    fx1_log_hex("3A_SYNTHETIC_RESULT_FLAGS",result.flags);
    check(neon_fpt_3a_process(&adapter,&statistics,&info.initial,true,&result,&library_status)==NEON_CAMERA_STALE,0xc30b);
    neon_fpt_3a_reset(&adapter);
    /* Same synthetic measurements through owner assembly and bounded compute
     * envelopes, linked to the real RV32 archive. No hardware feedback claim. */
    neon_camera_pipeline_config_t pc={.algorithm=c,.workspace=workspace,.workspace_bytes=sizeof(workspace),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=sensor_bytes,.tuning_bin=camera_tuning_bin,.tuning_bytes=tuning_bytes,
        .engines=3,.timeout_ticks=100};
    check(neon_camera_pipeline_init(&pipeline,&pc)==NEON_CAMERA_OK,0xc310);
    check(neon_camera_pipeline_start(&pipeline,1,0)==NEON_CAMERA_OK,0xc311);
    static const neon_isp_session_backend_t fixture={.read_stats=fixture_read};
    pending_samples=3;
    for(unsigned i=0;i<3;++i) (void)neon_camera_pipeline_pump(&pipeline,&fixture,&pipeline,0);
    neon_camera_capture_evidence_t evidence={.key=statistics.key,.source_sequence=1,
        .effective=info.initial,.controls_valid=true,.capture_valid=true,.source_sequence_valid=true};
    check(neon_camera_pipeline_capture(&pipeline,&evidence,0)==NEON_CAMERA_OK,0xc312);
    neon_camera_compute_job_t job; neon_camera_compute_result_t computed;
    check(neon_camera_pipeline_job(&pipeline,0,&job)==NEON_CAMERA_OK,0xc313);
    neon_camera_pipeline_compute(&pipeline,&job,&computed);
    check(computed.result==NEON_CAMERA_OK,0xc314);
    check(neon_camera_pipeline_complete(&pipeline,&computed,1)==NEON_CAMERA_OK,0xc315);
    check(neon_camera_pipeline_collect(&pipeline,&computed)==NEON_CAMERA_OK,0xc316);
    check(computed.proposal.flags==result.flags,0xc317);
    fx1_log_hex("PIPELINE_SYNTHETIC_RESULT_FLAGS",computed.proposal.flags);
    fx1_log_hex("PIPELINE_RESOURCE_BYTES",sizeof(pipeline));
    neon_camera_pipeline_stop(&pipeline); neon_fpt_3a_reset(&pipeline.adapter);
    c = (fpt_3a_config_t){FPT_3A_ABI_VERSION,info.sensor_width,info.sensor_height,info.sensor_raw_bits,info.sensor_bayer_pattern,0};
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes,1,0) == FPT_3A_OK, 0xc303);
    neon_fpt_3a_reset(&adapter);
    c.width += 2;
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes,1,0) == FPT_3A_E_MODE, 0xc304);
    c.width -= 2;
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes-1u,
        camera_tuning_bin,tuning_bytes,1,0) == FPT_3A_E_BINARY, 0xc305);
    check(tuning_bytes <= sizeof(corrupt), 0xc306);
    memcpy(corrupt,camera_tuning_bin,tuning_bytes); corrupt[tuning_bytes-1u] ^= 1u;
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        corrupt,tuning_bytes,1,0) == FPT_3A_E_BINARY, 0xc307);
    memcpy(corrupt,camera_tuning_bin,tuning_bytes); corrupt[4]^=0x7fu;
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        corrupt,tuning_bytes,1,0) == FPT_3A_E_BINARY, 0xc30c);
    check(neon_fpt_3a_init(&adapter,workspace,sizeof(workspace),&c,camera_sensor_bin,sensor_bytes,
        camera_tuning_bin,tuning_bytes-1u,1,0) == FPT_3A_E_BINARY, 0xc30d);
    probe_iq(&info, sensor_bytes, tuning_bytes);
    fx1_puts("[PASS] 3A_PACKAGE_PROBE: real archive, strict/replay init, synthetic adapter + pipeline jobs, wrong mode/version, truncated/corrupt binaries\n");
    fx1_pass();
}
