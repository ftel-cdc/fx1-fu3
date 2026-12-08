/* MAS v1.07 scalar profile replay through the camera owner worker. Input DDR
 * must be populated before running. This example does not load the old csrw/IQ
 * profile; table consumers and 3A dispatch are disabled. AEC/AWB statistics are
 * enabled and checked through the existing owner/runtime assembly. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "isp/neon_isp_geometry.h"
#ifndef FX1_IMAGE_YUV_CONVERT
#define FX1_IMAGE_YUV_CONVERT 0
#endif
#if FX1_IMAGE_YUV_CONVERT
#include "yuv_convert_demo.h"
#endif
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
#define UV_OFFSET 0x00400000u
#define ALIGN16(n) (((n) + 15u) & ~15u)
#ifndef FRAME_COUNT
#define FRAME_COUNT 8u
#endif
#ifndef STATISTICS_INFLIGHT
#define STATISTICS_INFLIGHT 4u
#endif
static neon_camera_freertos_t camera;
static struct {
    uint32_t frame, slot, next, sof, eof, admitted, retired;
} trace[FRAME_COUNT];
static fx1_isp_profile_t profile = FX1_ISP_PROFILE_INITIALIZER;
/* Example-only statistics observer. It runs inside the existing owner via the
 * delegated backend read callback. Hardware acquire/copy/release remains in the
 * unchanged driver; completed RAM snapshots use the existing pool API. */
extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static neon_camera_pipeline_t statistics_pipeline;
static neon_isp_3a_workspace_t statistics_workspace;
static neon_isp_session_backend_t statistics_ops;
static neon_camera_result_t (*statistics_read)(void *,unsigned,neon_isp_stats_sample_t *);
static uint32_t statistics_width,statistics_height;
static volatile uint32_t statistics_count,statistics_errors;
static uint32_t statistics_engine_reads[2];
static struct {
    bool ready;
    uint32_t frame,profile,ae_context,awb_context,width,height,ae_columns,ae_rows,awb_columns,awb_rows;
    uint32_t source,domain,depth,ae_drops,awb_drops;
    uint64_t count,sum,ue,oe,red,green,blue;
    uint32_t cells;
    uint64_t histogram[64];
} statistics_trace[FRAME_COUNT];
static void statistics_collect(void)
{
    neon_camera_stats_lease_t lease;
    const neon_camera_stats_snapshot_t *snapshot;
    if(neon_camera_stats_take(&statistics_pipeline.pool,&lease,&snapshot)!=NEON_CAMERA_OK) return;
    const neon_isp_aec_snapshot_t *ae=&snapshot->aec;
    const neon_isp_awb_snapshot_t *awb=&snapshot->awb;
    uint32_t error=0,frame=snapshot->key.frame;
    if(neon_camera_stats_validate(snapshot,3)!=NEON_CAMERA_OK ||
       snapshot->key.generation!=statistics_pipeline.generation || snapshot->key.recovery_epoch!=statistics_pipeline.epoch ||
       snapshot->key.profile!=7 || ae->identity.context!=7 || awb->identity.context!=7 ||
       !frame || frame>FRAME_COUNT || (frame && frame<=FRAME_COUNT && statistics_trace[frame-1u].ready)) error|=1;
    if(ae->identity.width!=statistics_width || ae->identity.height!=statistics_height ||
       ae->columns!=16 || ae->rows!=16 || awb->columns!=16 || awb->rows!=16 ||
       ae->zone_width!=(statistics_width+15u)/16u || ae->zone_height!=(statistics_height+15u)/16u ||
       ae->source!=0 || ae->domain!=1 || ae->native_depth!=0 || ae->identity.overflow || awb->identity.overflow) error|=2;
    if(ae->identity.drops || awb->identity.drops) error|=128;
    uint64_t ae_sum=0,ae_count=0,ue=0,oe=0,hist=0,r=0,g=0,b=0,cells=0;
    if(!error) {
        for(uint32_t i=0;i<256;++i) {
            const neon_isp_aec_zone_t *z=&ae->zones[i];
            uint32_t x=i%16u*ae->zone_width,y=i/16u*ae->zone_height;
            uint32_t w=statistics_width-x,h=statistics_height-y;
            if(w>ae->zone_width) w=ae->zone_width;
            if(h>ae->zone_height) h=ae->zone_height;
            if(z->count!=w*h || z->sum>z->count*4095u || z->ue+z->oe>z->count) error|=4;
            ae_sum+=z->sum;ae_count+=z->count;ue+=z->ue;oe+=z->oe;
            const neon_isp_awb_zone_t *a=&awb->zones[i];
            uint32_t cx=i%16u,cy=i/16u,cw=statistics_width/2u,ch=statistics_height/2u;
            uint32_t expected=((cx+1u)*cw/16u-cx*cw/16u)*((cy+1u)*ch/16u-cy*ch/16u);
            if(a->cells!=expected) error|=8;
            r+=a->red;g+=a->green;b+=a->blue;cells+=a->cells;
        }
        for(unsigned i=0;i<64;++i) hist+=ae->histogram[i];
        if(ae_count!=(uint64_t)statistics_width*statistics_height || ae_count!=ae->global.count ||
           ae_sum!=ae->global.sum || ue!=ae->global.ue || oe!=ae->global.oe || hist!=ae_count) error|=4;
        if(cells!=(uint64_t)(statistics_width/2u)*(statistics_height/2u) || cells!=awb->global.cells ||
           r!=awb->global.red || g!=awb->global.green || b!=awb->global.blue) error|=8;
    }
    if(frame && frame<=FRAME_COUNT && !statistics_trace[frame-1u].ready) {
        uint32_t i=frame-1u;
        statistics_trace[i].frame=frame;statistics_trace[i].profile=snapshot->key.profile;
        statistics_trace[i].ae_context=ae->identity.context;statistics_trace[i].awb_context=awb->identity.context;
        statistics_trace[i].width=ae->identity.width;statistics_trace[i].height=ae->identity.height;
        statistics_trace[i].ae_columns=ae->columns;statistics_trace[i].ae_rows=ae->rows;
        statistics_trace[i].awb_columns=awb->columns;statistics_trace[i].awb_rows=awb->rows;
        statistics_trace[i].source=ae->source;statistics_trace[i].domain=ae->domain;statistics_trace[i].depth=ae->native_depth;
        statistics_trace[i].ae_drops=ae->identity.drops;statistics_trace[i].awb_drops=awb->identity.drops;
        statistics_trace[i].count=ae->global.count;statistics_trace[i].sum=ae->global.sum;
        statistics_trace[i].ue=ae->global.ue;statistics_trace[i].oe=ae->global.oe;
        statistics_trace[i].red=awb->global.red;statistics_trace[i].green=awb->global.green;
        statistics_trace[i].blue=awb->global.blue;statistics_trace[i].cells=awb->global.cells;
        for(unsigned n=0;n<64;++n) statistics_trace[i].histogram[n]=ae->histogram[n];
        statistics_trace[i].ready=true;
        fx1_release();++statistics_count;
    }
    if(neon_camera_stats_release(&statistics_pipeline.pool,lease)!=NEON_CAMERA_OK) error|=16;
    statistics_errors|=error;
}
static neon_camera_result_t statistics_observe(void *device,unsigned engine,neon_isp_stats_sample_t *sample)
{
    statistics_collect();
    neon_camera_result_t r=statistics_read(device,engine,sample);
    if(r==NEON_CAMERA_OK && engine<2) ++statistics_engine_reads[engine];
    if(r!=NEON_CAMERA_OK && r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY) statistics_errors|=32;
    return r; /* Preserve the real driver result and the runtime's assembly. */
}
static void statistics_log64(const char *low,const char *high,uint64_t value)
{ fx1_log_hex(low,(uint32_t)value);fx1_log_hex(high,(uint32_t)(value>>32)); }
static void statistics_report(void)
{
    fx1_log_hex("STATISTICS_SNAPSHOTS",statistics_count);
    fx1_log_hex("STATISTICS_ERRORS",statistics_errors);
    fx1_log_hex("AEC_READ_RELEASED",statistics_engine_reads[0]);
    fx1_log_hex("AWB_READ_RELEASED",statistics_engine_reads[1]);
    fx1_log_hex("STATISTICS_RUNTIME_COPIED",statistics_pipeline.copied);
    fx1_log_hex("STATISTICS_RUNTIME_LOST",statistics_pipeline.invalid+statistics_pipeline.unmatched+
        statistics_pipeline.incomplete+statistics_pipeline.saturated+statistics_pipeline.stale);
    fx1_log_hex("ALGORITHM_JOB_COMPUTED",statistics_pipeline.computed);
    for(unsigned i=0;i<FRAME_COUNT;++i) if(statistics_trace[i].ready) {
        fx1_log_hex("STAT_FRAME",statistics_trace[i].frame);fx1_log_hex("STAT_PROFILE",statistics_trace[i].profile);
        fx1_log_hex("STAT_AEC_CONTEXT",statistics_trace[i].ae_context);fx1_log_hex("STAT_AWB_CONTEXT",statistics_trace[i].awb_context);
        fx1_log_hex("STAT_WIDTH",statistics_trace[i].width);fx1_log_hex("STAT_HEIGHT",statistics_trace[i].height);
        fx1_log_hex("STAT_AEC_GRID",statistics_trace[i].ae_columns|(statistics_trace[i].ae_rows<<16));
        fx1_log_hex("STAT_AWB_GRID",statistics_trace[i].awb_columns|(statistics_trace[i].awb_rows<<16));
        fx1_log_hex("STAT_AEC_SOURCE",statistics_trace[i].source);fx1_log_hex("STAT_AEC_DOMAIN",statistics_trace[i].domain);
        fx1_log_hex("STAT_AEC_NATIVE_DEPTH",statistics_trace[i].depth);
        fx1_log_hex("STAT_AEC_DROPS",statistics_trace[i].ae_drops);fx1_log_hex("STAT_AWB_DROPS",statistics_trace[i].awb_drops);
        statistics_log64("STAT_AEC_COUNT_LO","STAT_AEC_COUNT_HI",statistics_trace[i].count);
        statistics_log64("STAT_AEC_SUM_LO","STAT_AEC_SUM_HI",statistics_trace[i].sum);
        statistics_log64("STAT_AEC_UE_LO","STAT_AEC_UE_HI",statistics_trace[i].ue);
        statistics_log64("STAT_AEC_OE_LO","STAT_AEC_OE_HI",statistics_trace[i].oe);
        statistics_log64("STAT_AWB_R_LO","STAT_AWB_R_HI",statistics_trace[i].red);
        statistics_log64("STAT_AWB_G_LO","STAT_AWB_G_HI",statistics_trace[i].green);
        statistics_log64("STAT_AWB_B_LO","STAT_AWB_B_HI",statistics_trace[i].blue);
        fx1_log_hex("STAT_AWB_CELLS",statistics_trace[i].cells);
    }
    if(statistics_trace[0].ready) {
        for(unsigned n=0;n<64;++n) fx1_log_hex("STAT_AEC_HISTOGRAM",(uint32_t)statistics_trace[0].histogram[n]);
        for(unsigned i=1;i<FRAME_COUNT;++i) if(statistics_trace[i].ready)
            for(unsigned n=0;n<64;++n) if(statistics_trace[i].histogram[n]!=statistics_trace[0].histogram[n]) statistics_errors|=64;
    }
}

