// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: FOX ISP CH2 packed RGB888 capture (see isp_rgb.h)
//
// The capture sequence is the resident firmware's CH0 snapshot
// (camera_bringup fw/camera_live_probe.c take_snapshot(), board-tested),
// moved to the CH2 registers:
//   reset_snapshot_dma()   DMA_CTRL without IDMA_EN, wait recovery idle,
//                          W1C DONE, SOFT_RESET, wait recovery DONE
//   buffer address, STREAM_ERROR W1C, CH2 DONE W1C, CH2 FREE = slot 0,
//   DMA_CTRL |= IDMA_EN until INPUT_STREAM_FRAMES moves, then clear it,
//   wait CH2 DONE and a CH2 frame count step.
// The input-admission step is split (isp_rgb_service) so the caller can send
// the previous frame over Ethernet while this one is captured.
//
// Output configuration (crop, resizer, stride, OUTPUT_ENABLE) is written with
// ISP_EN = 0 and the pipeline enabled afterwards, as the neon-mdf driver does
// (isp_stream_open); RGB_CFG_LIVE keeps ISP_EN = 1 (first board run: CH2 never
// reported DONE). RGB_WITH_CH0 also runs CH0 (NV12, the resident firmware's
// buffers) with CH2: enabled channels share backpressure.
// ---------------------------------------------------------------------------
#include "isp_rgb.h"
#include "board.h"
#include "uart.h"
#include "fx1_eth.h"

#define ISP(off) (*(volatile uint32_t *)(uintptr_t)(ISP_BASE + (off)))

enum {
    R_VERSION       = 0x0004u,   /* COMMON_VER_ID, 0x0001_0007 */
    R_COMMON_CTRL   = 0x0008u,   /* [0] ISP_EN (RW), other bits pulses: write 0/1 only */
    R_COMMON_STATUS = 0x000cu,   /* [0] BUSY */
    R_COMMON_IRQ    = 0x0010u,
    R_FRAME_WIDTH   = 0x0018u,
    R_FRAME_HEIGHT  = 0x001cu,
    R_OUTPUT_ENABLE = 0x2020u,   /* [2:0] enabled output channels, reset CH0 */
    R_OUTPUT_IRQ    = 0x2028u,   /* OUTPUT_IRQ_STATUS */
    R_DMA_CTRL      = 0x3000u,   /* [0] IDMA_EN [1] ODMA_EN [2] SOFT_RESET (W1P) [15:8] burst-1 */
    R_DMA_STAT      = 0x3004u,   /* [0] IDMA busy [1] ODMA busy */
    R_DMA_ERR       = 0x3008u,   /* [0] align [1] IDMA underrun [2] ODMA overflow [3] AXI rd [4] AXI wr [5] stream */
    R_DMA_IRQ       = 0x3010u,
    R_CH0_FREE      = 0x3088u,
    R_CH0_DONE      = 0x308cu,
    R_CH0_FRAMES    = 0x3090u,
    R_INPUT_SRC     = 0x3180u,   /* the resident firmware sets 3: stream, sink while disarmed */
    R_STREAM_STATUS = 0x3184u,
    R_STREAM_ERROR  = 0x3188u,   /* W1C [5:0] no SOF, early SOF, short line, long line, long frame, drop */
    R_INPUT_FRAMES  = 0x318cu,   /* cleared by the DMA soft reset */
    R_INPUT_DROPS   = 0x3190u,
    R_CH2_RESIZER   = 0x3400u,   /* [0] EN, [2] UPDATED (not written), [7:3] preset */
    R_CH2_OUT_W     = 0x3414u,
    R_CH2_OUT_H     = 0x3418u,
    R_CH2_RSZ_STAT  = 0x341cu,
    R_CH2_STRIDE    = 0x3480u,
    R_CH2_FREE      = 0x3488u,
    R_CH2_DONE      = 0x348cu,   /* sticky, W1C */
    R_CH2_FRAMES    = 0x3490u,
    R_CH2_ADDR_L0   = 0x34a0u,
    R_CH2_ADDR_H0   = 0x34a4u,
    R_TUNE_ERROR    = 0x802cu,
    R_CH2_CROP_CTRL = 0x8bc0u,   /* [0] enable */
    R_CH2_CROP_ORIG = 0x8bc4u,   /* x | y << 16 */
    R_CH2_CROP_SIZE = 0x8bc8u,   /* w | h << 16 */
    R_CH2_GEOMETRY  = 0x8bccu,   /* [0] VALID [1] BUSY [7:4] ERROR */
    R_CH2_LIMIT     = 0x8bd8u,   /* max w | max h << 16 */
    R_RECOVERY      = 0x8c00u,   /* [0] BUSY, [1] DONE (W1C) */
};

