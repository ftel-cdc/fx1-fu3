#ifndef FX1_VP1902_RUNTIME_UART_H
#define FX1_VP1902_RUNTIME_UART_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
extern void (*fx1_vp1902_uart_service)(void);
uint32_t fx1_cycles(void);
void fx1_vp1902_uart_putc(char value);
int fx1_vp1902_uart_getc(uint8_t *value);
void uart_raw_putc(uint8_t value);
void uart_raw_write(const void *data, uint32_t bytes);
int uart_raw_getc(uint8_t *value, uint32_t timeout_cycles);
int uart_raw_read(void *data, uint32_t bytes, uint32_t timeout_cycles);
void uart_set_divisor(uint32_t divisor);
uint32_t uart_get_divisor(void);
void uart_puts(const char *text);
void uart_put_hex(uint32_t value);
void uart_put_u32(const char *prefix, uint32_t value, const char *suffix);
void uart_tx_set_async(int enable);
void uart_tx_drain(void);
void uart_tx_flush(void);
uint32_t uart_log_take(uint8_t *dst, uint32_t capacity);
uint32_t fx1_vp1902_crc32_update(uint32_t crc, const void *data, uint32_t bytes);
void fx1_vp1902_pass(void);
void fx1_vp1902_fail(uint32_t code);
#ifdef __cplusplus
}
#endif
#endif
