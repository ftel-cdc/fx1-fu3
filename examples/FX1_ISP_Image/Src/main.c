/* MAS v1.07 scalar profile replay through the camera owner worker. Input DDR
 * must be populated before running. This example does not load the old csrw/IQ
 * profile; table consumers and 3A are disabled in this minimal register backend. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "isp/neon_isp_geometry.h"
#ifndef WIDTH
#define WIDTH 2688u
#endif
#ifndef HEIGHT
#define HEIGHT 1520u
#endif
#ifndef INPUT_CROP
#define INPUT_CROP 0
#endif
#define RAW_BASE 0x81000000u
#define OUTPUT_BASE 0x88000000u
#define SLOT_BYTES 0x00800000u
#ifndef FRAME_COUNT
#define FRAME_COUNT 8u
#endif
static neon_camera_freertos_t camera;
static struct {
    uint32_t frame, slot, next, sof, eof, admitted, retired;
} trace[FRAME_COUNT];
static const fx1_isp_scalar_profile_t profile = FX1_ISP_SCALAR_PROFILE_INITIALIZER;
static neon_camera_reply_t call(neon_camera_command_t c)
{
    neon_camera_reply_t reply;
    neon_camera_ticket_t ticket;
    configASSERT(neon_camera_freertos_enqueue(&camera, &c, &ticket) == NEON_CAMERA_OK);
    while (neon_camera_freertos_collect(&camera, ticket, &reply) == NEON_CAMERA_NO_DATA) vTaskDelay(1);
    return reply;
}
static void application(void *unused)
{
    (void)unused;
    neon_camera_reply_t r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_START});
    fx1_log_hex("START_RESULT", r.result);
    fx1_log_hex("ISP_VERSION", r.device_version);
    fx1_log_hex("TUNE_ID", r.tune_id);
    fx1_log_hex("TUNE_CAPS", r.device_capabilities);
    if (r.result != NEON_CAMERA_PENDING) fx1_fail(0xca01);
    uint64_t generation = r.status.generation;
    uint32_t peak = 0;
    uint32_t submitted = 0, retired = 0;
    while (retired < FRAME_COUNT) {
        if (submitted < FRAME_COUNT && submitted - retired < 4u) {
            neon_camera_command_t command={.kind=NEON_CAMERA_CMD_SUBMIT_BATCH,.generation=generation};
            uint32_t count=4u-(submitted-retired);
            if (count>FRAME_COUNT-submitted) count=FRAME_COUNT-submitted;
            command.count=count;
            for (uint32_t i=0;i<count;++i) command.inputs[i]=(neon_isp_session_input_t){
                .slot=(uint8_t)((submitted+i)%4u),.tag=submitted+i+0x1000u};
            /* DDR replay has no capture-time provenance; validity stays false. */
            r=call(command);
            if (r.status.state==NEON_CAMERA_FAULTED) fx1_fail(0xca02);
            if (r.result==NEON_CAMERA_OK) submitted+=count;
            else if (r.result!=NEON_CAMERA_BUSY) fx1_fail(0xca03);
        }
        r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_ACQUIRE, .generation = generation});
        if (r.status.state == NEON_CAMERA_FAULTED) fx1_fail(0xca04);
        if (r.result == NEON_CAMERA_NO_DATA) { vTaskDelay(1); continue; }
        if (r.result != NEON_CAMERA_OK || r.frame.identity.tag != retired + 0x1000u || r.frame.identity.profile_id != 7)
            fx1_fail(0xca05);
        /* Retain the trace in RAM. UART output while holding a buffer can
         * dominate the refill interval and obscure the pipeline cadence. */
        trace[retired].frame = r.frame.identity.ingress_frame;
        trace[retired].slot = r.frame.slot;
        trace[retired].next = r.status.hardware.next_frame;
        trace[retired].sof = r.frame.identity.output_sof;
        trace[retired].eof = r.frame.identity.output_eof;
        trace[retired].admitted = r.status.hardware.pipeline_admitted;
        trace[retired].retired = r.status.hardware.pipeline_retired;
        if (r.status.hardware.pipeline_peak > peak) peak = r.status.hardware.pipeline_peak;
        neon_camera_frame_t frame = r.frame;
        r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_RETURN, .generation = generation, .frame = frame});
        if (r.result != NEON_CAMERA_OK) fx1_fail(0xca06);
        r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_COLLECT_REQUEST, .generation = generation});
        if (r.result != NEON_CAMERA_OK || r.request.result != NEON_CAMERA_OK || r.request.serial != frame.request_serial)
            fx1_fail(0xca08);
        ++retired;
    }
    fx1_log_hex("COMPLETED_BEFORE_STOP", retired);
    configASSERT(neon_camera_freertos_stop(&camera, generation) == NEON_CAMERA_PENDING);
    neon_camera_status_t status;
    do {
        vTaskDelay(1); neon_camera_freertos_status(&camera, &status);
        if (status.last_error != NEON_CAMERA_OK) fx1_fail(0xca07);
    } while (status.claimed);
    for (uint32_t i = 0; i < retired; ++i) {
        fx1_log_hex("RETIRED_FRAME", trace[i].frame);
        fx1_log_hex("OUTPUT_SLOT", trace[i].slot);
        fx1_log_hex("NEXT_INGRESS_FRAME", trace[i].next);
        fx1_log_hex("OUTPUT_SOF", trace[i].sof);
        fx1_log_hex("OUTPUT_EOF", trace[i].eof);
        fx1_log_hex("PIPELINE_ADMITTED", trace[i].admitted);
        fx1_log_hex("PIPELINE_RETIRED", trace[i].retired);
    }
    fx1_puts("[PASS] CAMERA_SCALAR_REPLAY: retired metadata, lease return, safe stop\n");
    fx1_log_hex("PIPELINE_PEAK_UNRETIRED", peak);
    fx1_log_hex("FRAME_COUNT", retired);
    fx1_log_hex("APP_STACK_FREE_WORDS", uxTaskGetStackHighWaterMark(NULL));
    fx1_pass();
}
int main(void)
{
    fx1_puts("Camera MAS v1.07 scalar profile / deferred IRQ worker\n");
    NEON_FX1_FreeRTOS_Init();
    neon_camera_freertos_config_t c = {.irq_priority = 2, .worker_priority = 3,
        .stack_words = 2048, .storm_budget = 32, .poll_ticks = 1, .timeout_ticks = pdMS_TO_TICKS(5000),
        .session = {.baseline = {&profile, sizeof(profile), 7},
            .stream = {.width = WIDTH, .height = HEIGHT, .raw_stride = WIDTH * 2u,
                .source = NEON_ISP_SOURCE_DDR,
                .input_policy = INPUT_CROP ? NEON_ISP_INPUT_CROP : NEON_ISP_INPUT_PAD,
                .y_stride = WIDTH, .uv_stride = WIDTH, .dma_alignment = 16, .raw_depth = 12, .bayer_pattern = 3}}};
    for (unsigned i = 0; i < 4; ++i) {
        c.session.stream.inputs[i] = (neon_isp_session_span_t){RAW_BASE + i * SLOT_BYTES, WIDTH * HEIGHT * 2u};
        c.session.stream.outputs[i] = (neon_isp_session_buffer_t){{OUTPUT_BASE + i * SLOT_BYTES, WIDTH * HEIGHT}, {OUTPUT_BASE + i * SLOT_BYTES + 0x00400000u, WIDTH * HEIGHT / 2u}};
    }
    uint32_t active_width, active_height;
    configASSERT(neon_isp_active_geometry(&c.session.stream, &active_width, &active_height) == NEON_CAMERA_OK);
    fx1_log_hex("OUTPUT_WIDTH", active_width);
    fx1_log_hex("OUTPUT_HEIGHT", active_height);
    configASSERT(neon_camera_freertos_create(&camera, &c) == NEON_CAMERA_OK);
    configASSERT(xTaskCreate(application, "replay", 4096, NULL, 1, NULL) == pdPASS);
    vTaskStartScheduler();
    fx1_fail(0xca00);
}
