// ---------------------------------------------------------------------------
// NET_RTP: camera on the camera_bringup Xilinx video images (PLATFORM=cam)
// live-xilinx-isp-h264-eth[-190mhz]: IMX274 1080p30 -> Xilinx CSI-2 RX -> RAW8 ->
// v_demosaic -> v_csc (BT.601 limited YUV420) -> I420 writer -> DDR slots
// 0x8200_0000 / 0x8240_0000 (camera_bringup/ISP_BRINGUP.md, rtl/m_fpt_fx1_i420_writer.sv).
// The resident firmware has already started the sensor and the video cores when
// it runs this app; CAM_INIT writes the same demosaic/CSC setup again (with the
// white balance in the CSC matrix) and checks that frames arrive.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"

#ifdef NET_RTP_CAM

#define DEMOSAIC(o)  (XV_BASE + (o))
#define CSC(o)       (XV_BASE + 0x100u + (o))
#define CAPTURE(o)   (XV_BASE + 0x200u + (o))
#define CAP_ARM      0x001u   // 0x00: bit 0 arm, bit 1 abort, bit 8 slot 1
#define CAP_ABORT    0x002u
#define CAP_SLOT1    0x100u
#define CAP_BUSY     0x1u     // 0x04: busy, complete (after the last DDR write response), error
#define CAP_DONE     0x2u
#define CAP_ERROR    0x4u
#define XV_CAP_TIMEOUT_US 500000u   // arm -> next SOF -> frame written: < 2 frames at 30 fps

cam_t cam;
cap_t cap;

typedef struct {
    int32_t armed;                  // slot the writer is capturing into, -1 = none
    uint32_t captured, errors, timeouts, last_slot, lock_slot;
    uint32_t gain[3];               // white balance R, G, B (8.8), applied in the CSC matrix
    uint32_t wait_cycles;           // capture wait of the last frame
    uint32_t fix_cycles, fix_max;   // chroma relayout of the last frame, maximum
} xv_t;
static xv_t xv = {.armed = -1};

uint32_t cam_rd(uint32_t off) { return read32(XV_BASE + off); }
void cam_wr(uint32_t off, uint32_t v) { write32(XV_BASE + off, v); }

static uint32_t xv_slot_addr(uint32_t slot) { return XV_SLOT0 + slot * XV_SLOT_BYTES; }

static int xv_wait_idle(uint32_t us) {
    const uint64_t end = read_cycles() + (uint64_t)us * (CPU_CLOCK_HZ / 1000000u);
    while ((read32(CAPTURE(0x04u)) & CAP_BUSY) != 0u) {
        if (read_cycles() > end) return -1;
    }
    return 0;
}

void cam_writer_stop(void) {
    if ((read32(CAPTURE(0x04u)) & CAP_BUSY) != 0u) write32(CAPTURE(0x00u), CAP_ABORT);
    (void)xv_wait_idle(100000u);
    xv.armed = -1;
}

// The writer must be idle; a new arm clears the done/error status.
static void xv_arm(uint32_t slot) {
    write32(CAPTURE(0x00u), CAP_ARM | (slot != 0u ? CAP_SLOT1 : 0u));
    io_fence();
    xv.armed = (int32_t)slot;
}

// Waits for the armed capture: 0, ERR_CAM_NO_FRAME (timeout) or ERR_CAM_CSI (error).
static uint32_t xv_wait_done(void) {
    const uint64_t t0 = read_cycles();
    const uint64_t end = t0 + (uint64_t)XV_CAP_TIMEOUT_US * (CPU_CLOCK_HZ / 1000000u);
    uint32_t st;
    do {
        st = read32(CAPTURE(0x04u));
    } while ((st & CAP_BUSY) != 0u && read_cycles() < end);
    xv.wait_cycles = (uint32_t)(read_cycles() - t0);
    if ((st & CAP_BUSY) != 0u) { xv.timeouts++; return ERR_CAM_NO_FRAME; }
    if ((st & (CAP_DONE | CAP_ERROR)) != CAP_DONE) { xv.errors++; return ERR_CAM_CSI; }
    return 0u;
}

// BT.601 limited-range RGB -> YCbCr in signed Q4.12, rows Y Cb Cr, columns R G B
// (camera_live_probe.c configure_isp). White balance scales the columns.
static const int16_t xv_matrix[9] = {
     1056,  2064,   400,
     -608, -1184,  1792,
     1792, -1504,  -288,
};

static void xv_write_matrix(void) {
    for (uint32_t i = 0; i < 9u; ++i) {
        int32_t c = (int32_t)xv_matrix[i] * (int32_t)xv.gain[i % 3u] / 256;
        if (c > 32767) c = 32767;
        if (c < -32768) c = -32768;
        write32(CSC(0x50u + 8u * i), (uint32_t)(uint16_t)(int16_t)c);
    }
}

