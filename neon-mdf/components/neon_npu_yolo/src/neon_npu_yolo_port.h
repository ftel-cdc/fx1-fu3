/**
 * @file    neon_npu_yolo_port.h
 * @brief   What the VP1902 NPU runtime expects from its platform, on FreeRTOS (neon_npu_yolo_port.c). The runtime's
 *          sources see neon_npu_wait_start(), neon_npu_wait_more(), neon_npu_dfc_arm() and neon_npu_dfc_wait()
 *          through hal/CpuDirectMmio.h (NEON_NPU_RTOS_WAIT).
 */
#ifndef __NEON_NPU_YOLO_PORT_H__
#define __NEON_NPU_YOLO_PORT_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Text output of the runtime (uart_puts() and friends), NULL: none. */
void neon_npu_port_set_log(void (*log)(const char *text));
/** @brief Take the NEO control interrupt (source 0: DFC jobs are polled). @return 1 when registered. */
int neon_npu_port_irq_open(uint32_t source, uint32_t priority);
void neon_npu_port_irq_close(void);
/** Waits since the last neon_npu_port_take_waits(). */
typedef struct {
    uint32_t waits;  /**< longer than the first burst of register reads */
    uint32_t sleeps; /**< ticks slept in them */
    uint32_t dfc;    /**< DFC jobs waited for by interrupt */
} neon_npu_port_waits_t;

/** @brief How long a wait asks the NPU without sleeping, in microseconds (neon_npu_yolo_set_spin()). */
void neon_npu_port_set_spin(uint32_t spin_us);
/** @brief Read and clear the counters. */
void neon_npu_port_take_waits(neon_npu_port_waits_t *counts);
/** @brief A wait on the NPU goes on: sleep one tick. */
void neon_npu_poll_wait(void);
/** @brief A wait of the graph begins; between two reads, neon_npu_wait_more() polls on or sleeps a tick. */
void neon_npu_wait_start(void);
/** @return 0 when the wait has lasted PORT_WAIT_LIMIT_MS: the NPU does not answer. */
int neon_npu_wait_more(void);
/** @brief Before a DFC start: value for the NEO interrupt enable register. */
uint32_t neon_npu_dfc_arm(void);
/** @brief After a DFC start: sleep until its interrupt (returns at once without one; the caller polls anyway). */
void neon_npu_dfc_wait(void);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_NPU_YOLO_PORT_H__ */
