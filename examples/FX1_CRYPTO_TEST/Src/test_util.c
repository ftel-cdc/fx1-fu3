/**
 * @file    test_util.c
 * @brief   FX1_CRYPTO_TEST helpers: console, check counters, cycle timing, deterministic data, mbedTLS heap.
 */
#include <stddef.h>
#include <string.h>

#include "crypto_test.h"
#include "fx1_fw.h"

#define CT_CPU_HZ 100000000UL /* mcycle: 100 MHz system clock */

static uint32_t ct_check_count;
static uint32_t ct_failure_count;
static uint32_t ct_state = 0x2545F491UL;

void ct_log(const char *text) {
    fx1_puts("[CRYPTO] ");
    fx1_puts(text);
    fx1_puts("\r\n");
}

void ct_log_value(const char *text, uint32_t value) {
    fx1_puts("[CRYPTO] ");
    fx1_puts(text);
    fx1_putc(' ');
    fx1_putdec(value);
    fx1_puts("\r\n");
}

void ct_log_hex(const char *label, const uint8_t *data, uint32_t size_bytes) {
    static const char digits[] = "0123456789abcdef";
    fx1_puts("[CRYPTO] ");
    fx1_puts(label);
    fx1_puts(": ");
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        fx1_putc(digits[data[i] >> 4U]);
        fx1_putc(digits[data[i] & 0xFU]);
    }
    fx1_puts("\r\n");
}

int ct_check(int ok, const char *name, uint32_t detail) {
    ++ct_check_count;
    if (ok) {
        fx1_puts("[CRYPTO] PASS ");
        fx1_puts(name);
        fx1_puts("\r\n");
        return 1;
    }
    ++ct_failure_count;
    fx1_puts("[CRYPTO] FAIL ");
    fx1_puts(name);
    fx1_puts(" (0x");
    fx1_puthex(detail);
    fx1_puts(")\r\n");
    return 0;
}

uint32_t ct_checks(void) {
    return ct_check_count;
}

uint32_t ct_failures(void) {
    return ct_failure_count;
}

uint32_t ct_cycles(void) {
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

/* kbit/s = bytes * 8 * f / cycles / 1000, in 64-bit to avoid overflow. */
static uint32_t ct_kbps(uint32_t size_bytes, uint32_t cycles) {
    if (cycles == 0U) {
        return 0U;
    }
    return (uint32_t)(((uint64_t)size_bytes * 8U * (CT_CPU_HZ / 1000U)) / cycles);
}

void ct_speed(const char *name, uint32_t size_bytes, uint32_t hw_cycles, uint32_t sw_cycles) {
    fx1_puts("[CRYPTO] SPEED ");
    fx1_puts(name);
    fx1_puts(" bytes=");
    fx1_putdec(size_bytes);
    fx1_puts(" hw_cyc=");
    fx1_putdec(hw_cycles);
    fx1_puts(" sw_cyc=");
    fx1_putdec(sw_cycles);
    if (size_bytes != 0U) {
        fx1_puts(" hw_kbps=");
        fx1_putdec(ct_kbps(size_bytes, hw_cycles));
        fx1_puts(" sw_kbps=");
        fx1_putdec(ct_kbps(size_bytes, sw_cycles));
    } else {
        fx1_puts(" hw_us=");
        fx1_putdec(hw_cycles / (CT_CPU_HZ / 1000000UL));
        fx1_puts(" sw_us=");
        fx1_putdec(sw_cycles / (CT_CPU_HZ / 1000000UL));
    }
    /* Ratio with one decimal: sw / hw. */
    if (hw_cycles != 0U) {
        const uint32_t ratio10 = (uint32_t)(((uint64_t)sw_cycles * 10U) / hw_cycles);
        fx1_puts(" x");
        fx1_putdec(ratio10 / 10U);
        fx1_putc('.');
        fx1_putdec(ratio10 % 10U);
    }
    fx1_puts("\r\n");
}

void ct_seed(uint32_t seed) {
    ct_state = seed != 0U ? seed : 0x2545F491UL;
}

uint32_t ct_rand(void) {
    uint32_t x = ct_state;
    x ^= x << 13U;
    x ^= x >> 17U;
    x ^= x << 5U;
    ct_state = x;
    return x;
}

void ct_fill(uint8_t *data, uint32_t size_bytes) {
    for (uint32_t i = 0U; i < size_bytes; ++i) {
        data[i] = (uint8_t)(ct_rand() >> 24U);
    }
}

int ct_mbedtls_rng(void *context, unsigned char *output, size_t size_bytes) {
    (void)context;
    ct_fill(output, (uint32_t)size_bytes);
    return 0;
}

static int ct_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

uint32_t ct_unhex(const char *hex, uint8_t *out, uint32_t max_bytes) {
    uint32_t count = 0U;
    while (hex[0] != '\0' && hex[1] != '\0' && count < max_bytes) {
        const int high = ct_nibble(hex[0]);
        const int low = ct_nibble(hex[1]);
        if (high < 0 || low < 0) {
            break;
        }
        out[count++] = (uint8_t)((high << 4) | low);
        hex += 2;
    }
    return count;
}

int ct_equal(const uint8_t *a, const uint8_t *b, uint32_t size_bytes) {
    return memcmp(a, b, size_bytes) == 0;
}

/* mbedTLS heap: FreeRTOS heap_4 (zeroed like calloc). */
void *crypto_test_calloc(size_t count, size_t size) {
    if (count != 0U && size > (size_t)-1 / count) {
        return NULL;
    }
    const size_t total = count * size;
    void *pointer = pvPortMalloc(total != 0U ? total : 1U);
    if (pointer != NULL) {
        memset(pointer, 0, total);
    }
    return pointer;
}

void crypto_test_free(void *pointer) {
    vPortFree(pointer);
}

/* ---- interrupt wait callbacks of the drivers -------------------------------------------------------------- */
int ct_irq_arm(void *context) {
    ct_irq_t *irq = (ct_irq_t *)context;
    irq->waiter = xTaskGetCurrentTaskHandle();
    (void)ulTaskNotifyTake(pdTRUE, 0); /* drop a stale wake-up */
    return 0;
}

int ct_irq_wait(void *context, uint32_t timeout_us) {
    (void)context;
    TickType_t ticks = pdMS_TO_TICKS((timeout_us + 999U) / 1000U);
    if (ticks == 0U) {
        ticks = 1U;
    }
    return ulTaskNotifyTake(pdTRUE, ticks) != 0U ? 1 : 0;
}

void ct_yield(void *context, uint32_t delay_us) {
    (void)context;
    const TickType_t ticks = pdMS_TO_TICKS(delay_us / 1000U);
    vTaskDelay(ticks != 0U ? ticks : 1U);
}
