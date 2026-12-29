/**
 * @file    cam_log.h
 * @brief   Camera examples (NET_CAM_STREAM, NET_CAM_H264): console output that never waits for the UART.
 * @details A 115200 Bd console takes about 87 us per character and the UART of the FPGA image has no interrupt:
 *          a task printing directly would spin for tens of milliseconds per status line. Every task queues its
 *          text in a ring instead (short critical sections, one per call); the console task moves it out with
 *          cam_log_drain() while the transmitter takes bytes (a whole 16-byte FIFO at a time once cam_log_open()
 *          turned the FIFOs on) and sleeps a tick otherwise. When the ring is full, characters are dropped and
 *          counted.
 */
#ifndef __CAM_LOG_H__
#define __CAM_LOG_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Turn the UART FIFOs on if the resident firmware left them off (drain bursts of 16 bytes). */
void cam_log_open(void);
/** @brief Flush, wait for the transmitter, restore the FIFO setting of the resident firmware. */
void cam_log_close(void);
/** @brief Queue a string ('\n' goes out as CR LF). Any task. */
void cam_log_puts(const char *text);
/** @brief Queue a decimal number. Any task. */
void cam_log_putdec(uint32_t value);
/** @brief Queue " name=value". Any task. */
void cam_log_field(const char *name, uint32_t value);
/** @brief Queue "[prefix] text\n". Any task. */
void cam_log_line(const char *prefix, const char *text);
/** @brief Queue "[prefix] text=value\n". Any task. */
void cam_log_value(const char *prefix, const char *text, uint32_t value);
/**
 * @brief Move queued characters to the UART while it takes them; never waits.
 * @return 1 when characters are still queued.
 * @note The console task only.
 */
int cam_log_drain(void);
/** @brief Move every queued character out, waiting for the UART (before the application ends). */
void cam_log_flush(void);
/** @brief Characters the ring takes now: a task with much to print waits for enough of them. */
uint32_t cam_log_room(void);
/** @brief Characters dropped because the ring was full. */
uint32_t cam_log_dropped(void);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_LOG_H__ */
