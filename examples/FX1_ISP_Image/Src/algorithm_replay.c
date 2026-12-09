/* Full native algorithm DDR diagnostic, not sensor capture acceptance.
 * Public native algorithms consume real owner-leased statistics plus the
 * validated A scalar-population sidecar. No component changes or fake controls.
 * Original RAW exposure/gain remain fixed; only ISP IQ is applied to later frames. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "isp/neon_isp_geometry.h"
#include "fx1_fw.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "a_populations.h"
#include <string.h>
#define RAW_BASE 0x81000000u
#define OUTPUT_BASE 0x88000000u
#define SLOT_BYTES 0x00800000u
#define ARCHIVE_BASE 0x90000000u
extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static neon_camera_freertos_t camera;
static neon_camera_pipeline_t transport;
static neon_isp_3a_workspace_t transport_workspace;
static neon_isp_iq_workspace_t iq_workspace;
static neon_isp_iq_adapter_t iq;
static fx1_isp_profile_t profile;
static isp_aec_state_t ae_state;
static isp_awb_state_t awb_state;
static isp_aec_zone_stats_t ae_zones[768];
static isp_awb_zone_stats_t awb_zones[256];
static uint32_t histogram[64];
static isp_controls_t input_controls;
static neon_isp_session_backend_t observer_ops;
static neon_camera_result_t (*real_read)(void *,unsigned,neon_isp_stats_sample_t *);
typedef struct { neon_camera_stats_lease_t lease; const neon_camera_stats_snapshot_t *snapshot; } borrow_t;
static QueueHandle_t ready,returned;
static unsigned reads[2],observer_errors;
static uint32_t max_ae_drops,max_awb_drops,processed,last_algorithm_frame,applied_count;
static uint32_t expected_profile[FRAME_COUNT+1u];
static struct { uint32_t id,r,b; } wb_history[FRAME_COUNT+2u];
static unsigned wb_count;
static struct { uint32_t frame,slot,profile,sof,eof; } frames[FRAME_COUNT];
#ifdef FX1_IMAGE_VP_RESIDENTS_1_2
static void (*native_write)(void *,uint32_t,uint32_t);
/* Explicit VP diagnostic allocation policy. Execute in the same owner, change
 * only a free destination before upload, preserve all real locks/readbacks. */
static void diagnostic_resident_write(void *user,uint32_t offset,uint32_t value)
{
    if(offset==FX1_ISP_LSC_PROFILE_SEL_OFFSET) {
        fx1_isp_backend_t *b=&camera.backend;
        unsigned candidate;
        for(candidate=1;candidate<=2;++candidate) {
            bool pinned=false;
            for(unsigned bank=0;bank<2;++bank)
                if(b->bank_resident_valid[bank] && b->bank_resident[bank]==candidate) pinned=true;
            if(!pinned) break;
        }
        if(candidate>2) fx1_fail(0xcb50);
        b->resident=(uint8_t)candidate;value=candidate;
        fx1_log_hex("DIAGNOSTIC_RESIDENT",value);
    }
    native_write(user,offset,value);
}
#endif
static void check(bool good,uint32_t code) { if(!good) fx1_fail(code); }
static void log64(const char *lo,const char *hi,uint64_t value)
{ fx1_log_hex(lo,(uint32_t)value);fx1_log_hex(hi,(uint32_t)(value>>32)); }
static neon_camera_reply_t command(neon_camera_command_t value)
{
    neon_camera_ticket_t t;neon_camera_reply_t r;
    check(neon_camera_freertos_enqueue(&camera,&value,&t)==NEON_CAMERA_OK,0xcb01);
    while(neon_camera_freertos_collect(&camera,t,&r)==NEON_CAMERA_NO_DATA) vTaskDelay(1);
    if(r.status.last_error!=NEON_CAMERA_OK) {
        fx1_log_hex("REPLAY_ERROR",r.status.last_error);fx1_log_hex("REPLAY_TUNE_ERROR",r.status.hardware.tune_error);
        fx1_log_hex("REPLAY_LSC_ERROR",r.status.hardware.lsc_error);fx1_log_hex("REPLAY_LSC_PROFILE",r.status.hardware.lsc_profile_status);
        fx1_log_hex("REPLAY_LSC_LOAD",r.status.hardware.lsc_load_status);fx1_log_hex("REPLAY_LOAD_STAGE",r.status.hardware.profile_load_stage);
    }
    return r;
}
/* This callback is called only by the existing owner. Return pool borrows here,
 * never from the application; hardware leases still belong to the real driver. */
