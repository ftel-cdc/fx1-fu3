/*
 * h264enc_hal_neon_fx1.c - HAL for FX1 under Neon MDF (see h264enc_hal_neon_fx1.h).
 * Polled, or caller-provided interrupt hooks; fx1_mtime() time base, caller-defined DMA regions.
 */
#include "h264enc_hal_neon_fx1.h"

#include "fx1_fw.h"

#define RD32(a)      (*(volatile uint32_t *)(uintptr_t)(a))
#define WR32(a, v)   (*(volatile uint32_t *)(uintptr_t)(a) = (v))
#define RD8(a)       (*(volatile uint8_t *)(uintptr_t)(a))
#define WR8(a, v)    (*(volatile uint8_t *)(uintptr_t)(a) = (v))

static uint32_t neon_reg_rd(void *ctx, uint32_t off)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    return RD32(nf->reg_base + off);
}

static void neon_reg_wr(void *ctx, uint32_t off, uint32_t value)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    WR32(nf->reg_base + off, value);
}

/* ticks -> us with 32-bit divisions only (as h264enc_hal_fx1.c):
 * t = hi * 2^32 + lo = m * (hi * q) + hi * r + lo. */
static uint64_t neon_now_us(void *ctx)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    const uint64_t t = fx1_mtime();
    const uint32_t hi = (uint32_t)(t >> 32), lo = (uint32_t)t, m = nf->tick_mhz;
    const uint32_t ql = lo / m, rl = lo % m;
    return (uint64_t)hi * nf->q + ql + (hi * nf->r + rl) / m;
}

static void neon_delay_us(void *ctx, uint32_t us)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    if (nf->yield) {
        nf->yield(nf->yield_ctx, us);
        return;
    }
    if (!us) return;
    const uint64_t end = fx1_mtime() + (uint64_t)us * nf->tick_mhz;
    while (fx1_mtime() < end) {
    }
}

static int neon_irq_arm(void *ctx)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    return nf->irq_arm(nf->irq_ctx);
}

static int neon_irq_wait(void *ctx, uint32_t timeout_us)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    return nf->irq_wait(nf->irq_ctx, timeout_us);
}

/* DMA range -> CPU address, or 0 if it is not inside one accepted region. */
static uint32_t neon_cpu_range(const struct h264enc_hal_neon_fx1 *nf, uint32_t dma, uint32_t len)
{
    const uint32_t cpu = dma + nf->dma_base;
    if (cpu < dma && nf->dma_base) return 0;    /* wrapped */
    for (uint32_t i = 0; i < nf->regions; ++i) {
        const struct h264enc_hal_neon_fx1_region *g = &nf->region[i];
        if (cpu >= g->base && len <= g->bytes && cpu - g->base <= g->bytes - len) return cpu;
    }
    return 0;
}

/* Word accesses for the aligned bulk, bytes at the edges (as h264enc_hal_fx1.c). */
static int neon_mem_wr(void *ctx, uint32_t dma, const void *src, uint32_t len)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    const uint8_t *s = (const uint8_t *)src;
    uint32_t a = neon_cpu_range(nf, dma, len);
    if (!a) return -1;
    while (len && (a & 3u)) { WR8(a, *s); a++; s++; len--; }
    if (((uintptr_t)s & 3u) == 0u) {
        for (; len >= 4u; len -= 4u, a += 4u, s += 4u) WR32(a, *(const uint32_t *)(const void *)s);
    } else {
        for (; len >= 4u; len -= 4u, a += 4u, s += 4u)
            WR32(a, (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24));
    }
    while (len) { WR8(a, *s); a++; s++; len--; }
    return 0;
}

static int neon_mem_rd(void *ctx, uint32_t dma, void *dst, uint32_t len)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    uint8_t *d = (uint8_t *)dst;
    uint32_t a = neon_cpu_range(nf, dma, len);
    if (!a) return -1;
    while (len && (a & 3u)) { *d++ = RD8(a); a++; len--; }
    for (; len >= 4u; len -= 4u, a += 4u, d += 4u) {
        const uint32_t v = RD32(a);
        d[0] = (uint8_t)v;
        d[1] = (uint8_t)(v >> 8);
        d[2] = (uint8_t)(v >> 16);
        d[3] = (uint8_t)(v >> 24);
    }
    while (len) { *d++ = RD8(a); a++; len--; }
    return 0;
}