#define DMA_IDMA_EN     0x1u
#define DMA_ODMA_EN     0x2u
#define DMA_SOFT_RESET  0x4u
#define RECOVERY_BUSY   0x1u
#define RECOVERY_DONE   0x2u
#define RESIZER_RW      0xf9u
#define ISP_V107        0x00010007u

#ifdef RGB_WITH_CH0
#define OUT_MASK        5u           /* CH0 + CH2 */
#else
#define OUT_MASK        4u           /* CH2 only */
#endif

isp_rgb_stats_t isp_rgb;

static struct {
    uint32_t valid;
    uint32_t out_en, resizer, crop_ctrl, crop_orig, crop_size, stride, addr_l, addr_h, dma_ctrl, isp_en;
} saved;
static uint32_t dma_base;          /* DMA_CTRL with ODMA_EN, without IDMA_EN / SOFT_RESET */
static uint32_t state;             /* 0 idle, 1 admitting input, 2 waiting for CH2 DONE */
static uint32_t prev_in, prev_out;
#ifdef RGB_WITH_CH0
static uint32_t prev_out0;
#endif
static uint64_t t_state;

static uint64_t ms_cycles(uint32_t ms) { return (uint64_t)ms * (SYS_HZ / 1000u); }

static int wait_bits(uint32_t off, uint32_t mask, uint32_t want, uint32_t ms)
{
    const uint64_t t0 = fx1_eth_cycles();
    while ((ISP(off) & mask) != want) {
        if (fx1_eth_cycles() - t0 > ms_cycles(ms)) return 0;
    }
    return 1;
}

static uint32_t reset_dma(void)
{
    ISP(R_DMA_CTRL) = dma_base;
    if (!wait_bits(R_RECOVERY, RECOVERY_BUSY, 0u, 2000u)) return ISP_E_RECOVERY;
    ISP(R_RECOVERY) = RECOVERY_DONE;
    ISP(R_DMA_CTRL) = dma_base | DMA_SOFT_RESET;
    if (!wait_bits(R_RECOVERY, RECOVERY_BUSY | RECOVERY_DONE, RECOVERY_DONE, 2000u)) return ISP_E_RECOVERY;
    isp_rgb.recoveries++;
    return 0u;
}

static void pipeline_off(void)
{
#ifndef RGB_CFG_LIVE
    ISP(R_COMMON_CTRL) = 0u;                 /* ISP_EN off: no pulse bits re-sent */
    io_fence();
    (void)wait_bits(R_COMMON_STATUS, 1u, 0u, 100u);
#endif
}

static void pipeline_on(void)
{
#ifndef RGB_CFG_LIVE
    io_fence();
    ISP(R_COMMON_CTRL) = 1u;
    io_fence();
#endif
}