#ifdef FX1_IMAGE_ARCHIVE_FIRST_FRAME
/* Diagnostic capture only: preserve frame 1 before output slot 0 is recycled.
 * The application owns its completed lease throughout these copies. No changes
 * to profile, algorithms, driver ownership or the four-slot DMA ring. */
#define ARCHIVE_BASE 0x90000000u
static void archive_words(uint32_t destination,uint32_t source,uint32_t bytes)
{
    volatile uint32_t *dst=(volatile uint32_t *)(uintptr_t)destination;
    const volatile uint32_t *src=(const volatile uint32_t *)(uintptr_t)source;
    configASSERT(!(bytes&3u));
    for(uint32_t i=0;i<bytes/4u;++i) dst[i]=src[i];
    fx1_mb();
}
#endif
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
        if (submitted < FRAME_COUNT && submitted - retired < STATISTICS_INFLIGHT && (STATISTICS_INFLIGHT!=1u || statistics_count>=submitted)) {
            neon_camera_command_t command={.kind=NEON_CAMERA_CMD_SUBMIT_BATCH,.generation=generation};
            uint32_t count=STATISTICS_INFLIGHT-(submitted-retired);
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
#ifdef FX1_IMAGE_ARCHIVE_FIRST_FRAME
        if(retired==0) {
#if FX1_IMAGE_YUV_CONVERT
            const neon_isp_session_buffer_t *buffer=&camera.config.session.stream.outputs[r.frame.slot];
            archive_words(ARCHIVE_BASE,buffer->y.address,buffer->y.bytes);
            archive_words(ARCHIVE_BASE+UV_OFFSET,buffer->uv.address,buffer->uv.bytes);
#else
            uint32_t source=OUTPUT_BASE+(uint32_t)r.frame.slot*SLOT_BYTES;
            archive_words(ARCHIVE_BASE,source,WIDTH*HEIGHT);
            archive_words(ARCHIVE_BASE+0x00400000u,source+0x00400000u,WIDTH*HEIGHT/2u);
#endif
        }
#endif
#if FX1_IMAGE_YUV_CONVERT
        const neon_isp_session_config_t *stream = &camera.config.session.stream;
        const neon_isp_session_buffer_t *buffer = &stream->outputs[r.frame.slot];
        uint32_t active_w, active_h;
        configASSERT(neon_isp_active_geometry(stream, &active_w, &active_h) == NEON_CAMERA_OK);
        neon_camera_yuv_convert_config_t conversion = {
            .frame = (uint8_t *)(uintptr_t)buffer->y.address, .frame_bytes = UV_OFFSET,
            .uv = (const uint8_t *)(uintptr_t)buffer->uv.address, .uv_bytes = buffer->uv.bytes,
            .width = active_w, .height = active_h,
            .y_stride = stream->y_stride, .uv_stride = stream->uv_stride};
        if (!yuv_convert_demo_process(retired, r.frame.identity.ingress_frame, r.frame.slot, &conversion)) {
            yuv_convert_demo_print(retired + 1u);
            fx1_fail(0xca09);
        }
#endif
        neon_camera_frame_t frame = r.frame;
        r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_RETURN, .generation = generation, .frame = frame});
        if (r.result != NEON_CAMERA_OK) fx1_fail(0xca06);
        r = call((neon_camera_command_t){.kind = NEON_CAMERA_CMD_COLLECT_REQUEST, .generation = generation});
        if (r.result != NEON_CAMERA_OK || r.request.result != NEON_CAMERA_OK || r.request.serial != frame.request_serial)
            fx1_fail(0xca08);
        ++retired;
    }
    TickType_t statistics_deadline=xTaskGetTickCount()+pdMS_TO_TICKS(1000);
    while(statistics_count<FRAME_COUNT && !statistics_errors) {
        if((TickType_t)(xTaskGetTickCount()-statistics_deadline)<portMAX_DELAY/2u) break;
        vTaskDelay(1);
    }
    fx1_acquire();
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
#if FX1_IMAGE_YUV_CONVERT
    yuv_convert_demo_print(retired);
    fx1_log("YUV_CONVERT_RESULT=PASS");
