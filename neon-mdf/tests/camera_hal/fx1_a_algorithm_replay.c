/* Sequential VP diagnostic: real leased statistics, external scalar AWB
 * populations, delivered AE/AWB + IQ archives, native profile APPLY.
 * One existing service/owner. No sensor actuation or throughput acceptance. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "fx1_isp/fx1_isp_csr.h"
#include <stdalign.h>
#include "a_awb_populations.h"

extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static alignas(16) unsigned char ae_workspace[131072],iq_workspace[131072],unused_worker_workspace[131072];
static neon_camera_freertos_t camera;
static neon_camera_pipeline_t drain_pipeline;
static neon_isp_session_backend_t probe_ops;
static fx1_isp_profile_t profile;
static neon_fpt_iq_adapter_t iq_adapter;
static fpt_3a_info_t info;
static neon_isp_aec_snapshot_t ae;
static neon_isp_awb_snapshot_t awb;
static fpt_3a_aec_zone_t ae_zones[FPT_3A_MAX_ZONES];
static fpt_3a_awb_zone_t awb_zones[256];
static uint32_t histogram[64],seen_frame,seen_engines;
static QueueHandle_t statistics_ready;
static void (*real_write)(void *,uint32_t,uint32_t);

static void check(bool ok,unsigned code) { if(!ok) fx1_fail(code); }
/* Owner-only wrapper delegates the complete lease/read/release unchanged.
 * No capture evidence is queued to the service compute worker in this probe.
 * After notification the application owns these copies until its next SUBMIT. */
static neon_camera_result_t probe_read_stats(void *device,unsigned engine,neon_isp_stats_sample_t *sample)
{
    neon_camera_result_t r=fx1_isp_backend_ops()->read_stats(device,engine,sample);
    if(r!=NEON_CAMERA_OK) return r;
    uint32_t frame=engine==0?sample->data.aec.identity.frame:sample->data.awb.identity.frame;
    if(frame!=seen_frame) { check(!seen_engines || seen_engines==3,0xca01);seen_frame=frame;seen_engines=0; }
    check(engine<2 && !(seen_engines&(1u<<engine)),0xca02);
    if(engine==0) ae=sample->data.aec; else awb=sample->data.awb;
    seen_engines|=1u<<engine;
    if(seen_engines==3) check(xQueueSend(statistics_ready,&frame,0)==pdTRUE,0xca03);
    return r;
}
/* Test-only allocator constraint: avoid VP resident 0; retain bank pin checks.
 * Does not alter reads, locks, confirmations or component implementation. */
