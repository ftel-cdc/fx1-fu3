#ifndef NET_RTP_UART_H
#define NET_RTP_UART_H
// ---------------------------------------------------------------------------
// NET_RTP: UART0 driver
// Every byte sent is added to tx_sum (packet checksums, proto.c).
// ---------------------------------------------------------------------------

#include <stdint.h>

extern uint32_t tx_sum;
void uart_putc(uint8_t value);
void uart_puts(const char *text);
void uart_hex(uint32_t value);
void uart_dec(uint32_t value);
void log_field(const char *name, uint32_t value);
void uart_u32(uint32_t value);
void uart_u16(uint32_t value);
void uart_drain(void);
void uart_set_divisor(uint32_t divisor);
int uart_getc_timeout(uint32_t timeout);
int uart_rx_ready(void);

#endif
