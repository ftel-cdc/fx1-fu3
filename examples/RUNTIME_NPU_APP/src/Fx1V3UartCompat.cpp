#include "uart.h"
#include "fx1_fw.h"
#include "RuntimeInputProvider.h"

namespace {
uint32_t g_uart_char_count;

void emit(char value)
{
    fx1_putc(value);
    const uint32_t count = __atomic_add_fetch(&g_uart_char_count, 1u, __ATOMIC_RELAXED);
    if ((count & 127u) == 0u) runtime_input_service_poll();
}

void emitText(const char *text)
{
    if (!text) return;
    while (*text) emit(*text++);
}

void emitDec(uint32_t value)
{
    char digits[10];
    unsigned count = 0u;
    do {
        digits[count++] = static_cast<char>('0' + value % 10u);
        value /= 10u;
    } while (value != 0u);
    while (count != 0u) emit(digits[--count]);
}

void emitHex(uint32_t value)
{
    static constexpr char kHex[] = "0123456789abcdef";
    emit('0');
    emit('x');
    for (int shift = 28; shift >= 0; shift -= 4)
        emit(kHex[(value >> shift) & 0xFu]);
}
}

extern "C" void uart_init(void) {}
extern "C" void uart_putc(char value) { emit(value); }
extern "C" void uart_puts(const char *text) { emitText(text); }
extern "C" void uart_puts2(const char *prefix, const char *text)
{
    emitText(prefix);
    emitText(text);
}
extern "C" void uart_put_u32(const char *prefix, uint32_t value, const char *suffix)
{
    emitText(prefix);
    emitDec(value);
    emitText(suffix);
}
extern "C" void uart_put_i32(const char *prefix, int32_t value, const char *suffix)
{
    emitText(prefix);
    if (value < 0) {
        emit('-');
        emitDec(static_cast<uint32_t>(-(static_cast<int64_t>(value))));
    } else {
        emitDec(static_cast<uint32_t>(value));
    }
    emitText(suffix);
}
extern "C" void uart_put_hex(const char *prefix, uint32_t value, const char *suffix)
{
    emitText(prefix);
    emitHex(value);
    emitText(suffix);
}
