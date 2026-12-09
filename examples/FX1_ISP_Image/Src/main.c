/* Application tuning; RAW12 input, NV12 preview or NEON RGB888 runtime input. */
#include "fx1_fw.h"
#include "fx1/fx1_memory_map.h"
#include "pipeline/ftel_isp_stream.h"
#include "profile.h"
#ifdef NEON_MDF_HAS_ISP_3A
#include "ftel_isp_auto.h"
extern const unsigned char fpt_sensor_start[], fpt_sensor_end[];
extern const unsigned char fpt_tuning_start[], fpt_tuning_end[];
/* Caller-owned opaque storage. The library checks its queried size/alignment. */
static union {
    uint64_t alignment;
    unsigned char bytes[160u * 1024u];
} auto_memory;
static ftel_isp_auto_t auto_handle;
static ftel_isp_auto_controls_t effective;
#endif
/* MAS v1.07 scalar profile replay through the camera owner worker. Input DDR
 * must be populated before running. This example does not load the old csrw/IQ
 * profile; table consumers and 3A dispatch are disabled. AEC/AWB statistics are
 * enabled and checked through the existing owner/runtime assembly. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "isp/neon_isp_geometry.h"
#ifndef WIDTH
#define WIDTH 2688u
#endif
#ifndef HEIGHT
#define HEIGHT 1520u
#define RAW_SLOT_BYTES 0x00800000u
#define RUNTIME_RGB_WIDTH 640u
#define RUNTIME_RGB_HEIGHT 640u
#define RUNTIME_RGB_STRIDE (RUNTIME_RGB_WIDTH * 3u)
#define RUNTIME_RGB_SLOT_BYTES (RUNTIME_RGB_WIDTH * RUNTIME_RGB_HEIGHT * 3u)
#ifndef FX1_ISP_RUNTIME_RGB_OUTPUT
#define FX1_ISP_RUNTIME_RGB_OUTPUT 0
#endif
#if FX1_ISP_RUNTIME_RGB_OUTPUT
#define RAW_BASE FX1_FW_TEST_AREA_BASE
#define OUTPUT_BASE FX1_CDC_RAW_IN0_BASE
#define OUTPUT_SLOT_BYTES RUNTIME_RGB_SLOT_BYTES
#define OUTPUT_CHANNEL 2u
#else
#define RAW_BASE FX1_FW_RAW_BUF_BASE
#endif
#ifndef INPUT_CROP
#define INPUT_CROP 0
#endif
#define RAW_BASE 0x81000000u
#define OUTPUT_BASE 0x88000000u
#define OUTPUT_SLOT_BYTES RAW_SLOT_BYTES
#define OUTPUT_CHANNEL 0u
#endif
#ifndef FRAME_COUNT
#define FRAME_COUNT 8u
#endif
_Static_assert(WIDTH * HEIGHT * 2u <= RAW_SLOT_BYTES, "RAW slot capacity");
#if FX1_ISP_RUNTIME_RGB_OUTPUT
_Static_assert((uint64_t)RAW_BASE + 4u * RAW_SLOT_BYTES <= FX1_DDR_END,
               "ISP RAW source slots must fit in DDR");
_Static_assert((uint64_t)OUTPUT_BASE + 4u * OUTPUT_SLOT_BYTES <=
               (uint64_t)FX1_CDC_RAW_IN0_BASE + FX1_CDC_RAW_IN0_SIZE / 2u,
               "ISP RGB888 slots must not overlap the runtime preprocessing window");
#else
_Static_assert(RAW_BASE + 4u * RAW_SLOT_BYTES <= FX1_FW_YUV_BUF_BASE, "RAW region");
_Static_assert(OUTPUT_BASE + 4u * OUTPUT_SLOT_BYTES < FX1_FW_TEST_AREA_BASE, "output region");
#endif
static uint64_t time_us(void *unused)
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
            uint32_t source=OUTPUT_BASE+(uint32_t)r.frame.slot*SLOT_BYTES;
            archive_words(ARCHIVE_BASE,source,WIDTH*HEIGHT);
            archive_words(ARCHIVE_BASE+0x00400000u,source+0x00400000u,WIDTH*HEIGHT/2u);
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
    fx1_puts("[PASS] FW_BOOT: Neon ISP application profile\n");
    static isp_config_t cfg;
    isp_get_default_config(&cfg);
    cfg.ifmt = (ifmt_config_t){WIDTH, HEIGHT, BAYER_BGGR, INPUT_DEPTH_RAW12};
    output_get_default_config(&cfg.output, WIDTH, HEIGHT);
    apply_profile(&cfg);
#if FX1_ISP_RUNTIME_RGB_OUTPUT
    /* Use the complete Bayer frame and resize it to the model's square RGB input. */
    cfg.output.channel[0].enable = false;
    cfg.output.channel[2].enable = true;
    cfg.output.channel[2].crop.enable = false;
    cfg.output.channel[2].resizer.enable = true;
    cfg.output.channel[2].resizer.preset = 16u; /* 640x640 */