void isp_rgb_dump(const char *tag)
{
    uart_puts("LOG ISP DIAG ");
    uart_puts(tag);
    uart_kx("ctrl", ISP(R_COMMON_CTRL));
    uart_kx("status", ISP(R_COMMON_STATUS));
    uart_kx("irq", ISP(R_COMMON_IRQ));
    uart_kx("out_en", ISP(R_OUTPUT_ENABLE));
    uart_kx("out_irq", ISP(R_OUTPUT_IRQ));
    uart_kx("dma_ctrl", ISP(R_DMA_CTRL));
    uart_kx("dma_stat", ISP(R_DMA_STAT));
    uart_kx("dma_err", ISP(R_DMA_ERR));
    uart_kx("dma_irq", ISP(R_DMA_IRQ));
    uart_kx("src", ISP(R_INPUT_SRC));
    uart_kx("in_stat", ISP(R_STREAM_STATUS));
    uart_kx("in_err", ISP(R_STREAM_ERROR));
    uart_kv("in_frames", ISP(R_INPUT_FRAMES));
    uart_kv("in_drops", ISP(R_INPUT_DROPS));
    uart_kx("ch0_free", ISP(R_CH0_FREE));
    uart_kx("ch0_done", ISP(R_CH0_DONE));
    uart_kv("ch0_frames", ISP(R_CH0_FRAMES));
    uart_kx("ch2_free", ISP(R_CH2_FREE));
    uart_kx("ch2_done", ISP(R_CH2_DONE));
    uart_kv("ch2_frames", ISP(R_CH2_FRAMES));
    uart_kx("ch2_addr", ISP(R_CH2_ADDR_L0));
    uart_kv("ch2_stride", ISP(R_CH2_STRIDE));
    uart_kx("rsz", ISP(R_CH2_RESIZER));
    uart_kx("rsz_stat", ISP(R_CH2_RSZ_STAT));
    uart_kx("geometry", ISP(R_CH2_GEOMETRY));
    uart_kx("recovery", ISP(R_RECOVERY));
    uart_kx("tune_error", ISP(R_TUNE_ERROR));
    uart_puts("\r\n");
}

static int geometry_ok(void)
{
    return (ISP(R_CH2_GEOMETRY) & 0xf3u) == 1u && (ISP(R_CH2_OUT_W) & 0x1fffu) == RGB_WIDTH &&
           (ISP(R_CH2_OUT_H) & 0x1fffu) == RGB_HEIGHT;
}

static int wait_geometry(uint32_t ms)
{
    const uint64_t t0 = fx1_eth_cycles();
    while (!geometry_ok()) {
        if (fx1_eth_cycles() - t0 > ms_cycles(ms)) return 0;
    }
    return 1;
}

static void log_geometry(const char *tag)
{
    uart_puts("LOG ISP ");
    uart_puts(tag);
    uart_kx("geometry", ISP(R_CH2_GEOMETRY));
    uart_kv("out_w", ISP(R_CH2_OUT_W) & 0x1fffu);
    uart_kv("out_h", ISP(R_CH2_OUT_H) & 0x1fffu);
    uart_kx("resizer", ISP(R_CH2_RESIZER));
    uart_kx("crop", ISP(R_CH2_CROP_CTRL));
    uart_kx("crop_size", ISP(R_CH2_CROP_SIZE));
    uart_kx("out_en", ISP(R_OUTPUT_ENABLE));
    uart_kx("ctrl", ISP(R_COMMON_CTRL));
    uart_kx("status", ISP(R_COMMON_STATUS));
    uart_kx("tune_error", ISP(R_TUNE_ERROR));
    uart_puts("\r\n");
}

