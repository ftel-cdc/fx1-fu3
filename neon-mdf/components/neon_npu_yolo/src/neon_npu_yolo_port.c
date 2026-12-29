/**
 * @file    neon_npu_yolo_port.c
 * @brief   Platform functions of the VP1902 NPU runtime on FreeRTOS (see neon_npu_yolo_port.h): the runtime's uart.h
 *          text output and cycle counter, CRC32, waiting.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_npu_yolo_port.h"
#include "fx1_vp1902_memory_map.h"
#include "neon_freertos_fx1.h"
#include "uart.h"
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include <stddef.h>
#include <string.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define PORT_DFC_IEN_ADDR (FX1_VP1902_DFC_BASE + 0x08U)
#define PORT_DFC_WAIT_MS 200U /* far above one DFC job; then the interrupt counts as missing */
#define PORT_WAIT_LIMIT_MS 5000U
#define PORT_HEX_DIGITS 8U
#define PORT_CRC_YIELD_BYTES 0x00040000U

/*==================================================================================================
*                                        LOCAL VARIABLES
==================================================================================================*/
static void (*port_log)(const char *text);
static SemaphoreHandle_t dfc_done;
static uint32_t irq_source;
static uint32_t irq_works; /* 0 after a missed interrupt: DFC jobs are polled from then on */
static uint32_t spin_cycles;
static uint32_t wait_from;
static neon_npu_port_waits_t wait_counts;
static uint32_t crc_table[4][256];

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static BaseType_t port_npu_irq(void *user);
static void port_crc_init(void);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
void neon_npu_port_set_log(void (*log)(const char *text)) {
    port_log = log;
}

int neon_npu_port_irq_open(uint32_t source, uint32_t priority) {
    if (source == 0U) {
        return 0;
    }
    if (dfc_done == NULL) {
        dfc_done = xSemaphoreCreateBinary();
        if (dfc_done == NULL) {
            return 0;
        }
    }
    *(volatile uint32_t *)(uintptr_t)PORT_DFC_IEN_ADDR = 0U;
    if (NEON_FX1_IRQ_Register(source, priority, port_npu_irq, NULL) != pdPASS) {
        return 0;
    }
    irq_source = source;
    irq_works = 1U;
    return 1;
}

void neon_npu_port_irq_close(void) {
    if (irq_source != 0U) {
        *(volatile uint32_t *)(uintptr_t)PORT_DFC_IEN_ADDR = 0U;
        (void)NEON_FX1_IRQ_Unregister(irq_source, port_npu_irq, NULL);
        irq_source = 0U;
    }
}

void neon_npu_port_set_spin(uint32_t spin_us) {
    spin_cycles = spin_us * (FX1_MTIME_HZ / 1000000U);
}

void neon_npu_port_take_waits(neon_npu_port_waits_t *counts) {
    *counts = wait_counts;
    memset(&wait_counts, 0, sizeof(wait_counts));
}

void neon_npu_poll_wait(void) {
    vTaskDelay(1U);
}

void neon_npu_wait_start(void) {
    wait_from = fx1_cycles();
    ++wait_counts.waits;
}

/* A graph has hundreds of jobs of a fraction of a millisecond: a tick slept in each of them adds up. Within
 * spin_cycles the task asks on; tasks above its priority run all the same. */
int neon_npu_wait_more(void) {
    const uint32_t waited = fx1_cycles() - wait_from;
    if (waited < spin_cycles) {
        NEON_FX1_IRQ_POLL_POINT();
        return 1;
    }
    if (waited > PORT_WAIT_LIMIT_MS * (FX1_MTIME_HZ / 1000U)) {
        return 0;
    }
    ++wait_counts.sleeps;
    vTaskDelay(1U);
    return 1;
}

uint32_t neon_npu_dfc_arm(void) {
    if (irq_source == 0U || irq_works == 0U) {
        return 0U;
    }
    (void)xSemaphoreTake(dfc_done, 0U); /* a late one of an earlier job */
    return 1U;
}

