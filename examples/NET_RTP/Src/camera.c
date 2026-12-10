// ---------------------------------------------------------------------------
// NET_RTP: camera
// IMX274 over I2C (axi_iic), MIPI CSI-2 RX, v_demosaic, I420 frame writer and the
// CAM_* commands; slot capture for the encoder.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"

#ifndef NET_RTP_CAM   /* the camera_bringup images use camera_xv.c */

// ---------------------------------------------------------------------------
// Camera (FX1_APP_CAMERA): IMX274 on FMC01 -> CSI-2 RX -> demosaic -> I420
// writer (rtl/platform/camera/m_fpt_fx1_camera_subsystem.sv). The sensor
// tables and the CSI-2 RX sequence follow the vendor reference app
// (vp1902_imx274_hdmi: mipi_cfg.c, sensor_cfgs.c).
// ---------------------------------------------------------------------------
cam_t cam;

uint32_t cam_rd(uint32_t off) { return read32(CAM_REG + off); }
void cam_wr(uint32_t off, uint32_t v) { write32(CAM_REG + off, v); }

// axi_iic (PG090) in dynamic mode, polled.
#define IIC_SOFTR 0x040u
#define IIC_ISR   0x020u
#define IIC_CR    0x100u
#define IIC_SR    0x104u
#define IIC_TX    0x108u
#define IIC_RX    0x10cu
#define IIC_PIRQ  0x120u
#define IIC_SR_BB       (1u << 2)
#define IIC_SR_RX_EMPTY (1u << 6)
#define IIC_SR_TX_EMPTY (1u << 7)
#define IIC_ISR_TX_ERR  (1u << 1)

static void iic_reset(void) {
    write32(CAM_IIC + IIC_SOFTR, 0xau);
    delay_us(10u);
    write32(CAM_IIC + IIC_PIRQ, 0x0fu);
    write32(CAM_IIC + IIC_CR, 0x02u);   // TX FIFO reset
    write32(CAM_IIC + IIC_CR, 0x01u);   // enable
}

static int iic_wait_idle(void) {
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t sr = read32(CAM_IIC + IIC_SR);
        if ((sr & IIC_SR_TX_EMPTY) != 0u && (sr & IIC_SR_BB) == 0u) return 0;
    }
    return -1;
}

// 16-bit register address, 8-bit data (IMX274).
static int iic_write_reg(uint32_t reg, uint32_t value) {
    write32(CAM_IIC + IIC_ISR, read32(CAM_IIC + IIC_ISR));
    write32(CAM_IIC + IIC_TX, 0x100u | (IMX274_ADDR << 1));
    write32(CAM_IIC + IIC_TX, (reg >> 8) & 0xffu);
    write32(CAM_IIC + IIC_TX, reg & 0xffu);
    write32(CAM_IIC + IIC_TX, 0x200u | (value & 0xffu));
    if (iic_wait_idle() != 0) { iic_reset(); return -1; }
    if ((read32(CAM_IIC + IIC_ISR) & IIC_ISR_TX_ERR) != 0u) { iic_reset(); return -2; }
    return 0;
}

static int iic_read_reg(uint32_t reg, uint32_t *value) {
    write32(CAM_IIC + IIC_ISR, read32(CAM_IIC + IIC_ISR));
    write32(CAM_IIC + IIC_TX, 0x100u | (IMX274_ADDR << 1));
    write32(CAM_IIC + IIC_TX, (reg >> 8) & 0xffu);
    write32(CAM_IIC + IIC_TX, 0x200u | (reg & 0xffu));
    if (iic_wait_idle() != 0) { iic_reset(); return -1; }
    if ((read32(CAM_IIC + IIC_ISR) & IIC_ISR_TX_ERR) != 0u) { iic_reset(); return -2; }
    write32(CAM_IIC + IIC_TX, 0x100u | (IMX274_ADDR << 1) | 1u);
    write32(CAM_IIC + IIC_TX, 0x200u | 1u);
    for (uint32_t i = 0; i < 200000u; ++i) {
        if ((read32(CAM_IIC + IIC_SR) & IIC_SR_RX_EMPTY) == 0u) {
            *value = read32(CAM_IIC + IIC_RX) & 0xffu;
            (void)iic_wait_idle();
            return 0;
        }
    }
    iic_reset();
    return -3;
}

