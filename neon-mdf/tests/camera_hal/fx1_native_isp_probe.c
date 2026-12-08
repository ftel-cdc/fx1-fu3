/* Real native-archive execution probe. Synthetic statistics only;
 * no MMIO, board sensor, CSI, SDK lifecycle or camera acceptance. */
#include "fx1_camera_stream_board.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#ifdef NEON_CAMERA_NATIVE_HOST_TEST
#include <stdio.h>
#include <stdlib.h>
static void fx1_log_hex(const char *name,uint32_t value) { printf("%s=%u\n",name,value); }
static void fx1_puts(const char *value) { fputs(value,stdout); }
static _Noreturn void fx1_fail(uint32_t code) { fprintf(stderr,"FAIL native probe: %#x\n",code);exit(1); }
static _Noreturn void fx1_pass(void) { exit(0); }
#else
#include "fx1_fw.h"
#endif
#include <string.h>
extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static neon_isp_3a_workspace_t ae_workspace;
static neon_isp_iq_workspace_t iq_workspace;
static neon_camera_pipeline_t pipeline;
static fx1_isp_profile_t profile;
static neon_camera_stats_snapshot_t sample;
static void check(bool good,uint32_t code) { if(!good) fx1_fail(code); }
int main(void)
{
    fx1_log_hex("NATIVE_PACKAGE_SIZE",(uint32_t)sizeof(isp_package_t));
    fx1_log_hex("NATIVE_PACKAGE_ALIGN",(uint32_t)_Alignof(isp_package_t));
    fx1_log_hex("RECEIVER_PROFILE_ALIGN",(uint32_t)_Alignof(fx1_isp_profile_t));
    fx1_log_hex("COMPUTE_JOB_SIZE",(uint32_t)sizeof(neon_camera_compute_job_t));
    fx1_log_hex("COMPUTE_RESULT_SIZE",(uint32_t)sizeof(neon_camera_compute_result_t));
    fx1_log_hex("NATIVE_AE_SIZE",(uint32_t)sizeof(ae_workspace));
    fx1_log_hex("NATIVE_AE_ALIGN",(uint32_t)_Alignof(neon_isp_3a_workspace_t));
    fx1_log_hex("NATIVE_IQ_SIZE",(uint32_t)sizeof(iq_workspace));
    fx1_log_hex("NATIVE_IQ_ALIGN",(uint32_t)_Alignof(neon_isp_iq_workspace_t));
    fx1_log_hex("NATIVE_PIPELINE_SIZE",(uint32_t)sizeof(pipeline));
    fx1_log_hex("RECEIVER_PROFILE_SIZE",(uint32_t)sizeof(profile));
    neon_camera_pipeline_config_t c={
        .algorithm={NEON_ISP_3A_ABI_VERSION,FX1_CAMERA_SENSOR_WIDTH,FX1_CAMERA_SENSOR_HEIGHT,
            FX1_CAMERA_SENSOR_RAW_BITS,FX1_CAMERA_SENSOR_CFA,NEON_ISP_3A_REPLAY},
        .workspace=&ae_workspace,.workspace_bytes=sizeof(ae_workspace),
        .iq_workspace=&iq_workspace,.iq_workspace_bytes=sizeof(iq_workspace),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=(size_t)(camera_sensor_bin_end-camera_sensor_bin),
        .tuning_bin=camera_tuning_bin,.tuning_bytes=(size_t)(camera_tuning_bin_end-camera_tuning_bin),
        .engines=3,.timeout_ticks=20};
    check(neon_camera_pipeline_init(&pipeline,&c)==NEON_CAMERA_OK,0xc401);
    check(neon_camera_pipeline_prepare(&pipeline,&profile.iq)==NEON_CAMERA_OK,0xc402);
    profile.abi=FX1_ISP_PROFILE_ABI;
    fx1_log_hex("PACKAGE_PIPELINE_BLOCKS",ae_workspace.package.pipeline.count);
    fx1_log_hex("PACKAGE_CNF_ENABLED",profile.iq.cnf.enabled);
    fx1_log_hex("PACKAGE_DG_ENABLED",profile.iq.dg.enabled);
    fx1_log_hex("PACKAGE_GTM_ENABLED",profile.iq.gtm.enabled);
    check(ae_workspace.package.pipeline.count==16,0xc411);
    check(fx1_isp_iq_valid(&profile),0xc403);
    /* Validate all sixteen mapped blocks against receiver backend constraints. */
    neon_isp_session_config_t geometry={.source=NEON_ISP_SOURCE_STREAM,.input_policy=NEON_ISP_INPUT_PAD,
        .width=c.algorithm.width,.height=c.algorithm.height,.raw_depth=10,.bayer_pattern=0,
        .y_stride=profile.iq.output.y_stride_bytes,.uv_stride=profile.iq.output.uv_stride_bytes};
    check(fx1_isp_iq_geometry(&profile,&geometry),0xc404);
    check(ae_workspace.package.sensor_id==274 && ae_workspace.package.mode_id==0,0xc405);
    sample.key=(neon_camera_stats_key_t){.generation=1,.frame=UINT32_MAX,.profile=1,.context={4,5,0}};
    sample.aec.identity=(neon_isp_stats_identity_t){.valid=true,.frame=UINT32_MAX,.profile=1,.context=4,
        .width=c.algorithm.width,.height=c.algorithm.height};
    sample.awb.identity=sample.aec.identity;sample.awb.identity.context=5;
    sample.aec.columns=pipeline.startup.aec_columns;sample.aec.rows=pipeline.startup.aec_rows;
    sample.aec.zone_width=(c.algorithm.width+sample.aec.columns-1u)/sample.aec.columns;
    sample.aec.zone_height=(c.algorithm.height+sample.aec.rows-1u)/sample.aec.rows;
    sample.aec.domain=1;sample.aec.native_depth=1;
    sample.awb.columns=pipeline.startup.awb_columns;sample.awb.rows=pipeline.startup.awb_rows;
    uint32_t population=c.algorithm.width*c.algorithm.height;
    sample.aec.global.count=population;sample.aec.global.sum=(uint64_t)population*1024;
    sample.aec.histogram[16]=population;
    for(unsigned i=0;i<sample.aec.columns*sample.aec.rows;++i) {
        uint32_t x=i%sample.aec.columns*sample.aec.zone_width,y=i/sample.aec.columns*sample.aec.zone_height;
        uint32_t w=c.algorithm.width-x,h=c.algorithm.height-y;
        if(w>sample.aec.zone_width) w=sample.aec.zone_width;
        if(h>sample.aec.zone_height) h=sample.aec.zone_height;
        sample.aec.zones[i].count=w*h;sample.aec.zones[i].sum=(uint64_t)w*h*1024;
    }
    neon_isp_3a_result_t result;
    neon_isp_3a_status_t status;
    isp_aec_state_t before=ae_workspace.ae;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,false,&result,&status)==NEON_CAMERA_NO_DATA,0xc412);
    sample.aec.histogram[16]=0;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_INVALID,0xc413);
    sample.aec.histogram[16]=population;
    sample.aec.zone_width=UINT32_MAX;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_UNSUPPORTED,0xc414);
    sample.aec.zone_width=(c.algorithm.width+sample.aec.columns-1u)/sample.aec.columns;
    sample.aec.global.count=0;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_INVALID,0xc406);
    check(!memcmp(&before,&ae_workspace.ae,sizeof(before)) && !pipeline.adapter.have_frame,0xc407);
    sample.aec.global.count=population;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_OK,0xc408);
    check((result.flags&NEON_ISP_3A_RESULT_AWB_HELD) && !(result.flags&NEON_ISP_3A_RESULT_CCT_VALID),0xc409);
    check(neon_isp_iq_resolve(&pipeline.iq_adapter,&result,&pipeline.startup.initial,&profile.iq)==NEON_ISP_IQ_OK,0xc40a);
    check(fx1_isp_iq_valid(&profile),0xc40b);
    neon_isp_3a_result_t invalid_cct=result;
    invalid_cct.flags|=NEON_ISP_3A_RESULT_CCT_VALID;invalid_cct.cct_kelvin=0;
    check(neon_isp_iq_resolve(&pipeline.iq_adapter,&invalid_cct,&pipeline.startup.initial,&profile.iq)!=NEON_ISP_IQ_OK,0xc415);
    /* IQ rejection consumes no second temporal update for this measured frame. */
    check(pipeline.adapter.have_frame && pipeline.adapter.last_frame==sample.key.frame,0xc416);
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_STALE,0xc40c);
    sample.key.frame=sample.aec.identity.frame=sample.awb.identity.frame=0;
    check(neon_isp_3a_process(&pipeline.adapter,&sample,&pipeline.startup.initial,true,&result,&status)==NEON_CAMERA_OK,0xc40d);
    check(pipeline.adapter.native_frame_sequence==UINT64_C(0x100000000),0xc40e);
    neon_isp_3a_reset(&pipeline.adapter);
    c.algorithm.bayer_pattern=3;
    check(neon_isp_3a_init(&pipeline.adapter,&ae_workspace,sizeof(ae_workspace),&c.algorithm,
        c.sensor_bin,c.sensor_bytes,c.tuning_bin,c.tuning_bytes,1,0)==NEON_ISP_3A_E_MODE,0xc40f);
    c.algorithm.bayer_pattern=0;
    check(neon_isp_3a_init(&pipeline.adapter,&ae_workspace,sizeof(ae_workspace),&c.algorithm,
        c.sensor_bin,c.sensor_bytes,c.tuning_bin,c.tuning_bytes-1u,1,0)==NEON_ISP_3A_E_BINARY,0xc410);
    fx1_puts("PASS real native archive execution with synthetic stats; no FPGA/sensor evidence\n");
    fx1_pass();
}