// Same register sequence as the resident firmware (configure_isp).
static int xv_configure(uint32_t phase) {
    write32(DEMOSAIC(0x10u), XV_WIDTH);
    write32(DEMOSAIC(0x18u), XV_HEIGHT);
    write32(DEMOSAIC(0x20u), 0u);          // normal demosaic
    write32(DEMOSAIC(0x28u), phase);       // Bayer phase (0 = the IMX274 reference)
    write32(CSC(0x10u), 0u);               // input RGB
    write32(CSC(0x18u), 3u);               // output YCbCr 4:2:0
    write32(CSC(0x20u), XV_WIDTH);
    write32(CSC(0x28u), XV_HEIGHT);
    xv_write_matrix();
    write32(CSC(0x98u), 16u);
    write32(CSC(0xa0u), 128u);
    write32(CSC(0xa8u), 128u);
    write32(CSC(0xb0u), 0u);
    write32(CSC(0xb8u), 255u);
    io_fence();
    if (read32(DEMOSAIC(0x10u)) != XV_WIDTH || read32(CSC(0x18u)) != 3u) return 0;
    write32(CSC(0x00u), 0x81u);            // start with auto-restart
    write32(DEMOSAIC(0x00u), 0x81u);
    return 1;
}

// ---- chroma relayout -----------------------------------------------------------
// The writer packs 1080 rows: Y, Cb at +W*1080, Cr at +W*1080*5/4. The encoder
// reads a coded picture of FMSIZE rows (a multiple of 16; 1088 for 1080p with
// SPARA2 crop 4): Cb at +W*hc, Cr at +W*hc*5/4 (encoder_programming_guide.md).
// The planes are moved in place to the coded offsets; rows below 1080 repeat the
// last row, so the cropped rows do not disturb the deblocking of row 1079.
static void copy_words(uint32_t dst, uint32_t src, uint32_t bytes) {
    if (dst == src || bytes == 0u) return;
    if (dst < src) {
        for (uint32_t o = 0; o < bytes; o += 4u) write32(dst + o, read32(src + o));
    } else {
        for (uint32_t o = bytes; o != 0u;) {
            o -= 4u;
            write32(dst + o, read32(src + o));
        }
    }
}

static void fill_rows(uint32_t base, uint32_t row_bytes, uint32_t from_row, uint32_t to_row) {
    const uint32_t src = base + (from_row - 1u) * row_bytes;
    for (uint32_t r = from_row; r < to_row; ++r) copy_words(base + r * row_bytes, src, row_bytes);
}

static void xv_relayout(uint32_t base, uint32_t hc) {
    const uint32_t w = XV_WIDTH, cw = XV_WIDTH / 2u;
    const uint32_t rows = hc < XV_HEIGHT ? hc : XV_HEIGHT;
    const uint32_t c_bytes = (rows / 2u) * cw;
    const uint32_t src_cb = base + w * XV_HEIGHT, src_cr = src_cb + w * XV_HEIGHT / 4u;
    const uint32_t dst_cb = base + w * hc, dst_cr = dst_cb + w * hc / 4u;
    if (hc > XV_HEIGHT) {            // planes move up: Cr first, both copied backwards
        copy_words(dst_cr, src_cr, c_bytes);
        copy_words(dst_cb, src_cb, c_bytes);
        fill_rows(base, w, XV_HEIGHT, hc);
        fill_rows(dst_cb, cw, XV_HEIGHT / 2u, hc / 2u);
        fill_rows(dst_cr, cw, XV_HEIGHT / 2u, hc / 2u);
    } else if (hc < XV_HEIGHT) {     // planes move down: Cb first, both copied forwards
        copy_words(dst_cb, src_cb, c_bytes);
        copy_words(dst_cr, src_cr, c_bytes);
    }
    io_fence();
}

// ---- encoder interface ----------------------------------------------------------
uint32_t cam_writer_start(void) {
    if (!cam.ready) return ERR_CAM_NOT_INIT;
    if (cfg.width != XV_WIDTH || cfg.height > XV_HEIGHT + 8u) return ERR_BAD_CFG;
    cam_writer_stop();
    xv.captured = xv.errors = xv.timeouts = 0u;
    xv.fix_cycles = xv.fix_max = 0u;
    xv_arm(0u);
    return 0u;
}

// Two slots: wait for the armed capture, arm the other slot for the next frame
// (written while this one is encoded), hand this slot to the encoder. A slot is
// armed again only after its frame has been encoded (encode_frame is synchronous).
uint32_t cam_frame(uint32_t *cmb_out) {
    if (xv.armed < 0) xv_arm(xv.lock_slot ^ 1u);
    uint32_t slot = (uint32_t)xv.armed;
    uint32_t r = xv_wait_done();
    if (r != 0u) {                   // one retry on the same slot
        cam_writer_stop();
        xv_arm(slot);
        r = xv_wait_done();
        if (r != 0u) return r;
    }
    xv.captured++;
    xv.last_slot = slot;
    xv_arm(slot ^ 1u);
    const uint32_t base = xv_slot_addr(slot);
    if (cfg.height != XV_HEIGHT && (cfg.flags & CFG_FLAG_CAM_NOFIX) == 0u) {
        const uint64_t t0 = read_cycles();
        xv_relayout(base, cfg.height);
        xv.fix_cycles = (uint32_t)(read_cycles() - t0);
        if (xv.fix_cycles > xv.fix_max) xv.fix_max = xv.fix_cycles;
    }
    xv.lock_slot = slot;
    *cmb_out = base;
    return 0u;
}

