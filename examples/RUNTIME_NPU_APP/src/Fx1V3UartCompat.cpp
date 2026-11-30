#include "uart.h"
#include "fx1_fw.h"

extern "C" void uart_init(void) {}
extern "C" void uart_putc(char value) { fx1_putc(value); }
extern "C" void uart_puts(const char *text) { fx1_puts(text); }
extern "C" void uart_puts2(const char *prefix, const char *text)
{
    if (prefix) fx1_puts(prefix);
    if (text) fx1_puts(text);
}
extern "C" void uart_put_u32(const char *prefix, uint32_t value, const char *suffix)
{
    if (prefix) fx1_puts(prefix);
    fx1_putdec(value);
    if (suffix) fx1_puts(suffix);
}
extern "C" void uart_put_i32(const char *prefix, int32_t value, const char *suffix)
{
    if (prefix) fx1_puts(prefix);
    if (value < 0) {
        fx1_putc('-');
        fx1_putdec(static_cast<uint32_t>(-(static_cast<int64_t>(value))));
    } else {
        fx1_putdec(static_cast<uint32_t>(value));
    }
    if (suffix) fx1_puts(suffix);
}
