// ---------------------------------------------------------------------------
// NET_RTP: autostream
// NET_RTP_AUTOSTREAM=1 (FX1_APP_AUTOSTREAM): stream plain UDP after boot without a host.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"
#include "commands.h"
#include "fx1_eth.h"

#ifdef FX1_APP_AUTOSTREAM
// FX1_APP_AUTOSTREAM (image cpu_h264_uart_app_cam_eth_auto): plain UDP streaming
// without a host. If nothing arrives on UART0 within 2 s of the boot, the app runs
// what fx1_eth_stream_ctl.py would send: CAM_INIT 720p (the test pattern if the
// camera does not start), ETH_INIT, ETH_CFG with a fixed destination
// FX1_AUTO_DEST_IP:FX1_AUTO_DEST_PORT, CFG 1280x720 10 fps QP 28 IP GOP, and
// STREAM forever: RTP/UDP to that address, no subscribe, no timeout. A stream
// that stops on an error starts again after a second. Any byte on UART0 stops
// it and the app serves commands, so a host can still BOOT or reconfigure.
#ifndef FX1_AUTO_DEST_IP
#define FX1_AUTO_DEST_IP    0xAC1B360Au   // 172.27.54.10, the gateway PC; 0xFFFFFFFF = broadcast
#endif
#ifndef FX1_AUTO_DEST_PORT
#define FX1_AUTO_DEST_PORT  5004u
#endif
// Camera mode and coded picture: 720p on fu3; the camera_bringup images have
// only 1080p30, coded 1920x1088 with SPARA2 frame_crop_bottom = 4 (1080 rows).
#ifdef NET_RTP_CAM
#define AUTO_CAM_MODE   2u
#define AUTO_W          1920u
#define AUTO_H          1088u
#define AUTO_SPARA2     (4u << 6)
#else
#define AUTO_CAM_MODE   1u
#define AUTO_W          1280u
#define AUTO_H          720u
#define AUTO_SPARA2     0u
#endif
#ifndef FX1_AUTO_FPS_MILLI
#define FX1_AUTO_FPS_MILLI 10000u
#endif
static void put_u16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put_u32(uint8_t *p, uint32_t v) { put_u16(p, v); put_u16(p + 2, v >> 16); }

void autostream(void) {
    for (uint32_t t = 0; t < 200u; ++t) {   // a host talking (BOOT, PING) keeps the command mode
        if (uart_rx_ready()) return;
        fx1_eth_delay_us(10000u);
    }
    uint8_t b[28];
    uart_puts("LOG AUTO plain UDP stream, no host: send any byte on UART0 to stop\r\n");
    put_u32(b, AUTO_CAM_MODE); put_u32(b + 4, 0u); put_u32(b + 8, 0u);   // CAM_INIT, bayer phase 0
    cmd_cam_init(b, 12u);
    const uint32_t source = cam.ready ? SRC_CAMERA : SRC_PATTERN;
    if (cam.ready) {
        put_u32(b, 348u); put_u32(b + 4, 256u); put_u32(b + 8, 356u);   // white balance 1.36, 1, 1.39
        cmd_cam_wb(b, 12u);
    }
    for (uint32_t i = 0; i < 28u; ++i) b[i] = 0u;
    put_u16(b + 10, ETH_CFG_LOCK);
    put_u32(b + 12, FX1_AUTO_DEST_IP);
    put_u16(b + 16, FX1_AUTO_DEST_PORT);
    for (;;) {
        if (!fx1_eth.up) {
            uint8_t w[4];
            put_u32(w, 3000u);
            cmd_eth_init(w, 4u);
            if (fx1_eth.up) cmd_eth_cfg(b, 24u);
        }
        if (fx1_eth.up && !cfg.valid) {
            uint8_t c[28];
            put_u16(c, AUTO_W); put_u16(c + 2, AUTO_H);
            put_u32(c + 4, FX1_AUTO_FPS_MILLI);
            put_u32(c + 8, 30000u);          // frames per encoder sequence
            c[12] = 28u; c[13] = (uint8_t)source; c[14] = (uint8_t)DELIVER_STREAM; c[15] = 8u;
            put_u32(c + 16, 1u); put_u32(c + 20, AUTO_SPARA2);
            put_u32(c + 24, CFG_FLAG_ORDER | (2u << 8) | (2u << 12));   // GOP I P I P
            cmd_cfg(c, 28u);
            if (cfg.valid && source == SRC_PATTERN) cmd_pattern();
        }
        if (fx1_eth.up && cfg.valid) {
            uint8_t s3[12];
            put_u32(s3, 0u); put_u32(s3 + 4, 0u); put_u32(s3 + 8, 1000u);
            cmd_stream(s3, 12u);
            if (stream_host_stop) return;
        }
        for (uint32_t t = 0; t < 100u; ++t) {   // retry in a second
            if (uart_rx_ready()) return;
            fx1_eth_delay_us(10000u);
        }
    }
}
#endif