#endif
    statistics_report();
    if(statistics_count!=FRAME_COUNT || statistics_errors || statistics_pipeline.computed || statistics_pipeline.serial) fx1_fail(0xca2f);
    fx1_puts("[PASS] CAMERA_STATISTICS: matched AEC/AWB frames, grids/counts/histograms, RAM release; no 3A dispatch\n");
    fx1_puts("[PASS] CAMERA_SCALAR_REPLAY: retired metadata, lease return, safe stop\n");
    fx1_log_hex("PIPELINE_PEAK_UNRETIRED", peak);
    fx1_log_hex("FRAME_COUNT", retired);
#ifdef FX1_IMAGE_ARCHIVE_FIRST_FRAME
    fx1_log_hex("ARCHIVED_FIRST_FRAME", trace[0].frame);
    fx1_log_hex("ARCHIVE_Y_ADDRESS", ARCHIVE_BASE);
    fx1_log_hex("ARCHIVE_UV_ADDRESS", ARCHIVE_BASE+0x00400000u);
#endif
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
    c.pipeline=&statistics_pipeline;c.compute_priority=2;c.compute_stack_words=4096;
    c.session.stream.stats_capture_mask=3;
    profile.statistics=(fx1_isp_statistics_config_t){.engines=3,.context=7,
        .ae_columns=16,.ae_rows=16,.awb_columns=16,.awb_rows=16,
        .ae_clip_min=0,.ae_clip_max=4095,.ae_ue=272,.ae_oe=4090,.awb_ue=0,.awb_oe=4095,.ae_source=0};
