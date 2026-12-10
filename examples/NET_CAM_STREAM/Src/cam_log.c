/**
 * @file    cam_log.c
 * @brief   Camera examples: console ring drained without waiting (see cam_log.h).
 */
#include "cam_log.h"
#include "fx1_fw.h"

#define CAM_LOG_RING_BYTES 4096U /* power of two */

static char ring[CAM_LOG_RING_BYTES];
static uint32_t head; /* next byte written */
static uint32_t tail; /* next byte sent */
static uint32_t dropped;

static void cam_log_putc(char c) {
    if (head - tail >= CAM_LOG_RING_BYTES) {
        ++dropped;
        return;
    }
    ring[head % CAM_LOG_RING_BYTES] = c;
    ++head;
}

void cam_log_puts(const char *text) {
    while (*text != '\0') {
        cam_log_putc(*text++);
    }
}

void cam_log_putdec(uint32_t value) {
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

void cam_log_field(const char *name, uint32_t value) {
    cam_log_putc(' ');
    cam_log_puts(name);
    cam_log_putc('=');
    cam_log_putdec(value);
}

void cam_log_drain(void) {
    while (tail != head && fx1_tx_ready()) {
        fx1_putc(ring[tail % CAM_LOG_RING_BYTES]); /* '\n': CR now, LF after one character time */
        ++tail;
    }
}

void cam_log_flush(void) {
    while (tail != head) {
        fx1_putc(ring[tail % CAM_LOG_RING_BYTES]);
        ++tail;
    }
}

uint32_t cam_log_dropped(void) {
    return dropped;
}