// IMX274 tables: common prefix + mode suffix (vendor sensor_cfgs.c). Each
// entry is {reg, value}; the suffix ends with streaming on.
static const uint16_t imx274_prefix[][2] = {
    {0x3000,0x12},{0x3120,0xF0},{0x3121,0x00},{0x3122,0x02},{0x3129,0x9C},{0x312A,0x02},
    {0x312D,0x02},{0x310B,0x00},{0x304C,0x00},{0x304D,0x03},{0x331C,0x1A},{0x331D,0x00},
    {0x3502,0x02},{0x3529,0x0E},{0x352A,0x0E},{0x352B,0x0E},{0x3538,0x0E},{0x3539,0x0E},
    {0x3553,0x00},{0x357D,0x05},{0x357F,0x05},{0x3581,0x04},{0x3583,0x76},{0x3587,0x01},
    {0x35BB,0x0E},{0x35BC,0x0E},{0x35BD,0x0E},{0x35BE,0x0E},{0x35BF,0x0E},{0x366E,0x00},
    {0x366F,0x00},{0x3670,0x00},{0x3671,0x00},{0x3304,0x32},{0x3305,0x00},{0x3306,0x32},
    {0x3307,0x00},{0x3590,0x32},{0x3591,0x00},{0x3686,0x32},{0x3687,0x00},
};
static const uint16_t imx274_720p60[][2] = {
    {0x3004,0x03},{0x3005,0x31},{0x3006,0x00},{0x3007,0x09},{0x300E,0x01},{0x300F,0x00},
    {0x301A,0x00},{0x306B,0x05},{0x30E2,0x03},{0x30F6,0x04},{0x30F7,0x01},{0x30F8,0x06},
    {0x30F9,0x09},{0x30FA,0x00},{0x30EE,0x01},{0x3130,0xE2},{0x3131,0x02},{0x3132,0xDE},
    {0x3133,0x02},{0x3342,0x0A},{0x3343,0x00},{0x3344,0x1B},{0x3345,0x00},{0x33A6,0x01},
    {0x3528,0x0E},{0x3554,0x00},{0x3555,0x01},{0x3556,0x01},{0x3557,0x01},{0x3558,0x01},
    {0x3559,0x00},{0x355A,0x00},{0x35BA,0x0E},{0x366A,0x1B},{0x366B,0x19},{0x366C,0x17},
    {0x366D,0x17},{0x3A41,0x04},{0x3012,0x05},{0x3000,0x00},{0x303E,0x02},{0x30F4,0x00},
    {0x3018,0xA2},
};
static const uint16_t imx274_1080p60[][2] = {
    {0x3004,0x02},{0x3005,0x21},{0x3006,0x00},{0x3007,0x11},{0x300E,0x01},{0x300F,0x00},
    {0x301A,0x00},{0x306B,0x05},{0x30E2,0x02},{0x30F6,0x04},{0x30F7,0x01},{0x30F8,0x06},
    {0x30F9,0x09},{0x30FA,0x00},{0x30EE,0x01},{0x3130,0x4E},{0x3131,0x04},{0x3132,0x46},
    {0x3133,0x04},{0x3342,0x0A},{0x3343,0x00},{0x3344,0x1A},{0x3345,0x00},{0x33A6,0x01},
    {0x3528,0x0E},{0x3554,0x00},{0x3555,0x01},{0x3556,0x01},{0x3557,0x01},{0x3558,0x01},
    {0x3559,0x00},{0x355A,0x00},{0x35BA,0x0E},{0x366A,0x1B},{0x366B,0x1A},{0x366C,0x19},
    {0x366D,0x17},{0x3A41,0x08},{0x3012,0x03},{0x3000,0x00},{0x303E,0x02},{0x30F4,0x00},
    {0x3018,0xA2},
};

static uint32_t imx274_write_table(const uint16_t (*t)[2], uint32_t n) {
    uint32_t errors = 0u;
    for (uint32_t i = 0; i < n; ++i) {
        if (iic_write_reg(t[i][0], t[i][1]) != 0) errors++;
        delay_us(100u);
    }
    return errors;
}

