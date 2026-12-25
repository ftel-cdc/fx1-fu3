#pragma once
/* NpuMmio.h — the only place firmware code touches HasNpuTop registers.
 * Default (VP_FX1_V2.0, RTL mode of VP_FX1_C910): volatile 32-bit accesses at CDC_NPU0_BASE.
 * With NEON_NPU_MMIO_EXTERN (QEMU mode of VP_FX1_C910) the three functions are provided by the
 * device (cosim/client/NpuBridgeClient.cpp), which forwards them to the NPU co-simulation server.
 * C and C++; header-only. */
#include <stdint.h>
#include "fx1_vp1902_memory_map.h"
#ifndef CDC_NPU0_BASE
#include "soc/soc_memory_map.h"
#endif
#ifdef __cplusplus
extern "C" {
#endif
#ifdef NEON_NPU_MMIO_EXTERN
void     fx1_npu_mmio_write32(uint32_t offset, uint32_t value);
uint32_t fx1_npu_mmio_read32(uint32_t offset);
void     fx1_npu_mmio_fence(void);
#elif defined(NEON_FX1_FPGA)
/* VP1902: the NPU windows are not in CVA6's non-idempotent PMA ranges, so every access is fenced (HW §5.5). */
/* Writes one 32-bit NPU register at CDC_NPU0_BASE + offset and orders it before every later access. */
static inline void fx1_npu_mmio_write32(uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)(CDC_NPU0_BASE + offset) = value;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}
/* Reads one 32-bit NPU register after all earlier accesses completed. */
static inline uint32_t fx1_npu_mmio_read32(uint32_t offset) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    const uint32_t v = *(volatile uint32_t *)(uintptr_t)(CDC_NPU0_BASE + offset);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    return v;
}
/* Orders all earlier CPU memory accesses (BRAM writes) before the next NPU register write. */
static inline void fx1_npu_mmio_fence(void) { __asm__ volatile("fence iorw, iorw" ::: "memory"); }
#else
/* Writes one 32-bit NPU register at CDC_NPU0_BASE + offset. */
static inline void fx1_npu_mmio_write32(uint32_t offset, uint32_t value) {
    *(volatile uint32_t *)(uintptr_t)(CDC_NPU0_BASE + offset) = value;
}
/* Reads one 32-bit NPU register at CDC_NPU0_BASE + offset. */
static inline uint32_t fx1_npu_mmio_read32(uint32_t offset) {
    return *(volatile uint32_t *)(uintptr_t)(CDC_NPU0_BASE + offset);
}
/* Orders all earlier memory writes before the next register write (job start). */
static inline void fx1_npu_mmio_fence(void) { __asm__ volatile("fence" ::: "memory"); }
#endif
/* Device hook around every NPU job (D8). Default: nothing. VP_FX1_C910 RTL defines
 * NEON_NPU_CACHE_HOOKS and provides them in runtime/C910Cache.h. */
#ifdef NEON_NPU_CACHE_HOOKS
void fx1_npu_cache_before_job(void);   /* clean (write back) CPU-written data the NPU will read */
void fx1_npu_cache_after_job(void);    /* invalidate lines the NPU may have written            */
#else
static inline void fx1_npu_cache_before_job(void) {}
static inline void fx1_npu_cache_after_job(void) {}
#endif
/* Converts a pointer to the 32-bit NPU address; with NEON_NPU_ADDR_CHECK traps if it is >= 4 GB (D7). */
static inline uint32_t fx1_npu_addr32(const void *p) {
#ifdef NEON_NPU_ADDR_CHECK
    if ((uintptr_t)p >> 32) __builtin_trap();
#endif
    return (uint32_t)(uintptr_t)p;
}
#ifdef __cplusplus
}
#endif
