#ifndef RTP_RAW_UART_H
#define RTP_RAW_UART_H
// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: UART0 text output and key input (polled). The resident
// firmware has already set the baud rate; this module does not change it.
// ---------------------------------------------------------------------------

#include <stdint.h>

void uart_putc(char c);
void uart_puts(const char *s);
void uart_dec(uint32_t v);
void uart_hex(uint32_t v);                 /* 0x%08x */
void uart_kv(const char *key, uint32_t v); /* " key=v" */
void uart_kx(const char *key, uint32_t v); /* " key=0x%08x" */
int uart_getc_nb(void);                    /* received byte or -1 */

#endif
