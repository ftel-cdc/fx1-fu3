// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: UART0 (fw/npu/uart_console.h register layout)
// ---------------------------------------------------------------------------
#include "uart.h"
#include "board.h"
#include "fx1_eth.h"

#define UART_RBR 0x00u
#define UART_THR 0x00u
#define UART_LSR 0x14u
#define LSR_DR   0x01u
#define LSR_THRE 0x20u

void uart_putc(char c)
{
    while (!(rd32(UART0_BASE + UART_LSR) & LSR_THRE)) {}
    wr32(UART0_BASE + UART_THR, (uint8_t)c);
}

void fx1_eth_putc(char c) { uart_putc(c); }

void uart_puts(const char *s)
{
    while (*s) uart_putc(*s++);
}

void uart_dec(uint32_t v)
{
    char b[10];
    int n = 0;
    do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) uart_putc(b[--n]);
}

void uart_hex(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    uart_puts("0x");
    for (int s = 28; s >= 0; s -= 4) uart_putc(hex[(v >> s) & 15u]);
}

void uart_kv(const char *key, uint32_t v)
{
    uart_putc(' ');
    uart_puts(key);
    uart_putc('=');
    uart_dec(v);
}

void uart_kx(const char *key, uint32_t v)
{
    uart_putc(' ');
    uart_puts(key);
    uart_putc('=');
    uart_hex(v);
}

int uart_getc_nb(void)
{
    if (!(rd32(UART0_BASE + UART_LSR) & LSR_DR)) return -1;
    return (int)(rd32(UART0_BASE + UART_RBR) & 0xffu);
}