static void probe_write(void *user,uint32_t offset,uint32_t value)
{
    fx1_isp_backend_t *b=&camera.backend;
    if(offset==FX1_ISP_LSC_PROFILE_SEL_OFFSET) {
        unsigned r;
        for(r=1;r<3;++r) {
            bool pinned=false;
            for(unsigned bank=0;bank<2;++bank)
                if(b->bank_resident_valid[bank] && b->bank_resident[bank]==r) pinned=true;
            if(!pinned) break;
        }
        check(r<3,0xca04);b->resident=(uint8_t)r;value=r;
        fx1_log_hex("A_LOAD_RESIDENT",r);
    }
    real_write(user,offset,value);
}
static neon_camera_reply_t command(neon_camera_command_t c)
{
    neon_camera_ticket_t t;neon_camera_reply_t r;TickType_t start=xTaskGetTickCount();
    check(neon_camera_freertos_enqueue(&camera,&c,&t)==NEON_CAMERA_OK,0xca10);
    while(neon_camera_freertos_collect(&camera,t,&r)==NEON_CAMERA_NO_DATA) {
        check(xTaskGetTickCount()-start<pdMS_TO_TICKS(10000),0xca11);vTaskDelay(1);
    }
    if(r.status.last_error!=NEON_CAMERA_OK) {
        fx1_log_hex("A_LAST_ERROR",r.status.last_error);fx1_log_hex("A_TUNE_ERROR",r.status.hardware.tune_error);
        fx1_log_hex("A_LSC_ERROR",r.status.hardware.lsc_error);fx1_log_hex("A_LOAD_STAGE",r.status.hardware.profile_load_stage);
        fx1_log_hex("A_LSC_STATUS",r.status.hardware.lsc_profile_status);fx1_fail(0xca12);
    }
    return r;
}
static void process_statistics(unsigned frame,unsigned profile_id)
{
    check(ae.identity.valid && awb.identity.valid && !ae.identity.overflow && !awb.identity.overflow,0xca20);
    check(ae.identity.frame==frame && awb.identity.frame==frame && ae.identity.profile==profile_id && awb.identity.profile==profile_id,0xca21);
    check(ae.identity.context==awb.identity.context && ae.identity.width==2686 && ae.identity.height==1518 &&
          awb.identity.width==2686 && awb.identity.height==1518 && ae.source==0 && ae.domain==1,0xca22);
    check(ae.columns==info.aec_columns && ae.rows==info.aec_rows && awb.columns==16 && awb.rows==16,0xca23);
    for(unsigned k=0;k<ae.columns*ae.rows;++k) {
        unsigned x=k%ae.columns*ae.zone_width,y=k/ae.columns*ae.zone_height;
        unsigned w=2686-x,h=1518-y;if(w>ae.zone_width)w=ae.zone_width;if(h>ae.zone_height)h=ae.zone_height;
        check(ae.zones[k].count<=UINT32_MAX && ae.zones[k].ue<=UINT32_MAX && ae.zones[k].oe<=UINT32_MAX,0xca24);
        ae_zones[k]=(fpt_3a_aec_zone_t){ae.zones[k].sum,(uint32_t)ae.zones[k].count,w*h,
                                     (uint32_t)ae.zones[k].ue,(uint32_t)ae.zones[k].oe};
    }
    uint32_t ue=0,oe=0;
    for(unsigned k=0;k<256;++k) {
        awb_zones[k]=(fpt_3a_awb_zone_t){awb.zones[k].red,awb.zones[k].green,awb.zones[k].blue,
            awb.zones[k].cells,a_populations[k][0],a_populations[k][1],a_populations[k][2]};
        ue+=a_populations[k][1];oe+=a_populations[k][2];
    }
    fx1_log_hex("A_HW_SCALAR_UE",ae.global.ue);fx1_log_hex("A_JSON_SCALAR_UE",ue);
    fx1_log_hex("A_HW_SCALAR_OE",ae.global.oe);fx1_log_hex("A_JSON_SCALAR_OE",oe);
    /* Sidecar is admissible only after the offline per-ROI validation and the
     * live global check agree. Qualified cell counts never replace populations. */
    unsigned populations_valid=A_SIDECAR_VALIDATED && ae.global.ue==ue && ae.global.oe==oe;
    for(unsigned k=0;k<64;++k) {check(ae.histogram[k]<=UINT32_MAX,0xca25);histogram[k]=(uint32_t)ae.histogram[k];}
    fpt_3a_stats_t s={.frame_id=frame,.context_id=ae.identity.context,.aec_sum=ae.global.sum,
        .aec_count=(uint32_t)ae.global.count,.sample_count=2686u*1518u,.ue_count=(uint32_t)ae.global.ue,
        .oe_count=(uint32_t)ae.global.oe,.aec_zone_count=ae.columns*ae.rows,.awb_zone_count=256,
        .aec_zones=ae_zones,.awb_zones=awb_zones,.histogram=histogram,.awb_populations_valid=populations_valid};
    fpt_3a_result_t result;
    check(fpt_3a_process(ae_workspace,&s,&info.initial,&result)==FPT_3A_OK,0xca26);
    fx1_log_hex("A_STATS_FRAME",frame);fx1_log_hex("A_STATS_PROFILE",profile_id);
    fx1_log_hex("A_AWB_POPULATIONS_VALID",populations_valid);fx1_log_hex("A_3A_FLAGS",result.flags);
    fx1_log_hex("A_LUMA",result.current_luma);fx1_log_hex("A_LUX_Q16",result.lux_index_q16_16);
    fx1_log_hex("A_CCT",result.cct_kelvin);fx1_log_hex("A_AWB_VALID_ROIS",result.awb_valid_rois);
    fx1_log_hex("A_WB_R",result.proposed.wb_red_q8);fx1_log_hex("A_WB_B",result.proposed.wb_blue_q8);
    fx1_log_hex("A_PROPOSED_EXPOSURE_REFERENCE_ONLY",result.proposed.exposure_lines);
    fx1_log_hex("A_PROPOSED_GAIN_REFERENCE_ONLY",result.proposed.analog_gain_q8);
    check(neon_fpt_iq_resolve(&iq_adapter,&result,&info.initial,&profile.iq)==FPT_IQ_OK,0xca27);
    fx1_log_hex("A_IQ_CCM_RR",(uint16_t)profile.iq.ccm.matrix_q3_9[0]);
}
static void archive_first(void)
{
    volatile uint32_t *dst=(volatile uint32_t *)0x90000000u;
    const volatile uint32_t *src=(const volatile uint32_t *)0x88000000u;
    for(unsigned k=0;k<2688u*1518u/4u;++k) dst[k]=src[k];
    dst=(volatile uint32_t *)0x90800000u;src=(const volatile uint32_t *)0x88800000u;
    for(unsigned k=0;k<2688u*759u/4u;++k) dst[k]=src[k];
    fx1_mb();
}
static void application(void *unused)
{
    (void)unused;fx1_puts("A_REPLAY: immutable RAW; JSON populations offline only; no sensor actuation\n");
    neon_camera_reply_t r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    check(r.result==NEON_CAMERA_PENDING,0xca30);uint64_t generation=r.status.generation;
    for(unsigned i=0;i<5;++i) {
        TickType_t start=xTaskGetTickCount();
        do {
            r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=generation,.input={.slot=i%4,.tag=100+i}});
            check(xTaskGetTickCount()-start<pdMS_TO_TICKS(10000),0xca31);
            if(r.result==NEON_CAMERA_BUSY)vTaskDelay(1);
        } while(r.result==NEON_CAMERA_BUSY);
        check(r.result==NEON_CAMERA_OK,0xca32);
        do {
            r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=generation});
            check(xTaskGetTickCount()-start<pdMS_TO_TICKS(10000),0xca33);
            if(r.result==NEON_CAMERA_NO_DATA)vTaskDelay(1);
        } while(r.result==NEON_CAMERA_NO_DATA);
        fx1_log_hex("A_ACQUIRE_RESULT",r.result);fx1_log_hex("A_ACQUIRE_FRAME",r.frame.identity.ingress_frame);
        fx1_log_hex("A_ACQUIRE_PROFILE",r.frame.identity.profile_id);
        check(r.result==NEON_CAMERA_OK && r.frame.identity.ingress_frame==i+1 && r.frame.identity.profile_id==7+i,0xca34);
        neon_camera_frame_t frame=r.frame;
        fx1_log_hex("A_OUTPUT_FRAME",frame.identity.ingress_frame);fx1_log_hex("A_OUTPUT_PROFILE",frame.identity.profile_id);
        fx1_log_hex("A_FRAME_LSC_STATUS",r.status.hardware.lsc_profile_status);
        unsigned stats_frame=0;
        check(xQueueReceive(statistics_ready,&stats_frame,pdMS_TO_TICKS(10000))==pdTRUE && stats_frame==i+1,0xca35);
        if(i==0) archive_first();
        process_statistics(i+1,7+i);
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=generation,.frame=frame});check(r.result==NEON_CAMERA_OK,0xca36);
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_COLLECT_REQUEST,.generation=generation});check(r.result==NEON_CAMERA_OK,0xca37);
        if(i<4) {
            TickType_t retry=xTaskGetTickCount();unsigned busy=0;
            do {
                r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_APPLY,.generation=generation,
                    .transaction={.profile={&profile,sizeof(profile),8+i},.mode=NEON_ISP_APPLY_NEXT}});
                check(xTaskGetTickCount()-retry<pdMS_TO_TICKS(10000),0xca3c);
                if(r.result==NEON_CAMERA_BUSY) {++busy;vTaskDelay(1);}
            } while(r.result==NEON_CAMERA_BUSY);
            fx1_log_hex("A_APPLY_BUSY_RETRIES",busy);fx1_log_hex("A_APPLY_RESULT",r.result);
            check(r.result==NEON_CAMERA_PENDING,0xca38);
            /* PENDING accepts the request; owner-published ARMED proves CSR
             * acceptance. Do not wait for APPLIED before supplying its SOF. */
            TickType_t queued=xTaskGetTickCount();
            do {
                vTaskDelay(1);
                r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS,.generation=generation});
                check(xTaskGetTickCount()-queued<pdMS_TO_TICKS(10000),0xca3b);
            } while(r.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED);
            check(r.status.profile_id==8+i && r.status.profile_pending,0xca3d);
            fx1_log_hex("A_APPLY_ARMED_FOR_FRAME",i+2);
        }
    }
    check(neon_camera_freertos_stop(&camera,generation)==NEON_CAMERA_PENDING,0xca39);
    neon_camera_status_t s;TickType_t start=xTaskGetTickCount();
    do {vTaskDelay(1);neon_camera_freertos_status(&camera,&s);check(s.last_error==NEON_CAMERA_OK && xTaskGetTickCount()-start<pdMS_TO_TICKS(10000),0xca3a);}while(s.claimed);
    fx1_puts("[PASS] A_ALGORITHM_REPLAY: 5 outputs, 5 AE/AWB+IQ calls, 4 feedback APPLY, STOP drained\n");fx1_pass();
}
int main(void)
{
    NEON_FX1_FreeRTOS_Init();
    size_t sn=camera_sensor_bin_end-camera_sensor_bin,tn=camera_tuning_bin_end-camera_tuning_bin;
    /* Library fixture describes post-formatter RGGB; external DDR is BGGR. */
    fpt_3a_config_t ac={FPT_3A_ABI_VERSION,2686,1518,12,0,FPT_3A_REPLAY};
    check(fpt_3a_init(ae_workspace,sizeof(ae_workspace),&ac,camera_sensor_bin,sn,camera_tuning_bin,tn,&info)==FPT_3A_OK,0xca40);
    check(info.awb_ue_raw12==272 && info.awb_oe_raw12==3744,0xca41);
    fx1_log_hex("A_PACKAGE_WIDTH",info.sensor_width);fx1_log_hex("A_PACKAGE_HEIGHT",info.sensor_height);
    fx1_log_hex("A_PACKAGE_DEPTH",info.sensor_raw_bits);fx1_log_hex("A_PACKAGE_CFA",info.sensor_bayer_pattern);
    fpt_iq_config_t ic={FPT_IQ_ABI_VERSION,2686,1518,12,0};
    fpt_iq_status_t iq_status=neon_fpt_iq_init(&iq_adapter,iq_workspace,sizeof(iq_workspace),&ic,camera_sensor_bin,sn,camera_tuning_bin,tn);
    fx1_log_hex("A_IQ_INIT_STATUS",iq_status);check(iq_status==FPT_IQ_OK,0xca42);
    profile.abi=FX1_ISP_PROFILE_ABI;
    check(neon_fpt_iq_startup(&iq_adapter,&info,&profile.iq)==FPT_IQ_OK,0xca43);
    profile.statistics=(fx1_isp_statistics_config_t){.engines=3,.context=0xa1,.ae_columns=info.aec_columns,.ae_rows=info.aec_rows,
        .awb_columns=16,.awb_rows=16,.ae_clip_max=4095,.ae_ue=272,.ae_oe=3744,.awb_ue=272,.awb_oe=3744};
    neon_camera_pipeline_config_t pc={.algorithm=ac,.workspace=unused_worker_workspace,.workspace_bytes=sizeof(unused_worker_workspace),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=sn,.tuning_bin=camera_tuning_bin,.tuning_bytes=tn,.engines=3,.timeout_ticks=pdMS_TO_TICKS(100)};
    pc.algorithm.bayer_pattern=3; /* Drain-only service validates external source geometry; no jobs are queued. */
    check(neon_camera_pipeline_init(&drain_pipeline,&pc)==NEON_CAMERA_OK,0xca44);
    neon_camera_freertos_config_t c={.pipeline=&drain_pipeline,.compute_priority=1,.compute_stack_words=4096,
        .irq_priority=2,.worker_priority=3,.stack_words=4096,.storm_budget=32,.poll_ticks=1,.timeout_ticks=pdMS_TO_TICKS(10000),
        .session={.baseline={&profile,sizeof(profile),7},.stream={.width=2688,.height=1520,.raw_stride=5376,.y_stride=2688,.uv_stride=2688,
            .raw_depth=12,.bayer_pattern=3,.source=NEON_ISP_SOURCE_DDR,.input_policy=NEON_ISP_INPUT_CROP,.dma_alignment=16,.stats_capture_mask=3}}};
    for(unsigned i=0;i<4;++i) {
        c.session.stream.inputs[i]=(neon_isp_session_span_t){0x81000000u+i*0x1000000u,2688u*1520u*2u};
        c.session.stream.outputs[i]=(neon_isp_session_buffer_t){{0x88000000u+i*0x1000000u,2688u*1518u},{0x88800000u+i*0x1000000u,2688u*759u}};
    }
    statistics_ready=xQueueCreate(1,sizeof(uint32_t));check(statistics_ready!=NULL,0xca45);
    check(neon_camera_freertos_create(&camera,&c)==NEON_CAMERA_OK,0xca46);
    real_write=camera.backend.port.io.write;camera.backend.port.io.write=probe_write;
    probe_ops=*fx1_isp_backend_ops();probe_ops.read_stats=probe_read_stats;camera.session.config.backend=&probe_ops;
    check(xTaskCreate(application,"A algorithm replay",4096,NULL,1,NULL)==pdPASS,0xca47);
    vTaskStartScheduler();fx1_fail(0xcaff);
}