// CSI-2 RX controller (PG232): CCR 0x00 [0] enable [1] soft reset,
// PCR 0x04 [1:0] active lanes - 1, CSR 0x10 [0] reset in progress.
static uint32_t csi_enable(uint32_t lanes) {
    write32(CAM_CSI + 0x00u, read32(CAM_CSI + 0x00u) | 2u);
    for (uint32_t i = 0; i < 1000000u && (read32(CAM_CSI + 0x10u) & 1u) != 0u; ++i) {}
    write32(CAM_CSI + 0x04u, lanes - 1u);
    write32(CAM_CSI + 0x28u, 0u);                       // IER: no interrupts
    write32(CAM_CSI + 0x00u, read32(CAM_CSI + 0x00u) & ~2u);
    write32(CAM_CSI + 0x20u, 1u);                       // GIER
    write32(CAM_CSI + 0x00u, read32(CAM_CSI + 0x00u) | 1u);
    return (read32(CAM_CSI + 0x04u) & 3u) == lanes - 1u ? 0u : ERR_CAM_CSI;
}

// v_demosaic: 0x10 width, 0x18 height, 0x28 bayer phase, 0x00 ap_ctrl.
static void demosaic_start(uint32_t w, uint32_t h, uint32_t phase) {
    cam_wr(CR_RESETS, 0x2u);            // demosaic in reset
    delay_us(10u);
    cam_wr(CR_RESETS, 0x3u);
    write32(CAM_VDM + 0x10u, w);
    write32(CAM_VDM + 0x18u, h);
    write32(CAM_VDM + 0x28u, phase);
    write32(CAM_VDM + 0x00u, 0x81u);    // auto-restart + start
}

