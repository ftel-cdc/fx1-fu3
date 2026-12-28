#include "fx1_vp1902_memory_map.h"
#include <stddef.h>
#include <stdint.h>

#define UART_REG(off) (*(volatile uint32_t *)(uintptr_t)(FX1_VP1902_UART0_BASE + (off)))
#define UART_RBR_THR  0x00u
#define UART_DLM_IER  0x04u
#define UART_LCR      0x0Cu
#define UART_LSR      0x14u
#define UART_LSR_DR   0x01u
#define UART_LSR_THRE 0x20u
#define UART_LSR_TEMT 0x40u

void (*fx1_vp1902_uart_service)(void) = NULL;
static uint32_t g_uart_tx_bytes = 0u;
static uint32_t g_uart_div = FX1_VP1902_UART_DIV_MONITOR;
static uint8_t  g_uart_tx_ring[512];
static uint16_t g_uart_tx_head = 0u;
static uint16_t g_uart_tx_tail = 0u;
static uint8_t  g_uart_tx_async = 0u;

static inline void fx1_vp1902_fence(void)
{
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

void uart_tx_drain(void)
{
    uint16_t t = g_uart_tx_tail;
    const uint16_t h = g_uart_tx_head;
    if (t == h) return;
    for (unsigned n = 0u; n < 16u && t != h; ++n) {
        if ((UART_REG(UART_LSR) & UART_LSR_THRE) == 0u) break;
        UART_REG(UART_RBR_THR) = g_uart_tx_ring[t];
        t = (uint16_t)((t + 1u) & 511u);
    }
    g_uart_tx_tail = t;
    fx1_vp1902_fence();
}

void uart_tx_flush(void)
{
    uint32_t spins = 0u;
    while (g_uart_tx_tail != g_uart_tx_head) {
        uart_tx_drain();
        if (((++spins) & 4095u) == 0u && fx1_vp1902_uart_service) {
            fx1_vp1902_uart_service();
        }
    }
}

void uart_tx_set_async(int enable)
{
    g_uart_tx_async = enable ? 1u : 0u;
    if (!enable) uart_tx_drain();
}

uint32_t fx1_cycles(void)
{
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

void fx1_vp1902_uart_putc(char value)
{
    if (g_uart_tx_async) {
        const uint16_t next = (uint16_t)((g_uart_tx_head + 1u) & 511u);
        uint32_t spins = 0u;
        while (next == g_uart_tx_tail) {
            uart_tx_drain();
            if (((++spins) & 4095u) == 0u && fx1_vp1902_uart_service) {
                fx1_vp1902_uart_service();
            }
        }
        g_uart_tx_ring[g_uart_tx_head] = (uint8_t)value;
        g_uart_tx_head = next;
        uart_tx_drain();
        return;
    }
    if (g_uart_tx_tail != g_uart_tx_head) uart_tx_flush();
    if (((++g_uart_tx_bytes) & 127u) == 0u && fx1_vp1902_uart_service) {
        fx1_vp1902_uart_service();
    }
    while ((UART_REG(UART_LSR) & UART_LSR_THRE) == 0u) fx1_vp1902_fence();
    UART_REG(UART_RBR_THR) = (uint8_t)value;
    fx1_vp1902_fence();
}

int fx1_vp1902_uart_getc(uint8_t *value)
{
    if (!value) return -1;
    fx1_vp1902_fence();
    if ((UART_REG(UART_LSR) & UART_LSR_DR) == 0u) return 0;
    *value = (uint8_t)UART_REG(UART_RBR_THR);
    fx1_vp1902_fence();
    return 1;
}

void uart_raw_putc(uint8_t value)
{
    if (g_uart_tx_tail != g_uart_tx_head) uart_tx_flush();
    if (((++g_uart_tx_bytes) & 127u) == 0u && fx1_vp1902_uart_service) {
        fx1_vp1902_uart_service();
    }
    while ((UART_REG(UART_LSR) & UART_LSR_THRE) == 0u) fx1_vp1902_fence();
    UART_REG(UART_RBR_THR) = value;
    fx1_vp1902_fence();
}

void uart_raw_write(const void *data, uint32_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    while (bytes--) uart_raw_putc(*p++);
}

void uart_puts(const char *text)
{
    if (!text) return;
    while (*text) fx1_vp1902_uart_putc(*text++);
}

void uart_put_hex(uint32_t value)
{
    static const char hex[] = "0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4) {
        fx1_vp1902_uart_putc(hex[(value >> shift) & 0xFu]);
    }
}

void uart_put_u32(const char *prefix, uint32_t value, const char *suffix)
{
    char digits[10];
    unsigned count = 0;
    if (prefix) uart_puts(prefix);
    do { digits[count++] = (char)('0' + value % 10u); value /= 10u; } while (value);
    while (count) fx1_vp1902_uart_putc(digits[--count]);
    if (suffix) uart_puts(suffix);
}

void uart_set_divisor(uint32_t divisor)
{
    if (divisor == 0u || divisor > 0xFFFFu) return;
    uart_tx_flush();
    while ((UART_REG(UART_LSR) & UART_LSR_TEMT) == 0u) fx1_vp1902_fence();
    UART_REG(UART_LCR) = 0x80u;
    fx1_vp1902_fence();
    UART_REG(UART_RBR_THR) = divisor & 0xFFu;
    fx1_vp1902_fence();
    UART_REG(UART_DLM_IER) = (divisor >> 8) & 0xFFu;
    fx1_vp1902_fence();
    UART_REG(UART_LCR) = 0x03u;
    fx1_vp1902_fence();
    g_uart_div = divisor;
}

uint32_t uart_get_divisor(void)
{
    return g_uart_div;
}

int uart_raw_getc(uint8_t *value, uint32_t timeout_cycles)
{
    const uint32_t start = fx1_cycles();
    do {
        const int result = fx1_vp1902_uart_getc(value);
        if (result != 0) return result < 0 ? -1 : 0;
    } while ((uint32_t)(fx1_cycles() - start) < timeout_cycles);
    return -1;
}

int uart_raw_read(void *data, uint32_t bytes, uint32_t timeout_cycles)
{
    uint8_t *p = (uint8_t *)data;
    for (uint32_t i = 0; i < bytes; ++i)
        if (uart_raw_getc(&p[i], timeout_cycles) != 0) return -1;
    return 0;
}

uint32_t uart_log_take(uint8_t *dst, uint32_t cap) { (void)dst; (void)cap; return 0u; }

uint32_t fx1_vp1902_crc32_update(uint32_t crc, const void *data, uint32_t bytes)
{
    static const uint32_t lut[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = ~crc;
    for (uint32_t i = 0; i < bytes; ++i) {
        c ^= p[i];
        c = (c >> 4) ^ lut[c & 0xFu];
        c = (c >> 4) ^ lut[c & 0xFu];
    }
    return ~c;
}

void fx1_vp1902_pass(void)
{
#ifdef FX1_VP1902_PROFILE_ISRAM_48K
    *(volatile uint32_t *)(uintptr_t)FX1_VP1902_LED_SIGNATURE = 0x600DCAFEu;
    fx1_vp1902_fence();
#endif
}

void fx1_vp1902_fail(uint32_t code)
{
#ifdef FX1_VP1902_PROFILE_ISRAM_48K
    *(volatile uint32_t *)(uintptr_t)FX1_VP1902_LED_SIGNATURE = 0xDEAD0000u | (code & 0xFFFFu);
    fx1_vp1902_fence();
#else
    (void)code;
#endif
}
