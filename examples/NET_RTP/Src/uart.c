// ---------------------------------------------------------------------------
// NET_RTP: UART0 driver
// 16550-style UART0 at 0x440d_0000: polled TX/RX, divisor, text log helpers.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"

uint32_t tx_sum;

void uart_putc(uint8_t value) {
    uint32_t timeout = 1000000u;
    while ((read32(UART_BASE + UART_LSR) & LSR_THRE) == 0u && --timeout != 0u) {}
    write32(UART_BASE + UART_RBR, value);
    tx_sum += value;
}

void uart_puts(const char *text) {
    while (*text != '\0') uart_putc((uint8_t)*text++);
}

void uart_hex(uint32_t value) {
    static const char hex[] = "0123456789ABCDEF";
    for (int shift = 28; shift >= 0; shift -= 4) uart_putc((uint8_t)hex[(value >> shift) & 15u]);
}

void uart_dec(uint32_t value) {
    char digits[10];
    int n = 0;
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (n > 0) uart_putc((uint8_t)digits[--n]);
}

void log_field(const char *name, uint32_t value) {
    uart_puts(name);
    uart_puts("0x");
    uart_hex(value);
}

void uart_u32(uint32_t value) {
    for (uint32_t shift = 0u; shift < 32u; shift += 8u) uart_putc((uint8_t)(value >> shift));
}

void uart_u16(uint32_t value) {
    uart_putc((uint8_t)value);
    uart_putc((uint8_t)(value >> 8));
}

void uart_drain(void) {
    uint32_t timeout = 10000000u;
    while ((read32(UART_BASE + UART_LSR) & LSR_TEMT) == 0u && --timeout != 0u) {}
}

void uart_set_divisor(uint32_t divisor) {
    write32(UART_BASE + UART_LCR, 0x80u);  // DLAB
    write32(UART_BASE + UART_RBR, divisor & 0xffu);
    write32(UART_BASE + UART_IER, (divisor >> 8) & 0xffu);
    write32(UART_BASE + UART_LCR, 3u);     // 8N1
    write32(UART_BASE + UART_FCR, 7u);     // FIFO on, clear RX and TX
    io_fence();
}

// Returns the received byte, or -1 after `timeout` LSR polls.
int uart_getc_timeout(uint32_t timeout) {
    do {
        if ((read32(UART_BASE + UART_LSR) & LSR_DR) != 0u) {
            return (int)(read32(UART_BASE + UART_RBR) & 0xffu);
        }
    } while (--timeout != 0u);
    return -1;
}

int uart_rx_ready(void) { return (read32(UART_BASE + UART_LSR) & LSR_DR) != 0u; }
