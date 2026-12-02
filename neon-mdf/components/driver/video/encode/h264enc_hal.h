/*
 * h264enc_hal.h - hardware abstraction used by the H.264 encoder driver.
 *
 * The driver core (h264enc.c) never touches hardware directly. A platform
 * fills one struct h264enc_hal with its access functions and passes it to
 * h264enc_init(). Every function receives hal->ctx (the platform's own
 * state, e.g. a register base or file descriptors).
 *
 * Addresses:
 *   - register offsets are relative to the encoder's register window
 *     (H264ENC_REG_*, h264enc_regs.h);
 *   - buffers are addressed by their *encoder DMA address* (32 bits: the
 *     encoder can only reach the low 4 GB). mem_* translate that address to
 *     the CPU view of the buffer.
 *
 * Required: reg_rd, reg_wr, now_us, delay_us, mem_zero.
 * Optional (NULL allowed):
 *   - irq_arm / irq_wait: only needed with h264enc_cfg.use_irq = 1; without
 *     them the driver polls STAT;
 *   - mem_wr / mem_rd: not used by the core; applications use them to load
 *     frames and read the NAL output portably (device-memory safe copies);
 *   - barrier: NULL = no barrier needed (e.g. strongly ordered uncached
 *     accesses). It must order CPU writes to DMA buffers before the
 *     following register write that starts the encoder.
 *
 * Shipped implementations: h264enc_hal_fx1.c (bare-metal FX1 CVA6) and
 * h264enc_hal_linux_uio.c (Linux, /dev/uioN + /dev/mem).
 */
#ifndef H264ENC_HAL_H
#define H264ENC_HAL_H

#include <stdint.h>

struct h264enc_hal {
    void *ctx;  /* platform state, passed to every function below */

    /* 32-bit register access, off = byte offset in the register window. */
    uint32_t (*reg_rd)(void *ctx, uint32_t off);
    void (*reg_wr)(void *ctx, uint32_t off, uint32_t value);

    /* Monotonic time in microseconds (any epoch). */
    uint64_t (*now_us)(void *ctx);
    /* Wait about `us` microseconds. delay_us(ctx, 0) is called between
     * register polls: it may return at once or yield the CPU briefly. */
    void (*delay_us)(void *ctx, uint32_t us);

    /* Interrupts (optional). irq_arm: enable/unmask the encoder interrupt
     * before the activation that should raise it; returns 0 or < 0.
     * irq_wait: wait up to timeout_us; returns 1 = interrupt seen,
     * 0 = timeout, < 0 = error. The driver reads STAT afterwards, which
     * clears the level interrupt in the encoder. */
    int (*irq_arm)(void *ctx);
    int (*irq_wait)(void *ctx, uint32_t timeout_us);

    /* DMA buffer access by encoder DMA address. Return 0, or < 0 if the
     * range is not accessible. mem_wr / mem_rd are optional. */
    int (*mem_wr)(void *ctx, uint32_t dma, const void *src, uint32_t len);
    int (*mem_rd)(void *ctx, uint32_t dma, void *dst, uint32_t len);
    int (*mem_zero)(void *ctx, uint32_t dma, uint32_t len);

    /* Memory barrier (optional): CPU buffer writes before register writes. */
    void (*barrier)(void *ctx);
};

#endif /* H264ENC_HAL_H */