uint32_t isp_rgb_open(void)
{
    isp_rgb = (isp_rgb_stats_t){0};
    state = 0u;
    isp_rgb.version = ISP(R_VERSION);
    isp_rgb.width = ISP(R_FRAME_WIDTH) & 0x1fffu;
    isp_rgb.height = ISP(R_FRAME_HEIGHT) & 0x1fffu;
    isp_rgb.limit = ISP(R_CH2_LIMIT);
    uart_puts("LOG ISP");
    uart_kx("version", isp_rgb.version);
    uart_kv("width", isp_rgb.width);
    uart_kv("height", isp_rgb.height);
    uart_kx("ctrl", ISP(R_COMMON_CTRL));
    uart_kx("dma", ISP(R_DMA_CTRL));
    uart_kx("out_en", ISP(R_OUTPUT_ENABLE));
    uart_kx("src", ISP(R_INPUT_SRC));
    uart_kx("ch2_limit", isp_rgb.limit);
    uart_kv("in_frames", ISP(R_INPUT_FRAMES));
    uart_puts("\r\n");
    if (isp_rgb.version != ISP_V107) return ISP_E_VERSION;

    saved.out_en = ISP(R_OUTPUT_ENABLE);
    saved.resizer = ISP(R_CH2_RESIZER);
    saved.crop_ctrl = ISP(R_CH2_CROP_CTRL);
    saved.crop_orig = ISP(R_CH2_CROP_ORIG);
    saved.crop_size = ISP(R_CH2_CROP_SIZE);
    saved.stride = ISP(R_CH2_STRIDE);
    saved.addr_l = ISP(R_CH2_ADDR_L0);
    saved.addr_h = ISP(R_CH2_ADDR_H0);
    saved.dma_ctrl = ISP(R_DMA_CTRL);
    saved.isp_en = ISP(R_COMMON_CTRL) & 1u;
    saved.valid = 1u;
    dma_base = (saved.dma_ctrl & ~(DMA_IDMA_EN | DMA_SOFT_RESET)) | DMA_ODMA_EN;

    /* Input disarmed and the DMA drained before the CH2 geometry changes. */
    uint32_t r = reset_dma();
    if (r) {
        isp_rgb_close();
        return r;
    }
    /* Active size: min(W, 3840) & ~1 (COMMON_FRAME_WIDTH, stream input, CROP = 0). */
    const uint32_t w = (isp_rgb.width > 3840u ? 3840u : isp_rgb.width) & ~1u;
    const uint32_t h = (isp_rgb.height > 2160u ? 2160u : isp_rgb.height) & ~1u;
    if (w < RGB_WIDTH || h < RGB_HEIGHT) {
        isp_rgb_close();
        return ISP_E_GEOMETRY;
    }
    pipeline_off();
#ifdef RGB_CROP
    const uint32_t x0 = ((w - RGB_WIDTH) / 2u) & ~1u, y0 = ((h - RGB_HEIGHT) / 2u) & ~1u;
    ISP(R_CH2_CROP_ORIG) = x0 | (y0 << 16);
    ISP(R_CH2_CROP_SIZE) = RGB_WIDTH | (RGB_HEIGHT << 16);
    ISP(R_CH2_CROP_CTRL) = 1u;
    ISP(R_CH2_RESIZER) = ISP(R_CH2_RESIZER) & ~RESIZER_RW;          /* resizer off, preset 0 */
#else
    ISP(R_CH2_CROP_ORIG) = 0u;
    ISP(R_CH2_CROP_SIZE) = w | (h << 16);
    ISP(R_CH2_CROP_CTRL) = 0u;                                       /* full active image */
    ISP(R_CH2_RESIZER) = (ISP(R_CH2_RESIZER) & ~RESIZER_RW) | (RGB_PRESET << 3) | 1u;
#endif
    ISP(R_CH2_STRIDE) = RGB_STRIDE;
    ISP(R_OUTPUT_ENABLE) = OUT_MASK;
    pipeline_on();
    io_fence();
    if (!wait_geometry(500u)) {
        log_geometry("CH2 geometry not settled, ISP_EN off/on");
        ISP(R_COMMON_CTRL) = 0u;
        io_fence();
        ISP(R_COMMON_CTRL) = 1u;
        io_fence();
        if (!wait_geometry(1000u)) {
            log_geometry("FAIL CH2 geometry");
            isp_rgb_close();
            return ISP_E_GEOMETRY;
        }
    }
    log_geometry("CH2 RGB888 ready");
    isp_rgb_dump("open");
    return 0u;
}