#endif
#ifdef NEON_MDF_HAS_ISP_3A
    uint32_t auto_flags = 0u;
#if FX1_3A_REPLAY
    auto_flags |= FTEL_ISP_AUTO_REPLAY;
    fx1_puts("[INFO] 3A_REPLAY: sensor mode differs; AE proposals are reference only\n");
#endif
#if FX1_3A_REPLAY_UNSCREENED_AWB
    auto_flags |= FTEL_ISP_AUTO_REPLAY_UNSCREENED_AWB;
    fx1_puts("[INFO] 3A_REPLAY_UNSCREENED_AWB: ROI screening explicitly disabled\n");
#else
    fx1_puts("[INFO] 3A_AWB: hold gains when scalar ROI UE/OE populations are unavailable\n");
#endif
    show("3A_MEMORY_BYTES", ftel_isp_auto_memory_size());
    ftel_isp_status_t auto_status = ftel_isp_auto_init(&auto_handle,
        auto_memory.bytes, sizeof(auto_memory.bytes),
        fpt_sensor_start, (size_t)(fpt_sensor_end - fpt_sensor_start),
        fpt_tuning_start, (size_t)(fpt_tuning_end - fpt_tuning_start),
        auto_flags, &cfg, &effective);
    show("3A_INIT_STATUS", auto_status);
    if (auto_status != FTEL_ISP_OK) return 20;
#endif
    fx1_puts("[INFO] Application tuning via Neon legacy APIs\n");

    show("FRAME_COUNT", FRAME_COUNT);
    show("RAW_INPUT_BASE", RAW_BASE);
    output_geometry_t geometry[3];
    for (unsigned c = 0; c < 3; ++c)
        if (output_compute_geometry(&cfg.output.channel[c], c, WIDTH, HEIGHT, &geometry[c]) != ISP_OK)
            return 1;
    dma_get_default_config(&cfg.dma, WIDTH, geometry);
    cfg.dma.input_stride = WIDTH * 2u;
#if FX1_ISP_RUNTIME_RGB_OUTPUT
    cfg.dma.output[2].y_stride = RUNTIME_RGB_STRIDE;
    cfg.dma.output[2].uv_stride = 0u;
    for (unsigned slot = 0; slot < 4; ++slot) {
        cfg.dma.input[slot] = RAW_BASE + slot * RAW_SLOT_BYTES;
        cfg.dma.output[2].y[slot] = OUTPUT_BASE + slot * OUTPUT_SLOT_BYTES;
        cfg.dma.output[2].uv[slot] = 0u;
    }
#else
    cfg.dma.output[0].y_stride = cfg.dma.output[0].uv_stride = WIDTH;
    for (unsigned slot = 0; slot < 4; ++slot) {
        cfg.dma.input[slot] = RAW_BASE + slot * RAW_SLOT_BYTES;
        cfg.dma.output[0].y[slot] = OUTPUT_BASE + slot * OUTPUT_SLOT_BYTES;
        cfg.dma.output[0].uv[slot] = cfg.dma.output[0].y[slot] + 0x00400000u;
    }
