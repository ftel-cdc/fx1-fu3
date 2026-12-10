// ---------------------------------------------------------------------------
// NET_RTP: command loop
// Boot banner, then FX1C packets from UART0; Ethernet is polled while idle.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"
#include "commands.h"
#include "fx1_eth.h"

static void serve_one(void) {
    static const uint8_t magic[4] = {'F', 'X', '1', 'C'};
    uint32_t matched = 0u;
    while (matched < 4u) {
        // Idle: answer ARP/ping/subscribe about every 10 ms between commands.
        const int c = uart_getc_timeout(20000u);
        if (c < 0) { fx1_eth_poll(); continue; }
        matched = ((uint8_t)c == magic[matched]) ? matched + 1u : ((uint8_t)c == magic[0] ? 1u : 0u);
    }
    uint8_t head[4];
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < 4u; ++i) {
        const int c = uart_getc_timeout(20000000u);
        if (c < 0) return;   // resync on the next magic
        head[i] = (uint8_t)c;
        sum += (uint32_t)c;
    }
    cur_cmd = head[0];
    cur_seq = head[1];
    const uint32_t len = get_u16(head + 2);

    if (cur_cmd == CMD_WRITE) {
        if (len < 4u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
        cmd_write_stream(len, &sum);
        return;
    }
    if (len > RX_BUF_BYTES) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    for (uint32_t i = 0; i < len + 4u; ++i) {
        const int c = uart_getc_timeout(20000000u);
        if (c < 0) { send_response(ERR_BAD_LEN, 0, 0u); return; }
        if (i < len) {
            rx_buf[i] = (uint8_t)c;
            sum += (uint32_t)c;
        } else {
            head[i - len] = (uint8_t)c;
        }
    }
    if (get_u32(head) != sum) { send_response(ERR_BAD_SUM, &sum, 1u); return; }

    switch (cur_cmd) {
    case CMD_PING:    cmd_ping(); break;
    case CMD_INFO:    cmd_info(); break;
    case CMD_BAUD:    cmd_baud(rx_buf, len); break;
    case CMD_CFG:     cmd_cfg(rx_buf, len); break;
    case CMD_PATTERN: cmd_pattern(); break;
    case CMD_START:   cmd_start(); break;
    case CMD_DUMP:    cmd_dump(rx_buf, len); break;
    case CMD_READ:    cmd_read(rx_buf, len); break;
    case CMD_MEMTEST: cmd_memtest(rx_buf, len); break;
    case CMD_BOOT:    cmd_boot(rx_buf, len); break;
#ifdef NET_RTP_CAM
    case CMD_EXIT:    cmd_exit(); break;
#endif
    case CMD_CAM_INIT:   cmd_cam_init(rx_buf, len); break;
    case CMD_CAM_STATUS: cmd_cam_status(); break;
    case CMD_CAM_WB:     cmd_cam_wb(rx_buf, len); break;
    case CMD_CAM_RAW:    cmd_cam_raw(rx_buf, len); break;
    case CMD_ETH_INIT:   cmd_eth_init(rx_buf, len); break;
    case CMD_ETH_CFG:    cmd_eth_cfg(rx_buf, len); break;
    case CMD_STREAM:     cmd_stream(rx_buf, len); break;
    case CMD_ETH_STATUS: cmd_eth_status(); break;
    case CMD_ETH_TEST:   cmd_eth_test(rx_buf, len); break;
    default:          send_response(ERR_BAD_CMD, 0, 0u); break;
    }
}

int main(void) {
    // No .data/.bss initialization at boot (a reset keeps DSRAM).
    cfg.valid = 0u;
    run.frames_done = 0u;
    cam.ready = 0u;
    fx1_eth_defaults();   // ETH_INIT starts the MAC; until then the idle poll does nothing
    tx_sum = 0u;
    write32(STATUS_ADDR, 0xc0010008u);
    // The encoder is idle after reset, and every START ends with SCON = 0, so
    // the boot path does not touch H264 (images without FX1_H264_REAL return
    // bus errors there).
    uart_set_divisor(FX1_UART_DIVISOR);
    uart_puts("\r\nLOG FX1 H264 UART app v");
    uart_dec(APP_VERSION);
    uart_puts(APP_FLAGS ? (ddr_ready() ? " (DDR, calibrated)" : " (DDR, NOT calibrated)") : " (SYSRAM)");
    log_field(" CMB=", CMB_BASE);
    log_field(" max=", MAX_WIDTH << 16 | MAX_HEIGHT);
#ifdef NET_RTP_CAM
    uart_puts(" platform=camera_bringup (UART app, EXIT returns)");
#endif
    uart_puts(" ready\r\n");
#ifdef FX1_APP_AUTOSTREAM
    autostream();
#endif
#ifdef NET_RTP_CAM
    app_exit_requested = 0u;
    while (!app_exit_requested) serve_one();
    return 0;
#else
    for (;;) {
        serve_one();
    }
#endif
}