void isp_rgb_close(void)
{
    if (!saved.valid) return;
    (void)reset_dma();
    pipeline_off();
    ISP(R_OUTPUT_ENABLE) = saved.out_en;
    ISP(R_CH2_RESIZER) = (ISP(R_CH2_RESIZER) & ~RESIZER_RW) | (saved.resizer & RESIZER_RW);
    ISP(R_CH2_CROP_ORIG) = saved.crop_orig;
    ISP(R_CH2_CROP_SIZE) = saved.crop_size;
    ISP(R_CH2_CROP_CTRL) = saved.crop_ctrl;
    ISP(R_CH2_STRIDE) = saved.stride;
    ISP(R_CH2_ADDR_L0) = saved.addr_l;
    ISP(R_CH2_ADDR_H0) = saved.addr_h;
    ISP(R_DMA_CTRL) = saved.dma_ctrl & ~(DMA_IDMA_EN | DMA_SOFT_RESET);
    io_fence();
#ifndef RGB_CFG_LIVE
    ISP(R_COMMON_CTRL) = saved.isp_en;
    io_fence();
#endif
    saved.valid = 0u;
    state = 0u;
}

uint32_t isp_rgb_arm(uint32_t buf)
{
    const uint32_t r = reset_dma();
    if (r) return r;
    ISP(R_CH2_ADDR_L0) = buf;
    ISP(R_CH2_ADDR_H0) = 0u;
    ISP(R_STREAM_ERROR) = 0x3fu;
    ISP(R_OUTPUT_IRQ) = 0x77u;               /* sticky per-channel done/error events (W1C) */
    ISP(R_DMA_ERR) = 0x3fu;
    ISP(R_DMA_IRQ) = 0xffu;
    ISP(R_CH2_DONE) = 1u;
    prev_out = ISP(R_CH2_FRAMES);
    prev_in = ISP(R_INPUT_FRAMES);
#ifdef RGB_WITH_CH0
    ISP(R_CH0_DONE) = 1u;                    /* CH0 keeps the resident firmware's buffers */
    prev_out0 = ISP(R_CH0_FRAMES);
#endif
    io_fence();
#ifdef RGB_WITH_CH0
    ISP(R_CH0_FREE) = 1u;
#endif
    ISP(R_CH2_FREE) = 1u;
    io_fence();
    ISP(R_DMA_CTRL) = dma_base | DMA_IDMA_EN;
    state = 1u;
    t_state = fx1_eth_cycles();
    isp_rgb.armed++;
    return 0u;
}

void isp_rgb_service(void)
{
    if (state == 1u && ISP(R_INPUT_FRAMES) != prev_in) {
        ISP(R_DMA_CTRL) = dma_base;              /* one input frame admitted: no more */
        state = 2u;
        t_state = fx1_eth_cycles();
    }
}

static void sample_errors(void)
{
    isp_rgb.in_frames = ISP(R_INPUT_FRAMES);
    isp_rgb.out_frames = ISP(R_CH2_FRAMES);
    isp_rgb.last_stream_error = ISP(R_STREAM_ERROR);
    isp_rgb.last_dma_error = ISP(R_DMA_ERR);
}

uint32_t isp_rgb_poll(void)
{
    isp_rgb_service();
    if (state == 1u) {
        if (fx1_eth_cycles() - t_state <= ms_cycles(2000u)) return 0u;
        ISP(R_DMA_CTRL) = dma_base;
        state = 0u;
        isp_rgb.err_input++;
        sample_errors();
        if (isp_rgb.err_input <= 2u) isp_rgb_dump("no input frame");
        return ISP_E_NO_INPUT;
    }
    if (state == 2u) {
#ifdef RGB_WITH_CH0
        const int ch0_done = (ISP(R_CH0_DONE) & 1u) != 0u;
#else
        const int ch0_done = 1;
#endif
        if ((ISP(R_CH2_DONE) & 1u) && ch0_done) {
            state = 0u;
            sample_errors();
            if (isp_rgb.out_frames == prev_out
#ifdef RGB_WITH_CH0
                || ISP(R_CH0_FRAMES) == prev_out0
#endif
            ) {
                isp_rgb.err_count++;
                return ISP_E_COUNT;
            }
            isp_rgb.done++;
            io_fence();
            return 1u;
        }
        if (fx1_eth_cycles() - t_state <= ms_cycles(2000u)) return 0u;
        state = 0u;
        isp_rgb.err_done++;
        sample_errors();
        if (isp_rgb.err_done <= 2u) isp_rgb_dump("no CH2 DONE");
        return ISP_E_NO_DONE;
    }
    return ISP_E_STATE;
}