void neon_npu_dfc_wait(void) {
    ++wait_counts.dfc;
    if (irq_source != 0U && irq_works != 0U &&
        xSemaphoreTake(dfc_done, pdMS_TO_TICKS(PORT_DFC_WAIT_MS)) != pdPASS) {
        irq_works = 0U;
        uart_puts("no NEO interrupt after a DFC job: polling from now on\n");
    }
}

/* ---- the runtime's uart.h ---------------------------------------------------------------------------------- */
uint32_t fx1_cycles(void) {
    uint32_t value;
    __asm__ volatile("csrr %0, mcycle" : "=r"(value));
    return value;
}

void uart_puts(const char *text) {
    if (port_log != NULL && text != NULL) {
        port_log(text);
    }
}

void uart_put_hex(uint32_t value) {
    char text[PORT_HEX_DIGITS + 1U];
    for (uint32_t i = 0U; i < PORT_HEX_DIGITS; ++i) {
        text[i] = "0123456789abcdef"[(value >> (28U - 4U * i)) & 0xFU];
    }
    text[PORT_HEX_DIGITS] = '\0';
    uart_puts(text);
}

void uart_put_u32(const char *prefix, uint32_t value, const char *suffix) {
    char text[11];
    uint32_t at = sizeof(text) - 1U;
    text[at] = '\0';
    do {
        text[--at] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0U);
    uart_puts(prefix);
    uart_puts(&text[at]);
    uart_puts(suffix);
}

/* IEEE CRC32, four table look-ups per word: the package (12 MB) lies in uncached DDR, one word read costs as much as
 * one byte read. Lets the other tasks of its priority run every 256 KiB. */
uint32_t fx1_vp1902_crc32_update(uint32_t crc, const void *data, uint32_t bytes) {
    const uint8_t *byte = (const uint8_t *)data;
    if (crc_table[0][1] == 0U) {
        port_crc_init();
    }
    uint32_t value = ~crc;
    while (bytes != 0U && ((uintptr_t)byte & 3U) != 0U) {
        value = (value >> 8) ^ crc_table[0][(value ^ *byte++) & 0xFFU];
        --bytes;
    }
    const uint32_t *word = (const uint32_t *)(uintptr_t)byte;
    uint32_t since_yield = 0U;
    for (; bytes >= 4U; bytes -= 4U) {
        value ^= *word++;
        value = crc_table[3][value & 0xFFU] ^ crc_table[2][(value >> 8) & 0xFFU] ^ crc_table[1][(value >> 16) & 0xFFU] ^
                crc_table[0][value >> 24];
        since_yield += 4U;
        if (since_yield == PORT_CRC_YIELD_BYTES) {
            since_yield = 0U;
            taskYIELD();
        }
    }
    byte = (const uint8_t *)word;
    while (bytes-- != 0U) {
        value = (value >> 8) ^ crc_table[0][(value ^ *byte++) & 0xFFU];
    }
    return ~value;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
/* The NEO line is a level (interrupt status and enable): the enable goes off here, the runtime clears the status after
 * its last poll and the next DFC start turns the enable on again. */
static BaseType_t port_npu_irq(void *user) {
    (void)user;
    BaseType_t woken = pdFALSE;
    *(volatile uint32_t *)(uintptr_t)PORT_DFC_IEN_ADDR = 0U;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    (void)*(volatile uint32_t *)(uintptr_t)PORT_DFC_IEN_ADDR; /* the line is low before the PLIC completion */
    (void)xSemaphoreGiveFromISR(dfc_done, &woken);
    return woken;
}

static void port_crc_init(void) {
    for (uint32_t i = 0U; i < 256U; ++i) {
        uint32_t value = i;
        for (uint32_t bit = 0U; bit < 8U; ++bit) {
            value = (value >> 1) ^ ((value & 1U) != 0U ? 0xEDB88320U : 0U);
        }
        crc_table[0][i] = value;
    }
    for (uint32_t i = 0U; i < 256U; ++i) {
        for (uint32_t table = 1U; table < 4U; ++table) {
            const uint32_t previous = crc_table[table - 1U][i];
            crc_table[table][i] = (previous >> 8) ^ crc_table[0][previous & 0xFFU];
        }
    }
}
