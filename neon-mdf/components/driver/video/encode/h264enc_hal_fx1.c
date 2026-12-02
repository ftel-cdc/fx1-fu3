/*
 * h264enc_hal_fx1.c - HAL for the FX1 platform (CVA6 RV32IMC, bare metal).
 * See h264enc_hal_fx1.h. Polled, no interrupts, mcycle time base.
 */
#include "h264enc_hal_fx1.h"

#ifdef H264ENC_FX1_HOST_TEST
#define RD32(a)      h264enc_fx1_test_rd32(a)
#define WR32(a, v)   h264enc_fx1_test_wr32((a), (v))
#define RD8(a)       h264enc_fx1_test_rd8(a)
#define WR8(a, v)    h264enc_fx1_test_wr8((a), (v))
#define FENCE()      ((void)0)
#else
#define RD32(a)      (*(volatile uint32_t *)(uintptr_t)(a))
#define WR32(a, v)   (*(volatile uint32_t *)(uintptr_t)(a) = (v))
#define RD8(a)       (*(volatile uint8_t *)(uintptr_t)(a))
#define WR8(a, v)    (*(volatile uint8_t *)(uintptr_t)(a) = (v))
#define FENCE()      __asm__ volatile("fence iorw, iorw" ::: "memory")
#endif

uint64_t h264enc_hal_fx1_cycles(void)
{
#ifdef H264ENC_FX1_HOST_TEST
    return h264enc_fx1_test_cycles();
#else
    uint32_t hi, lo, hi2;
    /* csrr rd, mcycleh / mcycle, encoded with .insn so that -march=rv32imc
     * (without the zicsr extension name) assembles. CSR 0xB80 / 0xB00. */
    do {
        __asm__ volatile(".insn i 0x73, 2, %0, x0, -1152" : "=r"(hi));
        __asm__ volatile(".insn i 0x73, 2, %0, x0, -1280" : "=r"(lo));
        __asm__ volatile(".insn i 0x73, 2, %0, x0, -1152" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64_t)hi << 32) | lo;
#endif
}

int h264enc_hal_fx1_ddr_ready(void)
{
    return RD32(H264ENC_FX1_DDR_STATUS) == H264ENC_FX1_DDR_READY;
}

static uint32_t fx1_reg_rd(void *ctx, uint32_t off)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    return RD32(f->reg_base + off);
}

static void fx1_reg_wr(void *ctx, uint32_t off, uint32_t value)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    WR32(f->reg_base + off, value);
}

/* cycles -> us with 32-bit divisions only:
 * cycles = hi * 2^32 + lo = m * (hi * q) + hi * r + lo, lo = m * ql + rl. */
static uint64_t fx1_now_us(void *ctx)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    const uint64_t c = h264enc_hal_fx1_cycles();
    const uint32_t hi = (uint32_t)(c >> 32), lo = (uint32_t)c, m = f->cpu_mhz;
    const uint32_t ql = lo / m, rl = lo % m;
    return (uint64_t)hi * f->q + ql + (hi * f->r + rl) / m;
}

static void fx1_delay_us(void *ctx, uint32_t us)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    if (!us) return;
    const uint64_t end = h264enc_hal_fx1_cycles() + (uint64_t)us * f->cpu_mhz;
    while (h264enc_hal_fx1_cycles() < end) {
    }
}

static int fx1_region_ok(const struct h264enc_hal_fx1 *f, uint32_t addr, uint32_t len)
{
    if (addr >= H264ENC_FX1_SYSRAM_BASE && len <= H264ENC_FX1_SYSRAM_BYTES &&
        addr - H264ENC_FX1_SYSRAM_BASE <= H264ENC_FX1_SYSRAM_BYTES - len)
        return 1;
    if (f->ddr && addr >= H264ENC_FX1_DDR_BASE && len <= H264ENC_FX1_DDR_END - H264ENC_FX1_DDR_BASE &&
        addr - H264ENC_FX1_DDR_BASE <= H264ENC_FX1_DDR_END - H264ENC_FX1_DDR_BASE - len)
        return 1;
    return 0;
}

