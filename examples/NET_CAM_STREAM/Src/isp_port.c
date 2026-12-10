/**
 * @file    isp_port.c
 * @brief   NET_CAM_STREAM / NET_CAM_H264: the console helpers examples/FX1_ISP_FPGA_UART/src/port.h declares (text, hex, log_hex,
 *          uart_put, uart_service), on the BSP console. The rest of that example's port.c (memset/memcpy/strcmp/
 *          memcmp, ISP device claim) comes from the BSP (fx1_libc.c) and neon_isp_claim.c here.
 */
#include "port.h"
#include "fx1_fw.h"

void (*uart_service)(void);

void uart_put(uint8_t c) {
    static unsigned bytes;
    if ((++bytes & 127u) == 0u && uart_service != 0) {
        uart_service();
    }
    fx1_putc((char)c);
}

void text(const char *s) {
    while (*s) {
        uart_put((uint8_t)*s++);
    }
}

void hex(uint32_t v) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 28; i >= 0; i -= 4) {
        uart_put((uint8_t)digits[(v >> i) & 15u]);
    }
}

void log_hex(const char *s, uint32_t v) {
    text(s);
    text("=0x");
    hex(v);
    text("\r\n");
}