// CAM_INIT payload: mode:u32 (0 pattern, 1 sensor 720p60, 2 sensor 1080p60),
// p1:u32 p2:u32 (pattern: width, height; sensor: bayer phase, unused).
// Response: raw width, raw height, raw frames counted in 0.2 s, i2c errors,
// status register, sensor 0x3000 read-back.
void cmd_cam_init(const uint8_t *p, uint32_t len) {
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t mode = get_u32(p), p1 = get_u32(p + 4), p2 = get_u32(p + 8);
    cam.ready = 0u;
    cam.mode = mode;
    cam.i2c_errors = 0u;
    cam_wr(CR_WR_CTRL, 0u);
    cam_wr(CR_LOCK, 0xffu);
    uint32_t result = 0u, readback = 0xffffffffu;
    if (mode == CAM_MODE_PATTERN) {
        cam_wr(CR_SOURCE, 0u);
        cam_wr(CR_TP_W, p1);
        cam_wr(CR_TP_H, p2);
        // About 60 frames/s at 240 MHz: line = w/4 + hblank cycles.
        const uint32_t line = 240000000u / 60u / (p2 + 30u);
        cam_wr(CR_TP_HBLANK, line > p1 / 4u + 16u ? line - p1 / 4u : 16u);
        cam_wr(CR_TP_VBLANK, 30u * line);
        cam_wr(CR_SOURCE, 1u);
        cam.raw_w = p1;
        cam.raw_h = p2;
        delay_us(100000u);
    } else {
        cam_wr(CR_SOURCE, 0u);
        cam_wr(CR_RESETS, 0x0u);                   // demosaic + CSI video in reset
        cam_wr(CR_GPIO, 0x7u);                     // sensor reset pulse (vendor CamReset)
        cam_wr(CR_GPIO, 0x6u);
        delay_us(1000u);
        cam_wr(CR_GPIO, 0x7u);
        delay_us(20000u);
        // Start the demosaic first with the nominal mode size (as the vendor
        // app does): it must accept data before the sensor streams, or the
        // CSI-2 RX output stalls on its first beat.
        const uint32_t nom_w = mode == CAM_MODE_1080P60 ? 1920u : 1280u;
        const uint32_t nom_h = mode == CAM_MODE_1080P60 ? 1080u : 720u;
        cam_wr(CR_RESETS, 0x2u);                   // CSI video out of reset
        demosaic_start(nom_w, nom_h, p1);
        iic_reset();
        result = csi_enable(4u);
        cam.i2c_errors = imx274_write_table(imx274_prefix, sizeof imx274_prefix / sizeof imx274_prefix[0]);
        if (mode == CAM_MODE_1080P60) {
            cam.i2c_errors += imx274_write_table(imx274_1080p60, sizeof imx274_1080p60 / sizeof imx274_1080p60[0]);
        } else {
            cam.i2c_errors += imx274_write_table(imx274_720p60, sizeof imx274_720p60 / sizeof imx274_720p60[0]);
        }
        if (iic_read_reg(0x3018u, &readback) != 0) cam.i2c_errors++;
        if (cam.i2c_errors != 0u && result == 0u) result = ERR_CAM_I2C;
        delay_us(200000u);                         // let frames arrive
        // Measured CSI frame (the RTL counters count valid beats, also while
        // stalled, so use them as a report only); the demosaic and the crop
        // use the nominal size.
        uart_puts("LOG CAM measured raw beats/line="); uart_dec(cam_rd(CR_RAW_BEATS));
        uart_puts(" lines="); uart_dec(cam_rd(CR_RAW_LINES));
        uart_puts(" writer line beats="); uart_dec(cam_rd(0x88u));
        uart_puts(" writer lines="); uart_dec(cam_rd(0x8cu));
        uart_puts("\r\n");
        cam.raw_w = nom_w;
        cam.raw_h = nom_h;
    }
    // Frames through the demosaic (writer input SOF count), 0.2 s.
    const uint32_t f0 = cam_rd(0xa4u);
    delay_us(200000u);
    const uint32_t raw_frames = cam_rd(0xa4u) - f0;
    if (result == 0u && mode != CAM_MODE_PATTERN && raw_frames == 0u) result = ERR_CAM_NO_FRAME;
    cam.ready = result == 0u;
    uart_puts("LOG CAM mode="); uart_dec(mode);
    uart_puts(" raw="); uart_dec(cam.raw_w); uart_putc('x'); uart_dec(cam.raw_h);
    uart_puts(" frames/0.2s="); uart_dec(raw_frames);
    uart_puts(" i2c_err="); uart_dec(cam.i2c_errors);
    log_field(" status=", cam_rd(CR_STATUS));
    uart_puts("\r\n");
    const uint32_t words[6] = {cam.raw_w, cam.raw_h, raw_frames, cam.i2c_errors, cam_rd(CR_STATUS), readback};
    send_response(result, words, 6u);
}

// CAM_STATUS: frames done, last slot, lock slot, raw w, raw h, raw frames,
// overflow, short, slot base, slot stride.
void cmd_cam_status(void) {
    const uint32_t words[10] = {
        cam_rd(CR_FRAMES_DONE), cam_rd(CR_LAST_SLOT), cam_rd(CR_LOCK), cam_rd(CR_RAW_BEATS) * 4u,
        cam_rd(CR_RAW_LINES), cam_rd(CR_RAW_FRAMES), cam_rd(CR_ERR_OVERFLOW), cam_rd(CR_ERR_SHORT),
        cam_rd(CR_BASE), cam_rd(CR_STRIDE),
    };
    send_response(cam.ready ? 0u : ERR_CAM_NOT_INIT, words, 10u);
}

// CAM_WB payload: r:u32 g:u32 b:u32 white-balance gains, 8.8 fixed point.
void cmd_cam_wb(const uint8_t *p, uint32_t len) {
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t r = get_u32(p) & 0xffffu, g = get_u32(p + 4) & 0xffffu, b = get_u32(p + 8) & 0xffffu;
    cam_wr(CR_GAIN_RG, (g << 16) | r);
    cam_wr(CR_GAIN_B, b);
    const uint32_t words[2] = {cam_rd(CR_GAIN_RG), cam_rd(CR_GAIN_B)};
    send_response(0u, words, 2u);
}

