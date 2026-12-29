/**
 * @file    cam_log.c
 * @brief   Camera examples: console ring filled by every task, drained by the console task (see cam_log.h).
 */
#include "cam_log.h"
#include "fx1_fw.h"
#include "FreeRTOS.h"
#include "task.h"

#define CAM_LOG_RING_BYTES 8192U /* power of two */
/* 16550 UART0 (fx1/fx1_platform_fpga.h, 32-bit register stride): with its FIFOs on, LSR.THRE means "transmit
 * FIFO empty", so one drain call may write a whole FIFO (16 bytes, about 1.4 ms of line time) instead of one. */
#define CAM_LOG_UART_THR (FX1_UART_BASE + FX1_UART_16550_THR_OFF)
#define CAM_LOG_UART_FCR (FX1_UART_BASE + 0x08U) /* write: FIFO control; read: IIR */
#define CAM_LOG_UART_LSR (FX1_UART_BASE + FX1_UART_16550_LSR_OFF)
#define CAM_LOG_IIR_FIFOS 0xC0U
#define CAM_LOG_FCR_ENABLE 0x01U
#define CAM_LOG_FIFO_BYTES 16U

static char ring[CAM_LOG_RING_BYTES];
static volatile uint32_t head; /* next byte written */
static volatile uint32_t tail; /* next byte sent */
static uint32_t dropped;
static uint32_t burst = 1U;   /* bytes one empty transmitter takes */
static uint32_t fifo_enabled; /* cam_log_open() turned the FIFOs on: cam_log_close() turns them off */
static uint32_t pending_lf;   /* '\n' expanded: LF still to send after CR */

/* Caller holds the critical section. */
static void cam_log_putc(char c) {
    if (head - tail >= CAM_LOG_RING_BYTES) {
        ++dropped;
        return;
    }
    ring[head % CAM_LOG_RING_BYTES] = c;
    ++head;
}

static void cam_log_text(const char *text) {
    while (*text != '\0') {
        cam_log_putc(*text++);
    }
}

static void cam_log_dec(uint32_t value) {
    char digits[10];
    uint32_t count = 0U;
    do {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value != 0U);
    while (count != 0U) {
        cam_log_putc(digits[--count]);
    }
}

void cam_log_puts(const char *text) {
    taskENTER_CRITICAL();
    cam_log_text(text);
    taskEXIT_CRITICAL();
}

void cam_log_putdec(uint32_t value) {
    taskENTER_CRITICAL();
    cam_log_dec(value);
    taskEXIT_CRITICAL();
}

void cam_log_field(const char *name, uint32_t value) {
    taskENTER_CRITICAL();
    cam_log_putc(' ');
    cam_log_text(name);
    cam_log_putc('=');
    cam_log_dec(value);
    taskEXIT_CRITICAL();
}

void cam_log_line(const char *prefix, const char *text) {
    taskENTER_CRITICAL();
    cam_log_putc('[');
    cam_log_text(prefix);
    cam_log_text("] ");
    cam_log_text(text);
    cam_log_putc('\n');
    taskEXIT_CRITICAL();
}

void cam_log_value(const char *prefix, const char *text, uint32_t value) {
    taskENTER_CRITICAL();
    cam_log_putc('[');
    cam_log_text(prefix);
    cam_log_text("] ");
    cam_log_text(text);
    cam_log_putc('=');
    cam_log_dec(value);
    cam_log_putc('\n');
    taskEXIT_CRITICAL();
}

void cam_log_open(void) {
    if ((fx1_read32(CAM_LOG_UART_FCR) & CAM_LOG_IIR_FIFOS) != CAM_LOG_IIR_FIFOS) {
        /* The resident firmware runs the UART without FIFOs: turn them on (no reset: nothing is lost). */
        while ((fx1_read32(CAM_LOG_UART_LSR) & FX1_UART_16550_LSR_TEMT) == 0U) {
        }
        fx1_write32(CAM_LOG_UART_FCR, CAM_LOG_FCR_ENABLE);
        fifo_enabled = 1U;
    }
    burst = (fx1_read32(CAM_LOG_UART_FCR) & CAM_LOG_IIR_FIFOS) == CAM_LOG_IIR_FIFOS ? CAM_LOG_FIFO_BYTES : 1U;
}

void cam_log_close(void) {
    cam_log_flush();
    while ((fx1_read32(CAM_LOG_UART_LSR) & FX1_UART_16550_LSR_TEMT) == 0U) {
    }
    if (fifo_enabled != 0U) {
        fx1_write32(CAM_LOG_UART_FCR, 0U); /* as the resident firmware left it */
        fifo_enabled = 0U;
    }
    burst = 1U;
}

int cam_log_drain(void) {
    if ((fx1_read32(CAM_LOG_UART_LSR) & FX1_UART_16550_LSR_THRE) == 0U) {
        return tail != head || pending_lf != 0U;
    }
    for (uint32_t room = burst; room != 0U; --room) {
        if (pending_lf != 0U) {
            pending_lf = 0U;
            fx1_write32(CAM_LOG_UART_THR, (uint32_t)'\n');
            continue;
        }
        if (tail == head) {
            break;
        }
        const char c = ring[tail % CAM_LOG_RING_BYTES];
        ++tail;
        if (c == '\n') {
            pending_lf = 1U;
            fx1_write32(CAM_LOG_UART_THR, (uint32_t)'\r');
        } else {
            fx1_write32(CAM_LOG_UART_THR, (uint32_t)(uint8_t)c);
        }
    }
    return tail != head || pending_lf != 0U;
}

void cam_log_flush(void) {
    while (cam_log_drain()) {
    }
}

uint32_t cam_log_room(void) {
    return CAM_LOG_RING_BYTES - (head - tail);
}

uint32_t cam_log_dropped(void) {
    return dropped;
}