/* Word accesses for the aligned bulk (SYSRAM/DDR through AXI), bytes at the
 * edges. */
static int fx1_mem_wr(void *ctx, uint32_t dma, const void *src, uint32_t len)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    const uint8_t *s = (const uint8_t *)src;
    if (!fx1_region_ok(f, dma, len)) return -1;
    while (len && (dma & 3u)) { WR8(dma, *s); dma++; s++; len--; }
    if (((uintptr_t)s & 3u) == 0u) {
        for (; len >= 4u; len -= 4u, dma += 4u, s += 4u) WR32(dma, *(const uint32_t *)(const void *)s);
    } else {
        for (; len >= 4u; len -= 4u, dma += 4u, s += 4u)
            WR32(dma, (uint32_t)s[0] | ((uint32_t)s[1] << 8) | ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24));
    }
    while (len) { WR8(dma, *s); dma++; s++; len--; }
    return 0;
}

static int fx1_mem_rd(void *ctx, uint32_t dma, void *dst, uint32_t len)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    uint8_t *d = (uint8_t *)dst;
    if (!fx1_region_ok(f, dma, len)) return -1;
    while (len && (dma & 3u)) { *d++ = RD8(dma); dma++; len--; }
    for (; len >= 4u; len -= 4u, dma += 4u, d += 4u) {
        const uint32_t v = RD32(dma);
        d[0] = (uint8_t)v;
        d[1] = (uint8_t)(v >> 8);
        d[2] = (uint8_t)(v >> 16);
        d[3] = (uint8_t)(v >> 24);
    }
    while (len) { *d++ = RD8(dma); dma++; len--; }
    return 0;
}

static int fx1_mem_zero(void *ctx, uint32_t dma, uint32_t len)
{
    const struct h264enc_hal_fx1 *f = (const struct h264enc_hal_fx1 *)ctx;
    if (!fx1_region_ok(f, dma, len)) return -1;
    while (len && (dma & 3u)) { WR8(dma, 0); dma++; len--; }
    for (; len >= 4u; len -= 4u, dma += 4u) WR32(dma, 0u);
    while (len) { WR8(dma, 0); dma++; len--; }
    return 0;
}

static void fx1_barrier(void *ctx)
{
    (void)ctx;
    FENCE();
}

int h264enc_hal_fx1_init(struct h264enc_hal *hal, struct h264enc_hal_fx1 *fx1, uint32_t reg_base, uint32_t cpu_hz,
                         uint32_t flags)
{
    if (!hal || !fx1) return -1;
    if (!cpu_hz) cpu_hz = H264ENC_FX1_CPU_HZ;
    if (cpu_hz < 1000000u || cpu_hz % 1000000u) return -1;
    fx1->reg_base = reg_base ? reg_base : H264ENC_FX1_REG_BASE;
    fx1->cpu_mhz = cpu_hz / 1000000u;
    /* 2^32 = m * q + r */
    fx1->q = 0xFFFFFFFFu / fx1->cpu_mhz;
    fx1->r = 0xFFFFFFFFu % fx1->cpu_mhz + 1u;
    if (fx1->r == fx1->cpu_mhz) { fx1->q++; fx1->r = 0; }
    fx1->ddr = 0;
    if (flags & H264ENC_FX1_F_DDR) {
        if (!h264enc_hal_fx1_ddr_ready()) return -2;
        fx1->ddr = 1u;
    }
    hal->ctx = fx1;
    hal->reg_rd = fx1_reg_rd;
    hal->reg_wr = fx1_reg_wr;
    hal->now_us = fx1_now_us;
    hal->delay_us = fx1_delay_us;
    hal->irq_arm = 0;          /* no interrupt routed on FX1: poll */
    hal->irq_wait = 0;
    hal->mem_wr = fx1_mem_wr;
    hal->mem_rd = fx1_mem_rd;
    hal->mem_zero = fx1_mem_zero;
    hal->barrier = fx1_barrier;
    return 0;
}
