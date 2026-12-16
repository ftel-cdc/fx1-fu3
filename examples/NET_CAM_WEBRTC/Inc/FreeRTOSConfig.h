/**
 * @file    FreeRTOSConfig.h
 * @brief   NET_CAM_WEBRTC FreeRTOS configuration: the camera examples' one (examples/NET_CAM_STREAM/Inc) with the
 *          heap of NET_WEBRTC_WHIP.
 * @details FX1 FPGA camera Profile 1: FU3 timer tick at 1 kHz on MTIP, FU3 PLIC on MEIP (MAC, encoder, ISP, AES-GCM),
 *          interrupts on the main stack (DSRAM, __freertos_irq_stack_top). Run-time statistics count
 *          fx1_mtime() / 128 (1.28 us, wraps after 91 minutes): the status line reports the CPU share of each
 *          task. Heap 512 KiB (SYSRAM .bss): camera owner and tasks (about 55 KiB), libpeer PeerConnection (about
 *          64 KiB), mbedTLS DTLS handshake (about 30 KiB at the peak), WebRTC session task stack (16 KiB).
 */
#ifndef FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H

#include "fx1/fx1_memory_map.h"

#if !FX1_HAS_TICK_TIMER
#error "NET_CAM_WEBRTC needs the FU3 timer tick (FX1 FPGA camera Profile 1)"
#endif
#define configMTIME_BASE_ADDRESS 0
#define configMTIMECMP_BASE_ADDRESS 0
#define configCPU_CLOCK_HZ ((unsigned long)FX1_TICK_TIMER_HZ)
#define configTICK_RATE_HZ ((TickType_t)1000)
#define configUSE_PREEMPTION 1
#define configUSE_TIME_SLICING 1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION 0
#define configENABLE_FPU 0
#define configUSE_IDLE_HOOK 1
#define configUSE_TICK_HOOK 0
#define configMAX_PRIORITIES 6
#define configMINIMAL_STACK_SIZE ((unsigned short)256)
#define configTOTAL_HEAP_SIZE ((size_t)(512 * 1024))
#define configMAX_TASK_NAME_LEN 16
#define configUSE_16_BIT_TICKS 0
#define configIDLE_SHOULD_YIELD 1
#define configUSE_MUTEXES 1
#define configUSE_RECURSIVE_MUTEXES 1
#define configUSE_COUNTING_SEMAPHORES 1
#define configUSE_TASK_NOTIFICATIONS 1
#define configQUEUE_REGISTRY_SIZE 0
#define configCHECK_FOR_STACK_OVERFLOW 2
#define configUSE_MALLOC_FAILED_HOOK 1
#define configSUPPORT_STATIC_ALLOCATION 0
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#define configUSE_TIMERS 0
#define configUSE_CO_ROUTINES 0
#define configUSE_TRACE_FACILITY 0
#define configGENERATE_RUN_TIME_STATS 1
#define configUSE_STATS_FORMATTING_FUNCTIONS 0
#define configUSE_POSIX_ERRNO 1
#define INCLUDE_vTaskDelay 1
#define INCLUDE_xTaskDelayUntil 1
#define INCLUDE_vTaskSuspend 1
#define INCLUDE_vTaskDelete 1
#define INCLUDE_vTaskPrioritySet 1
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_uxTaskGetStackHighWaterMark 1
#define INCLUDE_xTaskGetHandle 1
#define INCLUDE_xTaskGetIdleTaskHandle 1
#define configENABLE_BACKWARD_COMPATIBILITY 0

#ifndef __ASSEMBLER__
#include <stdint.h>
uint64_t fx1_mtime(void);
#define portCONFIGURE_TIMER_FOR_RUN_TIME_STATS()
#define portGET_RUN_TIME_COUNTER_VALUE() ((uint32_t)(fx1_mtime() >> 7))
void NEON_FX1_RTOS_Assert(const char *file, int line) __attribute__((noreturn));
#define configASSERT(x)                                                                                                \
    do {                                                                                                               \
        if (!(x))                                                                                                      \
            NEON_FX1_RTOS_Assert(__FILE__, __LINE__);                                                                  \
    } while (0)
#endif

#endif
