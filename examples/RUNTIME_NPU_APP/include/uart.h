#ifndef RUNTIME_NPU_APP_UART_COMPAT_H
#define RUNTIME_NPU_APP_UART_COMPAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
void uart_init(void);
void uart_putc(char value);
void uart_puts(const char *text);
void uart_puts2(const char *prefix, const char *text);
void uart_put_u32(const char *prefix, uint32_t value, const char *suffix);
void uart_put_i32(const char *prefix, int32_t value, const char *suffix);
void uart_put_hex(const char *prefix, uint32_t value, const char *suffix);
#ifdef __cplusplus
}
#endif

#endif