// B frames need more than two slots.
uint32_t cam_capture_slot(uint32_t display, uint64_t t0, uint32_t *slot_out) {
    (void)display; (void)t0; (void)slot_out;
    return ERR_BAD_CFG;
}

void cam_log_stats(void) {
    uart_puts(" cap="); uart_dec(xv.captured);
    uart_puts(" cap_err="); uart_dec(xv.errors + xv.timeouts);
    uart_puts(" cap_wait_ms="); uart_dec(xv.wait_cycles / (CPU_CLOCK_HZ / 1000u));
    uart_puts(" fix_ms="); uart_dec(xv.fix_cycles / (CPU_CLOCK_HZ / 1000u));
    uart_puts(" fix_max_ms="); uart_dec(xv.fix_max / (CPU_CLOCK_HZ / 1000u));
}

// ---- commands ------------------------------------------------------------------
// CAM_INIT payload: mode:u32 p1:u32 (Bayer phase) p2:u32. The sensor mode is fixed
// by the resident firmware (1080p30); mode 0 (test pattern) does not exist here.
// Response: raw width, raw height, CSI frames in 0.2 s, 0, capture status of a
// test capture, lines per frame.
void cmd_cam_init(const uint8_t *p, uint32_t len) {
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t mode = get_u32(p), phase = get_u32(p + 4) & 3u;
    cam.ready = 0u;
    cam.mode = mode;
    cam.i2c_errors = 0u;
    cam.raw_w = XV_WIDTH;
    cam.raw_h = XV_HEIGHT;
    cam_writer_stop();
    if (mode == CAM_MODE_PATTERN) {
        uart_puts("LOG CAM no camera test pattern on this image\r\n");
        send_response(ERR_BAD_CFG, 0, 0u);
        return;
    }
    if (mode != CAM_MODE_1080P60) {
        uart_puts("LOG CAM mode "); uart_dec(mode);
        uart_puts(" ignored: the resident firmware runs the IMX274 at 1080p30\r\n");
    }
    if (xv.gain[1] == 0u) xv.gain[0] = xv.gain[1] = xv.gain[2] = 256u;
    uint32_t result = xv_configure(phase) ? 0u : ERR_CAM_CSI;
    const uint32_t f0 = read32(XV_MON_BASE);
    delay_us(200000u);
    const uint32_t frames = read32(XV_MON_BASE) - f0;
    const uint32_t lines = read32(XV_MON_BASE + 4u);
    if (result == 0u && frames == 0u) result = ERR_CAM_NO_FRAME;
    uint32_t cap_status = 0u;
    if (result == 0u) {              // one test capture into slot 0
        xv_arm(0u);
        result = xv_wait_done();
        cap_status = read32(CAPTURE(0x04u));
        if (result != 0u) cam_writer_stop();
        xv.armed = -1;
        xv.lock_slot = 1u;           // cam_frame starts on slot 0
    }
    cam.ready = result == 0u;
    uart_puts("LOG CAM xilinx video 1920x1080 I420 bayer_phase="); uart_dec(phase);
    uart_puts(" csi_frames/0.2s="); uart_dec(frames);
    uart_puts(" lines="); uart_dec(lines);
    log_field(" capture=", cap_status);
    uart_puts(" capture_ms="); uart_dec(xv.wait_cycles / (CPU_CLOCK_HZ / 1000u));
    log_field(" result=", result);
    uart_puts("\r\n");
    const uint32_t words[6] = {cam.raw_w, cam.raw_h, frames, 0u, cap_status, lines};
    send_response(result, words, 6u);
}

// CAM_STATUS: captured frames, last slot, slot of the last encoded frame, width,
// lines per frame, CSI frames, capture errors, capture timeouts, slot 0 base,
// slot stride.
void cmd_cam_status(void) {
    const uint32_t words[10] = {
        xv.captured, xv.last_slot, xv.lock_slot, XV_WIDTH, read32(XV_MON_BASE + 4u), read32(XV_MON_BASE),
        xv.errors, xv.timeouts, XV_SLOT0, XV_SLOT_BYTES,
    };
    send_response(cam.ready ? 0u : ERR_CAM_NOT_INIT, words, 10u);
}

// CAM_WB payload: r:u32 g:u32 b:u32 gains (8.8), applied as CSC matrix column scales.
void cmd_cam_wb(const uint8_t *p, uint32_t len) {
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t g = get_u32(p + 4u * i) & 0xffffu;
        xv.gain[i] = g ? g : 256u;
    }
    xv_write_matrix();
    const uint32_t words[2] = {(xv.gain[1] << 16) | xv.gain[0], xv.gain[2]};
    send_response(0u, words, 2u);
}

// CAM_RAW: no RAW Bayer bypass on this image (SOURCE bit 1 stays 0).
void cmd_cam_raw(const uint8_t *p, uint32_t len) {
    (void)p;
    if (len != 4u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t source = 0u;
    send_response(0u, &source, 1u);
}

#endif /* NET_RTP_CAM */
