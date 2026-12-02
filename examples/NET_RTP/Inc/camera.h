#ifndef NET_RTP_CAMERA_H
#define NET_RTP_CAMERA_H
// ---------------------------------------------------------------------------
// NET_RTP: camera
// Camera control windows (rtl/platform/camera/m_fpt_fx1_camera_subsystem.sv).
// ---------------------------------------------------------------------------

#include <stdint.h>

#define CAM_CSI          0xffe00000u
#define CAM_VDM          0xffe10000u
#define CAM_IIC          0xffe20000u
#define CAM_REG          0xffe30000u
#define CR_GPIO          0x04u
#define CR_RESETS        0x08u
#define CR_SOURCE        0x0cu
#define CR_WR_CTRL       0x10u
#define CR_BASE          0x14u
#define CR_STRIDE        0x18u
#define CR_SLOTS         0x1cu
#define CR_WIDTH         0x20u
#define CR_HEIGHT        0x24u
#define CR_X0            0x28u
#define CR_Y0            0x2cu
#define CR_LOCK          0x30u
#define CR_TP_W          0x34u
#define CR_TP_H          0x38u
#define CR_TP_HBLANK     0x3cu
#define CR_TP_VBLANK     0x40u
#define CR_GAIN_RG       0x44u
#define CR_GAIN_B        0x48u
#define CR_FRAMES_DONE   0x80u
#define CR_LAST_SLOT     0x84u
#define CR_RAW_BEATS     0x90u
#define CR_RAW_LINES     0x94u
#define CR_RAW_FRAMES    0x98u
#define CR_ERR_OVERFLOW  0x9cu
#define CR_ERR_SHORT     0xa0u
#define CR_STATUS        0xa8u
#define IMX274_ADDR      0x1au
#define CAM_MODE_PATTERN 0u
#define CAM_MODE_720P60  1u
#define CAM_MODE_1080P60 2u


typedef struct {
    uint32_t ready, mode, raw_w, raw_h, i2c_errors;
} cam_t;

#define CAP_RING 16u   /* > the encode-order lookahead (1 frame for N = 2) */
typedef struct {
    uint32_t next, late;
    uint32_t slot[CAP_RING], frame[CAP_RING];
} cap_t;

extern cam_t cam;
extern cap_t cap;
uint32_t cam_rd(uint32_t off);
void cam_wr(uint32_t off, uint32_t v);
void cmd_cam_init(const uint8_t *p, uint32_t len);
void cmd_cam_status(void);
void cmd_cam_wb(const uint8_t *p, uint32_t len);
void cmd_cam_raw(const uint8_t *p, uint32_t len);
uint32_t cam_writer_start(void);
uint32_t cam_capture_slot(uint32_t display, uint64_t t0, uint32_t *slot_out);

#endif