// CAM_RAW: payload u32 [0] = 1 selects the RAW Bayer bypass (camera SOURCE[1]):
// the writer stores the sensor's RAW8 samples (before the demosaic) as Y,
// U = V = 128, no white balance. CAM_INIT clears it. The writer is stopped
// here; START restarts it. Returns SOURCE: bit 1 stays 0 on an image whose
// camera block has no RAW bypass.
void cmd_cam_raw(const uint8_t *p, uint32_t len) {
    if (len != 4u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t on = get_u32(p) & 1u;
    cam_wr(CR_WR_CTRL, 0u);
    cam_wr(CR_SOURCE, (cam_rd(CR_SOURCE) & 1u) | (on << 1));
    const uint32_t source = cam_rd(CR_SOURCE);
    send_response(0u, &source, 1u);
}

void cam_writer_stop(void) { cam_wr(CR_WR_CTRL, 0u); }

// Latest complete camera frame; its slot stays locked while it is encoded (and
// afterwards, so the host can read the last encoded frame).
uint32_t cam_frame(uint32_t *cmb_out) {
    const uint32_t slot = cam_rd(CR_LAST_SLOT) & 0xffu;
    cam_wr(CR_LOCK, slot);
    *cmb_out = slot_addr(slot);
    return 0u;
}

// Start the frame writer into the CMB slots for the configured size.
uint32_t cam_writer_start(void) {
    if (!cam.ready) return ERR_CAM_NOT_INIT;
    if ((cfg.width & 127u) != 0u || cfg.width > cam.raw_w || cfg.height > cam.raw_h) return ERR_BAD_CFG;
    cam_wr(CR_WR_CTRL, 0u);
    cam_wr(CR_BASE, CMB_BASE);
    cam_wr(CR_STRIDE, cfg.slot_stride);
    cam_wr(CR_SLOTS, cfg.slots);
    cam_wr(CR_WIDTH, cfg.width);
    cam_wr(CR_HEIGHT, cfg.height);
    cam_wr(CR_X0, ((cam.raw_w - cfg.width) / 2u) & ~7u);
    cam_wr(CR_Y0, ((cam.raw_h - cfg.height) / 2u) & ~1u);
    cam_wr(CR_LOCK, 0xffu);
    const uint32_t f0 = cam_rd(CR_FRAMES_DONE);
    cam_wr(CR_WR_CTRL, 1u);
    for (uint32_t i = 0; i < 1000u; ++i) {          // first frame within 1 s
        if (cam_rd(CR_FRAMES_DONE) - f0 >= 2u) return 0u;
        delay_us(1000u);
    }
    return ERR_CAM_NO_FRAME;
}

/* Camera with B frames (GOP M > 2). A B frame is encoded after the next
 * reference, so every frame is captured at its display time (t0 + d * period:
 * the latest complete slot, then the FRAMES_DONE count) and encoded later, in
 * encode order, from that slot. The writer keeps filling the other slots, so
 * the ring must hold a captured frame until it is encoded (the tool uses 64
 * slots); otherwise this returns ERR_CAM_OVERRUN instead of encoding a torn
 * frame. */
cap_t cap;

uint32_t cam_capture_slot(uint32_t display, uint64_t t0, uint32_t *slot_out) {
    while (cap.next <= display) {
        if (cfg.period_cycles != 0u) {
            const uint64_t due = t0 + (uint64_t)cap.next * cfg.period_cycles;
            uint64_t now = read_cycles();
            while (now < due) now = read_cycles();
            if (now - due > cfg.period_cycles) cap.late++;   /* captured over one period late */
        }
        cap.slot[cap.next % CAP_RING] = cam_rd(CR_LAST_SLOT) & 0xffu;
        cap.frame[cap.next % CAP_RING] = cam_rd(CR_FRAMES_DONE);
        cap.next++;
    }
    if (cap.next - display > CAP_RING) return ERR_BAD_CFG;
    const uint32_t slot = cap.slot[display % CAP_RING];
    cam_wr(CR_LOCK, slot);
    /* Frame F in slot s is overwritten once the writer starts frame F + slots,
     * i.e. FRAMES_DONE >= F + slots - 1. Checked after locking the slot. */
    if (cam_rd(CR_FRAMES_DONE) - cap.frame[display % CAP_RING] + 2u > cfg.slots) return ERR_CAM_OVERRUN;
    *slot_out = slot;
    return 0u;
}

#endif /* !NET_RTP_CAM */
