/**
 * @file    neon_npu_yolo_port.h
 * @brief   What the VP1902 NPU runtime expects from its platform, on FreeRTOS (neon_npu_yolo_port.c). The runtime's
 *          sources see neon_npu_poll_wait(), neon_npu_dfc_arm() and neon_npu_dfc_wait() through
 *          hal/CpuDirectMmio.h (NEON_NPU_RTOS_WAIT).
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
/** @brief A wait on the NPU goes on: sleep one tick. */
void neon_npu_poll_wait(void);
/** @brief Before a DFC start: value for the NEO interrupt enable register. */
uint32_t neon_npu_dfc_arm(void);
/** @brief After a DFC start: sleep until its interrupt (returns at once without one; the caller polls anyway). */
void neon_npu_dfc_wait(void);

#ifdef __cplusplus
}
#endif
#endif /* __NEON_NPU_YOLO_PORT_H__ */
