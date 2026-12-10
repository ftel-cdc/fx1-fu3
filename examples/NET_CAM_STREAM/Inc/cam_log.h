/**
 * @file    cam_log.h
 * @brief   Camera examples (NET_CAM_STREAM, NET_CAM_H264): console output that never waits for the UART.
 * @details A 115200 Bd console takes about 87 us per character: printing a status line of several hundred
 *          characters each second held the streaming loop for about 6 % of its time. Text goes into a ring
 *          instead and cam_log_drain(), called from the service loop, moves it out while the transmitter
 *          takes bytes. When the ring is full, characters are dropped and counted.
 */
#ifndef __CAM_LOG_H__
#define __CAM_LOG_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Queue a string ('\n' goes out as CR LF). */
void cam_log_puts(const char *text);
/** @brief Queue a decimal number. */
void cam_log_putdec(uint32_t value);
/** @brief Queue " name=value". */
void cam_log_field(const char *name, uint32_t value);
/** @brief Move queued characters to the UART while it takes them; never waits. Call often. */
void cam_log_drain(void);
/** @brief Move every queued character out, waiting for the UART (before the application ends). */
void cam_log_flush(void);
/** @brief Characters dropped because the ring was full. */
uint32_t cam_log_dropped(void);

#ifdef __cplusplus
}
#endif
#endif /* __CAM_LOG_H__ */
