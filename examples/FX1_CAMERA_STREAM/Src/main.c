#include "fx1_camera_stream_board.h"
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "isp/neon_isp_geometry.h"
#include "fx1_fw.h"
#include <stdalign.h>
extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static neon_camera_freertos_t camera;
static neon_camera_pipeline_t pipeline;
static neon_camera_feedback_t feedback;
static fx1_isp_profile_t baseline;
static fx1_camera_stream_board_t board;
/* RV32 compiler supplies size/alignment; no assumptions from FPT contexts. */
static neon_isp_3a_workspace_t ae_workspace;
static neon_isp_iq_workspace_t iq_workspace;
static neon_camera_reply_t command(neon_camera_command_t c)
{
    neon_camera_ticket_t t;neon_camera_reply_t r;
    configASSERT(neon_camera_freertos_enqueue(&camera,&c,&t)==NEON_CAMERA_OK);
    while(neon_camera_freertos_collect(&camera,t,&r)==NEON_CAMERA_NO_DATA) vTaskDelay(1);
    return r;
}
static void application(void *unused)
{
    (void)unused;
    neon_camera_reply_t r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    configASSERT(r.result==NEON_CAMERA_PENDING);
    uint64_t generation=r.status.generation;
    TickType_t start=xTaskGetTickCount();neon_camera_status_t status;
    /* The service prepares and starts CSI/sensor after ISP ingress readiness. */
    unsigned frames=0;
    while(frames<100) {
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=generation});
        configASSERT(r.status.last_error==NEON_CAMERA_OK && r.status.pipeline.error==NEON_CAMERA_OK);
        if(r.result==NEON_CAMERA_NO_DATA) { vTaskDelay(1);continue; }
        configASSERT(r.result==NEON_CAMERA_OK);
        /* Consume/display/encode in a bounded caller here. There is no DDR
         * input ring or fake RAW request on the direct stream path. */
        fx1_log_hex("FRAME",r.frame.identity.ingress_frame);fx1_log_hex("PROFILE",r.frame.identity.profile_id);
        neon_camera_frame_t frame=r.frame;
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=generation,.frame=frame});
        configASSERT(r.result==NEON_CAMERA_OK);++frames;
    }
    configASSERT(neon_camera_freertos_stop(&camera,generation)==NEON_CAMERA_PENDING);
    start=xTaskGetTickCount();
    do {
        vTaskDelay(1);neon_camera_freertos_status(&camera,&status);
        configASSERT(status.last_error==NEON_CAMERA_OK && status.pipeline.error==NEON_CAMERA_OK && status.pipeline.cleanup_error==NEON_CAMERA_OK && xTaskGetTickCount()-start<pdMS_TO_TICKS(10000));
    } while(status.claimed || status.pipeline.phase!=NEON_CAMERA_PIPELINE_STOPPED);
    if(!pipeline.computed || !feedback.observed ||
       (!feedback.unchanged && (!feedback.queued || status.hardware.active_id<=1u))) {
        fx1_puts("BLOCKED: frames completed but algorithm/profile/sensor-effective feedback was not demonstrated\n");fx1_fail(0xcf03);
    }
    fx1_puts("[PASS] stream AE/IQ feedback; inspect AWB held flags; no AF algorithm acceptance\n");
    fx1_pass();
}
int main(void)
{
    NEON_FX1_FreeRTOS_Init();
    if(fx1_camera_stream_board(&board)!=NEON_CAMERA_OK || (!board.source.test_pattern && (!board.source.prepare || !board.source.start || !board.source.stop)) ||
       !board.feedback.capture || !board.feedback.submit || !board.feedback.observe) {
        fx1_puts("BLOCKED: validated FPGA CSI/sensor/capture-evidence port is not supplied\n");fx1_fail(0xcf01);
    }
    uint32_t w,h;
    configASSERT(board.stream.source==NEON_ISP_SOURCE_STREAM && board.stream.input_policy==NEON_ISP_INPUT_PAD);
    configASSERT(neon_isp_active_geometry(&board.stream,&w,&h)==NEON_CAMERA_OK);
    configASSERT(board.stream.width==FX1_CAMERA_SENSOR_WIDTH && board.stream.height==FX1_CAMERA_SENSOR_HEIGHT &&
        board.stream.raw_depth==FX1_CAMERA_SENSOR_RAW_BITS && board.stream.bayer_pattern==FX1_CAMERA_SENSOR_CFA &&
        board.source.lead_vc==FX1_CAMERA_SENSOR_VC && board.source.link.lane_count==FX1_CAMERA_SENSOR_LANES &&
        board.source.link.lane_rate_bps==FX1_CAMERA_SENSOR_LANE_MBPS*1000000u);
    neon_camera_pipeline_config_t pc={.algorithm={NEON_ISP_3A_ABI_VERSION,w,h,board.stream.raw_depth,board.stream.bayer_pattern,0},
        .workspace=&ae_workspace,.workspace_bytes=sizeof(ae_workspace),.iq_workspace=&iq_workspace,.iq_workspace_bytes=sizeof(iq_workspace),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=(size_t)(camera_sensor_bin_end-camera_sensor_bin),
        .tuning_bin=camera_tuning_bin,.tuning_bytes=(size_t)(camera_tuning_bin_end-camera_tuning_bin),
        .engines=board.stream.stats_capture_mask,.timeout_ticks=pdMS_TO_TICKS(5000)};
    configASSERT(neon_camera_pipeline_init(&pipeline,&pc)==NEON_CAMERA_OK);
    neon_camera_result_t prepared=neon_camera_feedback_prepare(&feedback,&pipeline,&board.statistics,&board.feedback,&baseline,1);
    if(prepared!=NEON_CAMERA_OK) { fx1_puts("BLOCKED: package mode or IQ/statistics contract unsupported\n");fx1_fail(0xcf02); }
    neon_camera_freertos_config_t c={.source=&board.source,.pipeline=&pipeline,.feedback=&feedback,.compute_priority=2,.compute_stack_words=8192,
        .irq_priority=2,.worker_priority=3,.stack_words=4096,.storm_budget=32,.poll_ticks=1,.timeout_ticks=pdMS_TO_TICKS(10000),
        .session={.stream=board.stream,.baseline={&baseline,sizeof(baseline),1}}};
    configASSERT(neon_camera_freertos_create(&camera,&c)==NEON_CAMERA_OK);
    configASSERT(xTaskCreate(application,"camera stream",4096,NULL,1,NULL)==pdPASS);
    vTaskStartScheduler();fx1_fail(0xcfff);
}