static int neon_mem_zero(void *ctx, uint32_t dma, uint32_t len)
{
    const struct h264enc_hal_neon_fx1 *nf = (const struct h264enc_hal_neon_fx1 *)ctx;
    uint32_t a = neon_cpu_range(nf, dma, len);
    if (!a) return -1;
    while (len && (a & 3u)) { WR8(a, 0); a++; len--; }
    for (; len >= 4u; len -= 4u, a += 4u) {
        WR32(a, 0u);
        if ((a & 0xFFCu) == 0u) NEON_FX1_IRQ_POLL_POINT();   /* 9 MB for 1080p: more than a second */
    }
    while (len) { WR8(a, 0); a++; len--; }
    return 0;
}

static void neon_barrier(void *ctx)
{
    (void)ctx;
    fx1_mb();
}

int h264enc_hal_neon_fx1_init(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf, uint32_t reg_base,
                              uint32_t dma_base)
{
    if (!hal || !nf || !reg_base) return -1;
    if (FX1_MTIME_HZ < 1000000u || FX1_MTIME_HZ % 1000000u) return -1;
    nf->reg_base = reg_base;
    nf->dma_base = dma_base;
    nf->tick_mhz = FX1_MTIME_HZ / 1000000u;
    /* 2^32 = m * q + r */
    nf->q = 0xFFFFFFFFu / nf->tick_mhz;
    nf->r = 0xFFFFFFFFu % nf->tick_mhz + 1u;
    if (nf->r == nf->tick_mhz) { nf->q++; nf->r = 0; }
    nf->regions = 0;
    nf->yield = 0;
    nf->yield_ctx = 0;
    nf->irq_arm = 0;
    nf->irq_wait = 0;
    nf->irq_ctx = 0;
    hal->ctx = nf;
    hal->reg_rd = neon_reg_rd;
    hal->reg_wr = neon_reg_wr;
    hal->now_us = neon_now_us;
    hal->delay_us = neon_delay_us;
    hal->irq_arm = 0;           /* polled until h264enc_hal_neon_fx1_set_irq() */
    hal->irq_wait = 0;
    hal->mem_wr = neon_mem_wr;
    hal->mem_rd = neon_mem_rd;
    hal->mem_zero = neon_mem_zero;
    hal->barrier = neon_barrier;
    return 0;
}

int h264enc_hal_neon_fx1_add_region(struct h264enc_hal_neon_fx1 *nf, uint32_t base, uint32_t bytes)
{
    if (!nf || !bytes || nf->regions >= H264ENC_NEON_FX1_MAX_REGIONS) return -1;
    if (base + bytes < base && base + bytes != 0u) return -1;   /* wraps (ends exactly at 4 GiB is fine) */
    if (base < nf->dma_base) return -1;
    nf->region[nf->regions].base = base;
    nf->region[nf->regions].bytes = bytes;
    nf->regions++;
    return 0;
}

void h264enc_hal_neon_fx1_set_yield(struct h264enc_hal_neon_fx1 *nf, h264enc_neon_fx1_yield_fn yield,
                                    void *yield_ctx)
{
    if (!nf) return;
    nf->yield = yield;
    nf->yield_ctx = yield_ctx;
}

int h264enc_hal_neon_fx1_set_irq(struct h264enc_hal *hal, struct h264enc_hal_neon_fx1 *nf,
                                 h264enc_neon_fx1_irq_arm_fn arm, h264enc_neon_fx1_irq_wait_fn wait, void *irq_ctx)
{
    if (!hal || !nf || (!arm) != (!wait)) return -1;
    nf->irq_arm = arm;
    nf->irq_wait = wait;
    nf->irq_ctx = irq_ctx;
    hal->irq_arm = arm ? neon_irq_arm : 0;
    hal->irq_wait = wait ? neon_irq_wait : 0;
    return 0;
}