#endif
    isp_wait_t wait = {time_us, NULL, 2000000, 10000000};
    isp_init_result_t init;
    isp_status_t st = isp_init(&cfg, &wait, &init);
    show("INIT_STATUS", st); show("INIT_STAGE", init.stage);
    if (st != ISP_OK) return 2;
    show("BLC_CTRL", REG_RD(R_BLC_CTRL));
    show("LSC_CTRL", REG_RD(R_LSC_CTRL));
    if ((REG_RD(R_BLC_CTRL) & 1u) != (uint32_t)cfg.blc.enable ||
        (REG_RD(R_LSC_CTRL) & 1u) != (uint32_t)cfg.lsc.enable) return 3;
    const struct { const char *name; uint32_t offset; bool enabled; } controls[] = {
        {"BLC", FX1_ISP_BLC_CTRL_OFFSET, cfg.blc.enable}, {"LSC", FX1_ISP_LSC_CTRL_OFFSET, cfg.lsc.enable},
        {"BPC", FX1_ISP_BPC_CTRL_OFFSET, cfg.bpc.enable}, {"WB", FX1_ISP_WB_CTRL_OFFSET, cfg.wb.enable},
        {"DG", FX1_ISP_DG_CTRL_OFFSET, cfg.dg.enable}, {"CCM", FX1_ISP_CCM_CTRL_OFFSET, cfg.ccm.enable},
        {"GAMMA", FX1_ISP_GAMMA_CTRL_OFFSET, cfg.gamma.enable}, {"GTM", FX1_ISP_GTM_CTRL_OFFSET, cfg.gtm.enable},
        {"NR_2D", FX1_ISP_NR_2D_CTRL_OFFSET, cfg.nr.enable}, {"EE", FX1_ISP_EE_CTRL_OFFSET, cfg.ee.enable},
        {"CNF", FX1_ISP_CNF_CTRL_OFFSET, cfg.cnf.enable}, {"AEC", FX1_ISP_AEC_CTRL_OFFSET, cfg.aec.enable},
        {"AWB", FX1_ISP_AWB_CTRL_OFFSET, cfg.awb.enable}, {"AF", FX1_ISP_AF_CTRL_OFFSET, cfg.af.enable}
    };
    for (unsigned i = 0; i < sizeof controls / sizeof controls[0]; ++i) {
        uint32_t value = REG_RD(controls[i].offset);
        show(controls[i].name, value);
        uint32_t expected = controls[i].enabled;
        if ((value & 1u) != expected) return 10;
    }
    fx1_puts("[PASS] Block enable bits match application profile\n");
    show("PROFILE_WB_R_Q8", REG_RD(FX1_ISP_WB_GAIN_R_OFFSET));
    show("PROFILE_WB_G_Q8", REG_RD(FX1_ISP_WB_GAIN_G_OFFSET));
    show("PROFILE_WB_B_Q8", REG_RD(FX1_ISP_WB_GAIN_B_OFFSET));
    show("PROFILE_DG_Q8", REG_RD(FX1_ISP_DG_GAIN_OFFSET));
    if (REG_RD(FX1_ISP_WB_GAIN_R_OFFSET) != cfg.wb.gain_r ||
        REG_RD(FX1_ISP_WB_GAIN_G_OFFSET) != cfg.wb.gain_g ||
        REG_RD(FX1_ISP_WB_GAIN_B_OFFSET) != cfg.wb.gain_b ||
        REG_RD(FX1_ISP_DG_GAIN_OFFSET) != cfg.dg.gain) return 11;
    for (unsigned i = 0; i < 9; ++i) {
        uint32_t value = REG_RD(FX1_ISP_CCM_CRR_OFFSET + 4u * i) & 0xfffu;
        show("PROFILE_CCM_Q9", value);
        if (value != ((uint32_t)cfg.ccm.matrix[i] & 0xfffu)) return 12;
    }
    fx1_puts("[PASS] WB/DG/CCM profile readback\n");
    fx1_dma_prepare((void *)(uintptr_t)RAW_BASE, WIDTH * HEIGHT * 2u, FX1_DMA_TO_DEVICE);
    fx1_dma_prepare((void *)(uintptr_t)OUTPUT_BASE, OUTPUT_SLOT_BYTES, FX1_DMA_FROM_DEVICE);
    isp_stream_t stream = {0};
    st = isp_stream_start(&stream, &cfg, &wait);
    show("START_STATUS", st);
    if (st != ISP_OK) return 4;
    show("OUTPUT_WIDTH", geometry[OUTPUT_CHANNEL].width);
    show("OUTPUT_HEIGHT", geometry[OUTPUT_CHANNEL].height);
    for (unsigned index = 0; index < FRAME_COUNT; ++index) {
        unsigned slot = index & 3u;
        fx1_dma_prepare((void *)(uintptr_t)(RAW_BASE + slot * RAW_SLOT_BYTES), WIDTH * HEIGHT * 2u, FX1_DMA_TO_DEVICE);
        fx1_dma_prepare((void *)(uintptr_t)(OUTPUT_BASE + slot * OUTPUT_SLOT_BYTES), OUTPUT_SLOT_BYTES, FX1_DMA_FROM_DEVICE);
        st = isp_stream_submit(&stream, 0x1000u + index, 1000u + index);
        if (st != ISP_OK) return 5;
        isp_frame_result_t frame;
        st = isp_stream_wait(&stream, &wait, &frame);
        show("WAIT_STATUS", st);
        show("FRAME_SLOT", frame.slot); show("DMA_ERRORS", frame.dma.errors);
        show("INPUT_COUNT", frame.dma.input_count); show("OUTPUT_COUNT", frame.dma.output_count[OUTPUT_CHANNEL]);
        show("OUTPUT_TAG", frame.tag[OUTPUT_CHANNEL]);
        if (st != ISP_OK || frame.slot != slot ||
            (frame.dma.errors & ~DMA_ERROR_INPUT_PAUSED) ||
            frame.dma.input_count != index + 1 || frame.dma.output_count[OUTPUT_CHANNEL] != index + 1 ||
            frame.tag[OUTPUT_CHANNEL] != 0x1000u + index) return 6;
        uintptr_t completed_output = REG_RD(FX1_ISP_ODMA_Y_ADDR_L0_OFFSET +
                                             0x200u * OUTPUT_CHANNEL + 16u * slot);
        fx1_dma_complete((void *)completed_output, OUTPUT_SLOT_BYTES, FX1_DMA_FROM_DEVICE);
#ifdef NEON_MDF_HAS_ISP_3A
        ftel_isp_auto_result_t auto_result;
        uint64_t stats_begin = time_us(NULL);
        for (uint32_t poll = 0; poll < 1000000u; ++poll) {
            auto_status = ftel_isp_auto_process(&auto_handle, &effective, &auto_result);
            if (auto_status != FTEL_ISP_E_NO_DATA || time_us(NULL) - stats_begin >= wait.timeout_us) break;
        }
        show("3A_PROCESS_STATUS", auto_status);
        if (auto_status != FTEL_ISP_OK) return 21;
        show("3A_FRAME_ID", auto_result.frame_id);
        show("3A_CONTEXT_ID", auto_result.context_id);
        show("3A_FLAGS", auto_result.flags);
        show("3A_LUMA", auto_result.current_luma);
        show("3A_EFFECTIVE_EXPOSURE_LINES", effective.exposure_lines);
        show("3A_EFFECTIVE_ANALOG_GAIN_Q8", effective.analog_gain_q8);
        show("3A_PROPOSED_EXPOSURE_LINES", auto_result.proposed.exposure_lines);
        show("3A_PROPOSED_ANALOG_GAIN_Q8", auto_result.proposed.analog_gain_q8);
        show("3A_PROPOSED_WB_R_Q8", auto_result.proposed.wb_red_q8);
        show("3A_PROPOSED_WB_B_Q8", auto_result.proposed.wb_blue_q8);
        show("3A_AWB_VALID_ROIS", auto_result.awb_valid_rois);
        show("3A_LUX_Q16", (uint32_t)auto_result.lux_index_q16_16);
        show("3A_CCT", auto_result.cct_kelvin);
#endif
        if (isp_stream_release(&stream) != ISP_OK) return 7;
#ifdef NEON_MDF_HAS_ISP_3A
        if (index + 1u < FRAME_COUNT) {
            auto_status = ftel_isp_auto_apply_wb(&auto_handle, &auto_result, &effective);
            show("3A_APPLY_WB_STATUS", auto_status);
            if (auto_status != FTEL_ISP_OK) return 22;
        }
#endif
    }
    if (isp_stream_stop(&stream, 100000) != ISP_OK) return 8;
    if ((REG_RD(R_BLC_CTRL) & 1u) != (uint32_t)cfg.blc.enable ||
        (REG_RD(R_LSC_CTRL) & 1u) != (uint32_t)cfg.lsc.enable || REG_RD(R_DMA_ERR)) return 9;