static neon_camera_result_t observe(void *device,unsigned engine,neon_isp_stats_sample_t *sample)
{
    neon_camera_stats_lease_t release;
    while(xQueueReceive(returned,&release,0)==pdTRUE)
        if(neon_camera_stats_release(&transport.pool,release)!=NEON_CAMERA_OK) ++observer_errors;
    if(uxQueueSpacesAvailable(ready)) {
        borrow_t b;
        if(neon_camera_stats_take(&transport.pool,&b.lease,&b.snapshot)==NEON_CAMERA_OK) {
            if(xQueueSend(ready,&b,0)!=pdTRUE) {
                (void)neon_camera_stats_release(&transport.pool,b.lease);++observer_errors;
            }
        }
    }
    neon_camera_result_t r=real_read(device,engine,sample);
    if(r==NEON_CAMERA_OK && engine<2) ++reads[engine];
    if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY) ++observer_errors;
    return r;
}
static uint64_t normalized(uint64_t sum,uint32_t count)
{ uint64_t v=sum>>4,limit=(uint64_t)count*255u;return v>limit?limit:v; }
static void layout(void)
{
    /* Explicit diagnostic memory-layout binding: the package describes the
     * normalized raster, while DDR planes require the aligned external stride.
     * No enable, curve, coefficient or authored image setting is changed. */
    profile.iq.output.y_stride_bytes=WIDTH;
    profile.iq.output.uv_stride_bytes=WIDTH;
}
static void remember_wb(uint32_t id)
{
    check(wb_count<FRAME_COUNT+2u,0xcb02);
    wb_history[wb_count].id=id;wb_history[wb_count].r=profile.iq.wb.gain_q8[0];
    wb_history[wb_count++].b=profile.iq.wb.gain_q8[2];
}
static void compute(const neon_camera_stats_snapshot_t *s)
{
    check(neon_camera_stats_validate(s,3)==NEON_CAMERA_OK && s->key.frame>last_algorithm_frame,0xcb10);
    const neon_isp_aec_snapshot_t *ae=&s->aec;const neon_isp_awb_snapshot_t *awb=&s->awb;
    check(ae->source==0 && ae->domain==1 && ae->native_depth==0 && ae->columns==16 && ae->rows==16 &&
        awb->columns==16 && awb->rows==16 && ae->identity.width==2686 && ae->identity.height==1518 &&
        awb->identity.context==s->key.profile && ae->identity.context==s->key.profile,0xcb11);
    if(ae->identity.drops>max_ae_drops) max_ae_drops=ae->identity.drops;
    if(awb->identity.drops>max_awb_drops) max_awb_drops=awb->identity.drops;
    isp_controls_t controls=input_controls;
    bool found=false;
    for(unsigned i=0;i<wb_count;++i) if(wb_history[i].id==s->key.profile) {
        controls.wb_red_q8=wb_history[i].r;controls.wb_blue_q8=wb_history[i].b;found=true;
    }
    check(found,0xcb12);
    uint64_t count=0,sum=0,hist=0,total_ue=0,total_oe=0;
    for(unsigned i=0;i<256;++i) {
        const neon_isp_aec_zone_t *z=&ae->zones[i];
        uint32_t x=i%16u*ae->zone_width,y=i/16u*ae->zone_height;
        uint32_t w=2686u-x,h=1518u-y;if(w>ae->zone_width) w=ae->zone_width;if(h>ae->zone_height) h=ae->zone_height;
        check(z->count<=w*h && z->sum<=z->count*4095u,0xcb13);
        ae_zones[i]=(isp_aec_zone_stats_t){.bayer_sum=normalized(z->sum,(uint32_t)z->count),
            .bayer_count=(uint32_t)z->count,.sample_count=w*h,.underexposed_count=(uint32_t)z->ue,.saturated_count=(uint32_t)z->oe};
        count+=z->count;sum+=z->sum;
        const neon_isp_awb_zone_t *a=&awb->zones[i];
        check(4u*a->cells<=a_populations[i].total && a_populations[i].ue+a_populations[i].oe<=a_populations[i].total,0xcb14);
        awb_zones[i]=(isp_awb_zone_stats_t){.red_sum=normalized(a->red,a->cells),.green_sum=normalized(a->green,a->cells),
            .blue_sum=normalized(a->blue,a->cells),.red_count=a->cells,.green_count=a->cells,.blue_count=a->cells,
            .sample_count=a_populations[i].total,.underexposed_count=a_populations[i].ue,.saturated_count=a_populations[i].oe};
        /* AE and AWB can use different clipping thresholds. Compare AE
         * globals with AE zones; AWB populations are validated offline. */
        total_ue+=z->ue;total_oe+=z->oe;
    }
    for(unsigned i=0;i<64;++i) {check(ae->histogram[i]<=UINT32_MAX,0xcb15);histogram[i]=(uint32_t)ae->histogram[i];hist+=ae->histogram[i];}
    check(count==ae->global.count && sum==ae->global.sum && hist==count &&
        total_ue==ae->global.ue && total_oe==ae->global.oe,0xcb16);
    isp_stats_t stats={.frame_id=s->key.frame,.context_id=ae->identity.context,
        .valid_mask=ISP_STATS_VALID_AEC_GLOBAL|ISP_STATS_VALID_AEC_ZONES|ISP_STATS_VALID_AEC_HIST|ISP_STATS_VALID_AWB_ZONES,
        .aec_grid_columns=16,.aec_grid_rows=16,.awb_grid_columns=16,.awb_grid_rows=16,.histogram_bins=64,
        .aec_bayer_sum=normalized(ae->global.sum,(uint32_t)count),.aec_bayer_count=(uint32_t)count,
        .aec_sample_count=2686u*1518u,.aec_underexposed_count=(uint32_t)ae->global.ue,.aec_saturated_count=(uint32_t)ae->global.oe,
        .aec_histogram=histogram,.aec_zones=ae_zones,.aec_zone_count=256,.awb_zones=awb_zones,.awb_zone_count=256};
    isp_3a_debug_result_t debug={0};
    isp_ae_update_for_mode_stateful(&stats,&iq_workspace.package.sensor_mode,&iq_workspace.package.tuning,&controls,&ae_state,&debug);
    isp_awb_update_for_lux_stateful_debug(&stats,&iq_workspace.package.tuning,&controls,debug.lux_index_q16_16,&awb_state,&debug);
    check((debug.valid_mask&ISP_3A_DEBUG_VALID_LUX_INDEX) && (debug.valid_mask&ISP_3A_DEBUG_VALID_CCT) &&
        !(debug.valid_mask&ISP_3A_DEBUG_CCT_INITIAL) && debug.awb_screening.valid_stats_count,0xcb17);
    neon_isp_3a_result_t result={.frame_id=s->key.frame,.context_id=ae->identity.context,
        .flags=NEON_ISP_3A_RESULT_REPLAY|NEON_ISP_3A_RESULT_LUX_VALID|NEON_ISP_3A_RESULT_CCT_VALID,
        .lux_index_q16_16=debug.lux_index_q16_16,.cct_kelvin=debug.cct_kelvin,
        .proposed={controls.exposure_lines,controls.analog_gain_q8,controls.wb_red_q8,controls.wb_blue_q8}};
    neon_isp_3a_controls_t measured={input_controls.exposure_lines,input_controls.analog_gain_q8,
        controls.wb_red_q8,controls.wb_blue_q8};
    check(neon_isp_iq_resolve(&iq,&result,&measured,&profile.iq)==NEON_ISP_IQ_OK,0xcb18);layout();
    check(fx1_isp_iq_valid(&profile),0xcb19);
    fx1_log_hex("ALGORITHM_SOURCE_FRAME",s->key.frame);fx1_log_hex("ALGORITHM_SOURCE_PROFILE",s->key.profile);
    fx1_log_hex("ALGORITHM_LUX_Q16",(uint32_t)debug.lux_index_q16_16);fx1_log_hex("ALGORITHM_CCT",debug.cct_kelvin);
    fx1_log_hex("ALGORITHM_WB_R",controls.wb_red_q8);fx1_log_hex("ALGORITHM_WB_B",controls.wb_blue_q8);
    fx1_log_hex("ALGORITHM_AWB_VALID_ROIS",debug.awb_screening.valid_stats_count);
    fx1_log_hex("ALGORITHM_AE_EXPOSURE_PROPOSED",controls.exposure_lines);fx1_log_hex("ALGORITHM_AE_GAIN_PROPOSED",controls.analog_gain_q8);
    fx1_log_hex("AEC_HW_DROPS",ae->identity.drops);fx1_log_hex("AWB_HW_DROPS",awb->identity.drops);
    log64("AEC_UE_LO","AEC_UE_HI",ae->global.ue);log64("AEC_OE_LO","AEC_OE_HI",ae->global.oe);
    ++processed;last_algorithm_frame=s->key.frame;
}
static bool take_and_compute(void)
{
    borrow_t b;if(xQueueReceive(ready,&b,0)!=pdTRUE) return false;
    compute(b.snapshot);
    check(xQueueSend(returned,&b.lease,0)==pdTRUE,0xcb20);
    return true;
}
static void apply(uint64_t generation,uint32_t source)
{
    uint32_t id=8u+applied_count;profile.statistics.context=id;
    neon_camera_reply_t r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_APPLY,.generation=generation,
        .transaction={{&profile,sizeof(profile),id},NEON_ISP_APPLY_NEXT,0}});
    check(r.result==NEON_CAMERA_PENDING,0xcb21);
    TickType_t deadline=xTaskGetTickCount()+pdMS_TO_TICKS(3000);
    do {
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS});
        check(r.status.last_error==NEON_CAMERA_OK && (TickType_t)(deadline-xTaskGetTickCount())<portMAX_DELAY/2u,0xcb22);
        if(r.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED) vTaskDelay(1);
    } while(r.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED);
    uint32_t target=r.status.hardware.next_frame;
    check(target<=FRAME_COUNT,0xcb23);
    for(uint32_t f=target;f<=FRAME_COUNT;++f) expected_profile[f]=id;
    remember_wb(id);++applied_count;
    fx1_log_hex("IQ_APPLY_SOURCE_FRAME",source);fx1_log_hex("IQ_APPLY_TARGET_FRAME",target);fx1_log_hex("IQ_APPLY_PROFILE",id);
}
static void archive(uint32_t slot)
{
    uint32_t source=OUTPUT_BASE+slot*SLOT_BYTES;
    for(unsigned plane=0;plane<2;++plane) {
        uint32_t offset=plane?0x400000u:0,n=plane?WIDTH*HEIGHT/2u:WIDTH*HEIGHT;
        volatile uint32_t *d=(volatile uint32_t *)(uintptr_t)(ARCHIVE_BASE+offset);
        const volatile uint32_t *s=(const volatile uint32_t *)(uintptr_t)(source+offset);
        for(uint32_t i=0;i<n/4u;++i) d[i]=s[i];
    }
    fx1_mb();
}
static void application(void *unused)
{
    (void)unused;
    neon_camera_reply_t r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    fx1_log_hex("START_RESULT",r.result);fx1_log_hex("TUNE_CAPS",r.device_capabilities);
    check(r.result==NEON_CAMERA_PENDING,0xcb30);uint64_t generation=r.status.generation;
    uint32_t submitted=0,retired=0;
    while(retired<FRAME_COUNT) {
        if(submitted<FRAME_COUNT && submitted-retired<STATISTICS_INFLIGHT) {
            uint32_t count=STATISTICS_INFLIGHT-(submitted-retired);if(count>FRAME_COUNT-submitted) count=FRAME_COUNT-submitted;
            neon_camera_command_t c={.kind=NEON_CAMERA_CMD_SUBMIT_BATCH,.generation=generation,.count=count};
            for(uint32_t i=0;i<count;++i) c.inputs[i]=(neon_isp_session_input_t){.slot=(uint8_t)((submitted+i)%4u),.tag=0x1000u+submitted+i};
            r=command(c);check(r.result==NEON_CAMERA_OK || r.result==NEON_CAMERA_BUSY,0xcb31);
            if(r.result==NEON_CAMERA_OK) submitted+=count;
        }
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=generation});
        check(r.status.last_error==NEON_CAMERA_OK && r.status.state!=NEON_CAMERA_FAULTED,0xcb32);
        if(r.result==NEON_CAMERA_NO_DATA) {vTaskDelay(1);continue;}
        check(r.result==NEON_CAMERA_OK && r.frame.identity.tag==retired+0x1000u &&
            r.frame.identity.profile_id==expected_profile[retired+1u],0xcb33);
        neon_camera_frame_t frame=r.frame;
        frames[retired].frame=frame.identity.ingress_frame;frames[retired].slot=frame.slot;frames[retired].profile=frame.identity.profile_id;
        frames[retired].sof=frame.identity.output_sof;frames[retired].eof=frame.identity.output_eof;
        bool computed=false;TickType_t deadline=xTaskGetTickCount()+pdMS_TO_TICKS(100);
        do {
            computed=take_and_compute();
            if(computed || (STATISTICS_INFLIGHT>1u && max_ae_drops)) break;
            vTaskDelay(1);
        } while((TickType_t)(deadline-xTaskGetTickCount())<portMAX_DELAY/2u);
        if(computed && submitted<FRAME_COUNT) apply(generation,last_algorithm_frame);
        if(!retired) archive(frame.slot);
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=generation,.frame=frame});check(r.result==NEON_CAMERA_OK,0xcb34);
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_COLLECT_REQUEST,.generation=generation});check(r.result==NEON_CAMERA_OK,0xcb35);
        ++retired;
    }
    TickType_t deadline=xTaskGetTickCount()+pdMS_TO_TICKS(200);
    while((TickType_t)(deadline-xTaskGetTickCount())<portMAX_DELAY/2u) { if(!take_and_compute()) vTaskDelay(1); }
    while(uxQueueMessagesWaiting(returned)) { (void)command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS});vTaskDelay(1); }
    check(neon_camera_freertos_stop(&camera,generation)==NEON_CAMERA_PENDING,0xcb36);
    neon_camera_status_t status;
    do {vTaskDelay(1);neon_camera_freertos_status(&camera,&status);check(status.last_error==NEON_CAMERA_OK,0xcb37);} while(status.claimed);
    for(unsigned i=0;i<FRAME_COUNT;++i) {
        fx1_log_hex("RETIRED_FRAME",frames[i].frame);fx1_log_hex("OUTPUT_SLOT",frames[i].slot);fx1_log_hex("FRAME_PROFILE",frames[i].profile);
        fx1_log_hex("OUTPUT_SOF",frames[i].sof);fx1_log_hex("OUTPUT_EOF",frames[i].eof);
    }
    fx1_log_hex("FRAME_COUNT",retired);fx1_log_hex("COMPLETED_BEFORE_STOP",retired);
    fx1_log_hex("AEC_READ_RELEASED",reads[0]);fx1_log_hex("AWB_READ_RELEASED",reads[1]);
    fx1_log_hex("FULL_ALGORITHM_CALLS",processed);fx1_log_hex("FULL_IQ_RESOLVES",processed+1u);fx1_log_hex("IQ_APPLY_COUNT",applied_count);
    fx1_log_hex("AEC_DROP_COUNT",max_ae_drops);fx1_log_hex("AWB_DROP_COUNT",max_awb_drops);
    fx1_log_hex("ASSEMBLY_LOST",transport.invalid+transport.unmatched+transport.incomplete+transport.saturated+transport.stale);
    fx1_log_hex("OBSERVER_ERRORS",observer_errors);fx1_log_hex("AUTO_COMPUTE_CALLS",transport.computed);
    fx1_log_hex("ARCHIVED_FIRST_FRAME",frames[0].frame);fx1_log_hex("ARCHIVE_Y_ADDRESS",ARCHIVE_BASE);fx1_log_hex("ARCHIVE_UV_ADDRESS",ARCHIVE_BASE+0x400000u);
    check(processed && applied_count && !observer_errors && !transport.computed,0xcb38);
    if(STATISTICS_INFLIGHT==1u) check(processed==FRAME_COUNT && !max_ae_drops && !max_awb_drops && applied_count==FRAME_COUNT-1u,0xcb39);
    fx1_puts("[PASS] FULL_NATIVE_A_REPLAY: native AE/AWB + validated populations + IQ + real APPLY; inspect drop counters\n");fx1_pass();
}
int main(void)
{
    NEON_FX1_FreeRTOS_Init();
    neon_isp_iq_config_t config={NEON_ISP_IQ_ABI_VERSION,2686,1518,10,0};
    check(neon_isp_iq_init(&iq,&iq_workspace,sizeof(iq_workspace),&config,camera_sensor_bin,(size_t)(camera_sensor_bin_end-camera_sensor_bin),
        camera_tuning_bin,(size_t)(camera_tuning_bin_end-camera_tuning_bin))==NEON_ISP_IQ_OK,0xcb40);
    isp_package_t *p=&iq_workspace.package;
    input_controls=(isp_controls_t){.exposure_lines=p->sensor_mode.limits.min_exposure_lines,
        .analog_gain_q8=p->sensor_mode.limits.min_analog_gain_q8,.wb_red_q8=256,.wb_blue_q8=256};
    check(isp_ae_startup_controls(&p->sensor_mode,&p->tuning,&input_controls)==ISP_OK &&
        isp_awb_startup_controls(&p->tuning,&input_controls)==ISP_OK,0xcb41);
    neon_isp_3a_info_t info={.initial={input_controls.exposure_lines,input_controls.analog_gain_q8,input_controls.wb_red_q8,input_controls.wb_blue_q8}};
    profile.abi=FX1_ISP_PROFILE_ABI;check(neon_isp_iq_startup(&iq,&info,&profile.iq)==NEON_ISP_IQ_OK,0xcb42);layout();
    profile.statistics=(fx1_isp_statistics_config_t){.engines=3,.context=7,.ae_columns=16,.ae_rows=16,.awb_columns=16,.awb_rows=16,
        .ae_clip_min=0,.ae_clip_max=4095,.ae_ue=272,.ae_oe=3744,.awb_ue=p->tuning.awb.ue_threshold_raw12,.awb_oe=p->tuning.awb.oe_threshold_raw12};
    check(fx1_isp_iq_valid(&profile),0xcb43);remember_wb(7);
    for(unsigned i=0;i<=FRAME_COUNT;++i) expected_profile[i]=7;
    ready=xQueueCreate(4,sizeof(borrow_t));returned=xQueueCreate(4,sizeof(neon_camera_stats_lease_t));check(ready && returned,0xcb44);
    neon_camera_pipeline_config_t pc={.algorithm={NEON_ISP_3A_ABI_VERSION,2686,1518,12,3,NEON_ISP_3A_REPLAY},
        .workspace=&transport_workspace,.workspace_bytes=sizeof(transport_workspace),.engines=3,.timeout_ticks=pdMS_TO_TICKS(5000),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=(size_t)(camera_sensor_bin_end-camera_sensor_bin),
        .tuning_bin=camera_tuning_bin,.tuning_bytes=(size_t)(camera_tuning_bin_end-camera_tuning_bin)};
    check(neon_camera_pipeline_init(&transport,&pc)==NEON_CAMERA_OK,0xcb45);
    neon_camera_freertos_config_t c={.pipeline=&transport,.compute_priority=2,.compute_stack_words=4096,
        .irq_priority=2,.worker_priority=3,.stack_words=4096,.storm_budget=32,.poll_ticks=1,.timeout_ticks=pdMS_TO_TICKS(5000),
        .session={.baseline={&profile,sizeof(profile),7},.stream={.width=WIDTH,.height=HEIGHT,.raw_stride=WIDTH*2u,
            .source=NEON_ISP_SOURCE_DDR,.input_policy=NEON_ISP_INPUT_CROP,.y_stride=WIDTH,.uv_stride=WIDTH,.dma_alignment=16,.raw_depth=12,.bayer_pattern=3,.stats_capture_mask=3}}};
    for(unsigned i=0;i<4;++i) {
        c.session.stream.inputs[i]=(neon_isp_session_span_t){RAW_BASE+i*SLOT_BYTES,WIDTH*HEIGHT*2u};
        c.session.stream.outputs[i]=(neon_isp_session_buffer_t){{OUTPUT_BASE+i*SLOT_BYTES,WIDTH*HEIGHT},{OUTPUT_BASE+i*SLOT_BYTES+0x400000u,WIDTH*HEIGHT/2u}};
    }
    check(fx1_isp_iq_geometry(&profile,&c.session.stream),0xcb46);
    fx1_log_hex("OUTPUT_WIDTH",2686);fx1_log_hex("OUTPUT_HEIGHT",1518);fx1_log_hex("FULL_ALGORITHM_PIPELINE",1);
    fx1_log_hex("STATISTICS_INFLIGHT_LIMIT",STATISTICS_INFLIGHT);fx1_log_hex("OUTPUT_FULL_RANGE",profile.iq.csc.full_range);
    check(neon_camera_freertos_create(&camera,&c)==NEON_CAMERA_OK,0xcb47);
#ifdef FX1_IMAGE_VP_RESIDENTS_1_2
    native_write=camera.backend.port.io.write;camera.backend.port.io.write=diagnostic_resident_write;
    fx1_log_hex("DIAGNOSTIC_VP_RESIDENTS_1_2",1);
#endif
    observer_ops=*camera.session.config.backend;real_read=observer_ops.read_stats;observer_ops.read_stats=observe;camera.session.config.backend=&observer_ops;
    check(xTaskCreate(application,"A native algorithms",8192,NULL,1,NULL)==pdPASS,0xcb48);
    vTaskStartScheduler();fx1_fail(0xcb49);
}
