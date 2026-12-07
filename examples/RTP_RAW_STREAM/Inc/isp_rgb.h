#ifndef RTP_RAW_ISP_RGB_H
#define RTP_RAW_ISP_RGB_H
// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: FOX ISP v1.07 output channel 2 (packed RGB888, max 640x640)
//
// The resident firmware (camera_bringup fw/camera_live_probe.c) owns the
// sensor, CSI RX and the ISP input (live stream, INPUT_SRC_CTRL = 3). It
// captures CH0 NV12 one frame at a time; this module does the same on CH2:
// DMA recovery (slot head back to 0), CH2 buffer 0 = the target, FREE, admit
// one input frame (DMA_CTRL.IDMA_EN until the input frame count moves), then
// wait for CH2 DONE. Only CH2 is enabled (enabled channels share backpressure,
// so the NV12 channel must not hold the RGB one). isp_rgb_close() puts back the
// registers it changed; the resident firmware reconfigures CH0 on return.
//
// Register offsets: neon-mdf arch/.../Include/fx1_isp/fx1_isp_csr.h (v1.07).
// ---------------------------------------------------------------------------

#include <stdint.h>

#ifndef RGB_WIDTH
#define RGB_WIDTH   640u
#endif
#ifndef RGB_HEIGHT
#define RGB_HEIGHT  360u
#endif
/* CH2 resizer preset: 8 = 640x360 (the full 1920x1080 view, 1/3), 14 = 640x480.
 * RGB_CROP: no resizer, a centred RGB_WIDTH x RGB_HEIGHT crop (1:1 pixels). */
#ifndef RGB_PRESET
#define RGB_PRESET  8u
#endif
#define RGB_STRIDE  (3u * RGB_WIDTH)           /* bytes per line, multiple of 16 */
#define RGB_BYTES   (RGB_STRIDE * RGB_HEIGHT)

/* isp_rgb_* status codes (0 = OK) */
#define ISP_E_VERSION   0xdead0a01u   /* not FOX ISP v1.07 */
#define ISP_E_RECOVERY  0xdead0a02u   /* DMA recovery did not finish */
#define ISP_E_GEOMETRY  0xdead0a03u   /* CH2 geometry not valid / output size wrong */
#define ISP_E_NO_INPUT  0xdead0a04u   /* no input frame admitted within 2 s */
#define ISP_E_NO_DONE   0xdead0a05u   /* no CH2 DONE within 2 s of the input frame */
#define ISP_E_COUNT     0xdead0a06u   /* DONE without a CH2 frame count step */
#define ISP_E_STATE     0xdead0a07u

typedef struct {
    uint32_t version, width, height, limit;     /* ISP active size, CH2 output limit */
    uint32_t armed, done, err_input, err_done, err_count, recoveries;
    uint32_t last_stream_error, last_dma_error;  /* sampled at each DONE / error */
    uint32_t in_frames, out_frames;              /* input stream / CH2 frame counters */
} isp_rgb_stats_t;

extern isp_rgb_stats_t isp_rgb;

uint32_t isp_rgb_open(void);            /* configure CH2, log "LOG ISP ..." */
void isp_rgb_close(void);               /* restore the saved registers */
uint32_t isp_rgb_arm(uint32_t buf);     /* start capturing the next frame into buf */
void isp_rgb_service(void);             /* stop admitting input after the frame started */
void isp_rgb_dump(const char *tag);     /* "LOG ISP DIAG" line: control, DMA, IRQ, CH0/CH2 state */
/* 0 still capturing, 1 frame complete in the armed buffer, or ISP_E_* */
uint32_t isp_rgb_poll(void);

#endif
