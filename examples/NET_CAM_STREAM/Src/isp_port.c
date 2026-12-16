/**
 * @file    isp_port.c
 * @brief   NET_CAM_STREAM / NET_CAM_H264: the console helpers examples/FX1_ISP_FPGA_UART/src/port.h declares
 *          (text, dec, hex, log_hex, uart_put, uart_service), on the BSP console. Called with cam_isp.c's owner lock
 *          held (cam_dump, the 3A worker), so uart_service may poll the ISP. The rest of that example's port.c
 *          (memset/memcpy/strcmp/memcmp, ISP device claim) comes from the BSP (fx1_libc.c) and neon_isp_claim.c.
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

void dec(uint32_t v) {
    char digits[10];
    unsigned count = 0u;
    do {
        digits[count++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v != 0u);
    while (count != 0u) {
        uart_put((uint8_t)digits[--count]);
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