#if !FX1_IMAGE_YUV_CONVERT
    for (unsigned i = 0; i < 4; ++i) {
        c.session.stream.inputs[i] = (neon_isp_session_span_t){RAW_BASE + i * SLOT_BYTES, WIDTH * HEIGHT * 2u};
        c.session.stream.outputs[i] = (neon_isp_session_buffer_t){{OUTPUT_BASE + i * SLOT_BYTES, WIDTH * HEIGHT}, {OUTPUT_BASE + i * SLOT_BYTES + 0x00400000u, WIDTH * HEIGHT / 2u}};
    }
#endif
    uint32_t active_width, active_height;
    configASSERT(neon_isp_active_geometry(&c.session.stream, &active_width, &active_height) == NEON_CAMERA_OK);
#if FX1_IMAGE_YUV_CONVERT
    c.session.stream.raw_stride = ALIGN16(WIDTH * 2u);
    c.session.stream.y_stride = ALIGN16(active_width);
    c.session.stream.uv_stride = c.session.stream.y_stride;
    configASSERT((uint64_t)c.session.stream.raw_stride * HEIGHT <= SLOT_BYTES);
    configASSERT((uint64_t)c.session.stream.y_stride * active_height <= UV_OFFSET);
    configASSERT((uint64_t)c.session.stream.uv_stride * (active_height / 2u) <= SLOT_BYTES - UV_OFFSET);
    for (unsigned i = 0; i < 4; ++i) {
        c.session.stream.inputs[i] = (neon_isp_session_span_t){RAW_BASE + i * SLOT_BYTES, c.session.stream.raw_stride * HEIGHT};
        c.session.stream.outputs[i] = (neon_isp_session_buffer_t){{OUTPUT_BASE + i * SLOT_BYTES, c.session.stream.y_stride * active_height}, {OUTPUT_BASE + i * SLOT_BYTES + UV_OFFSET, c.session.stream.uv_stride * (active_height / 2u)}};
    }
    fx1_log_hex("RAW_STRIDE", c.session.stream.raw_stride);
    fx1_log_hex("OUTPUT_STRIDE", c.session.stream.y_stride);
    fx1_log_hex("YUV_CONVERT_ENABLED", FX1_IMAGE_YUV_CONVERT);
#endif
    statistics_width=active_width;statistics_height=active_height;
    /* Stats-only resource configuration. The IMX274 package is kept live, but
     * never decoded for this different DDR raster: no capture evidence/job is
     * fabricated and the native compute adapter is never called. */
    neon_camera_pipeline_config_t pc={.algorithm={NEON_ISP_3A_ABI_VERSION,active_width,active_height,12,3,NEON_ISP_3A_REPLAY},
        .workspace=&statistics_workspace,.workspace_bytes=sizeof(statistics_workspace),
        .sensor_bin=camera_sensor_bin,.sensor_bytes=(size_t)(camera_sensor_bin_end-camera_sensor_bin),
        .tuning_bin=camera_tuning_bin,.tuning_bytes=(size_t)(camera_tuning_bin_end-camera_tuning_bin),
        .engines=3,.timeout_ticks=pdMS_TO_TICKS(5000)};
    configASSERT(neon_camera_pipeline_init(&statistics_pipeline,&pc)==NEON_CAMERA_OK);
    fx1_log_hex("STATISTICS_PIPELINE_CONFIGURED", c.pipeline!=NULL);
    fx1_log_hex("ALGORITHM_PIPELINE_CONFIGURED", 0);
    fx1_log_hex("STATISTICS_CAPTURE_MASK", c.session.stream.stats_capture_mask);
    fx1_log_hex("STATISTICS_INFLIGHT_LIMIT", STATISTICS_INFLIGHT);
    fx1_log_hex("INPUT_POLICY_CROP", INPUT_CROP);
    fx1_log_hex("OUTPUT_WIDTH", active_width);
    fx1_log_hex("OUTPUT_HEIGHT", active_height);
    configASSERT(neon_camera_freertos_create(&camera, &c) == NEON_CAMERA_OK);
    statistics_ops=*camera.session.config.backend;
    statistics_read=statistics_ops.read_stats;statistics_ops.read_stats=statistics_observe;
    camera.session.config.backend=&statistics_ops;
    configASSERT(xTaskCreate(application, "replay", 4096, NULL, 1, NULL) == pdPASS);
    vTaskStartScheduler();
    fx1_fail(0xca00);
}