#if FX1_ISP_RUNTIME_RGB_OUTPUT
    show("RGB888_BASE", REG_RD(FX1_ISP_ODMA_Y_ADDR_L0_OFFSET +
                               0x200u * OUTPUT_CHANNEL +
                               16u * ((FRAME_COUNT - 1u) & 3u)));
    show("RGB888_BYTES", RUNTIME_RGB_SLOT_BYTES);
#else
    show("NV12_BASE", REG_RD(FX1_ISP_ODMA_Y_ADDR_L0_OFFSET + 16u * ((FRAME_COUNT - 1u) & 3u)));
    show("NV12_BYTES", (uint32_t)geometry[0].width * geometry[0].height * 3u / 2u);
#endif
#ifdef NEON_MDF_HAS_ISP_3A
    ftel_isp_auto_reset(&auto_handle);
    fx1_puts("3A_RESULT=PASS\n");
#endif
    // fx1_puts("IMAGE_RESULT=PASS\n");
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
    for (unsigned i = 0; i < 4; ++i) {
        c.session.stream.inputs[i] = (neon_isp_session_span_t){RAW_BASE + i * SLOT_BYTES, WIDTH * HEIGHT * 2u};
        c.session.stream.outputs[i] = (neon_isp_session_buffer_t){{OUTPUT_BASE + i * SLOT_BYTES, WIDTH * HEIGHT}, {OUTPUT_BASE + i * SLOT_BYTES + 0x00400000u, WIDTH * HEIGHT / 2u}};
    }
    uint32_t active_width, active_height;
    configASSERT(neon_isp_active_geometry(&c.session.stream, &active_width, &active_height) == NEON_CAMERA_OK);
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
    return 0;
}
