/*
 * h264enc_hal_neon_fx1.h - HAL for FX1 under Neon MDF (fx1-fu3: targets FX1,
 * FX1_VP and FX1_FPGA, FreeRTOS or bare metal).
 *
 * Same contract as h264enc_hal_fx1.c (polled, optional interrupt hooks), adapted to the
 * Neon FX1 BSP instead of the FX1 FPGA H.264 firmware environment:
 *   - time base: fx1_mtime() at FX1_MTIME_HZ (CLINT 20 MHz on the VP, mcycle
 *     100 MHz on FX1_FPGA) instead of mcycle at a fixed 100 MHz;
 *   - register window: a parameter. FX1 FPGA H.264 images put the encoder at
 *     0x0830_0000; the VP map only reserves FX1_H264_H265_CSR_BASE
 *     (0x1102_0000) and has no encoder model;
 *   - DMA windows: a list of CPU regions given by the caller (no fixed SYSRAM
 *     or DDR status page, which do not exist on the VP), plus the CPU address
 *     of encoder DMA address 0 (dma_base): 0 when the encoder issues system
 *     addresses (FX1 FPGA images), FX1_DDR_BASE if it uses DDR offsets like the
 *     VP Ethernet DMA does;
 *   - waiting: delay_us() calls an optional yield hook, so a FreeRTOS task can
 *     sleep (vTaskDelay) between register polls instead of spinning. Without a
 *     hook it busy-waits on fx1_mtime().
 *   - barrier: fx1_mb() (fence iorw, iorw). Cache maintenance of the NAL
 *     output before the CPU reads it is the caller's (fx1_dma_complete()).
 *
 * No .data/.bss state: both structs belong to the caller. Not ISR-safe; one
 * task owns the encoder.
 */
#ifndef H264ENC_HAL_NEON_FX1_H
#define H264ENC_HAL_NEON_FX1_H

#include <stdint.h>

#include "h264enc_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define H264ENC_NEON_FX1_MAX_REGIONS 4u

/* Waits about `us` microseconds without spinning (e.g. vTaskDelay of at
 * least one tick). us = 0: between register polls, yield briefly. */
typedef void (*h264enc_neon_fx1_yield_fn)(void *ctx, uint32_t us);

/* Encoder interrupt hooks (h264enc_hal irq_arm / irq_wait contract). */
typedef int (*h264enc_neon_fx1_irq_arm_fn)(void *ctx);
typedef int (*h264enc_neon_fx1_irq_wait_fn)(void *ctx, uint32_t timeout_us);

struct h264enc_hal_neon_fx1_region {
    uint32_t base;      /* CPU address */
    uint32_t bytes;
};

struct h264enc_hal_neon_fx1 {
    uint32_t reg_base;          /* encoder register window (CPU address) */
    uint32_t dma_base;          /* CPU address of encoder DMA address 0 */
    uint32_t tick_mhz;          /* fx1_mtime() ticks per microsecond */
    uint32_t q, r;              /* 2^32 = tick_mhz * q + r (ticks -> us, 32-bit divisions) */
    uint32_t regions;
    struct h264enc_hal_neon_fx1_region region[H264ENC_NEON_FX1_MAX_REGIONS];
    h264enc_neon_fx1_yield_fn yield;
    void *yield_ctx;
    h264enc_neon_fx1_irq_arm_fn irq_arm;
    h264enc_neon_fx1_irq_wait_fn irq_wait;
    void *irq_ctx;
};

/* Fills hal (ops + ctx = nf). reg_base: encoder register window (must be
 * non-zero). dma_base: CPU address of DMA address 0. No DMA region is
 * accepted until h264enc_hal_neon_fx1_add_region(). Returns 0, or -1 on bad
 * arguments (also if FX1_MTIME_HZ is not a multiple of 1 MHz). */
int h264enc_hal_neon_fx1_init(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf, uint32_t reg_base,
                              uint32_t dma_base);

/* Accepts [base, base + bytes) (CPU addresses) for mem_wr/mem_rd/mem_zero.
 * Returns 0, or -1 (full, empty, wraps, or below dma_base). */
int h264enc_hal_neon_fx1_add_region(struct h264enc_hal_neon_fx1 *nf, uint32_t base, uint32_t bytes);

/* Installs the wait hook (NULL: busy-wait). */
void h264enc_hal_neon_fx1_set_yield(struct h264enc_hal_neon_fx1 *nf, h264enc_neon_fx1_yield_fn yield,
                                    void *yield_ctx);

/* Installs the encoder interrupt hooks into hal (both non-NULL), or removes them (both NULL: polled).
 * The caller's PLIC handler reads STAT to lower the level line and wakes irq_wait. Returns 0, or -1 when
 * only one hook is given. */
int h264enc_hal_neon_fx1_set_irq(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf,
                                 h264enc_neon_fx1_irq_arm_fn arm, h264enc_neon_fx1_irq_wait_fn wait, void *irq_ctx);

/* Address conversions for buffers inside the accepted regions. */
static inline uint32_t h264enc_hal_neon_fx1_dma(const struct h264enc_hal_neon_fx1 *nf, uint32_t cpu)
{
    return cpu - nf->dma_base;
}

static inline uint32_t h264enc_hal_neon_fx1_cpu(const struct h264enc_hal_neon_fx1 *nf, uint32_t dma)
{
    return dma + nf->dma_base;
}

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_HAL_NEON_FX1_H */
