/*
 * h264enc_hal_linux_uio.c - HAL for Linux user space: /dev/uioN for the
 * encoder registers and IRQ, /dev/mem (O_SYNC) for the reserved DMA region.
 * Port of fpga_h264_linux sw/h264_bench hw_uio.c + hw_common.c, including
 * their device-memory-safe copy routines.
 */
#define _DEFAULT_SOURCE

#include "h264enc_hal_linux_uio.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "h264enc_regs.h"

static uint32_t uio_reg_rd(void *ctx, uint32_t off)
{
    const struct h264enc_hal_uio *u = ctx;
    return u->regs[off / 4u];
}

static void uio_reg_wr(void *ctx, uint32_t off, uint32_t value)
{
    struct h264enc_hal_uio *u = ctx;
    u->regs[off / 4u] = value;
}

/* UIO: writing 1 unmasks (re-enables) the interrupt. */
static int uio_irq_arm(void *ctx)
{
    struct h264enc_hal_uio *u = ctx;
    const uint32_t one = 1;
    return write(u->uio_fd, &one, sizeof one) == (ssize_t)sizeof one ? 0 : -errno;
}

static int uio_irq_wait(void *ctx, uint32_t timeout_us)
{
    struct h264enc_hal_uio *u = ctx;
    struct pollfd pfd = {.fd = u->uio_fd, .events = POLLIN};
    const int ms = (int)(((uint64_t)timeout_us + 999u) / 1000u);
    int r;
    do {
        r = poll(&pfd, 1, ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -errno;
    if (r == 0) return 0;
    uint32_t count;
    if (read(u->uio_fd, &count, sizeof count) != (ssize_t)sizeof count) return -errno;
    return 1;
}

static uint64_t uio_now_us(void *ctx)
{
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void uio_delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    if (us) {
        struct timespec ts = {.tv_sec = us / 1000000u, .tv_nsec = (long)(us % 1000000u) * 1000};
        nanosleep(&ts, NULL);
    }
}

volatile uint8_t *h264enc_hal_uio_ptr(struct h264enc_hal_uio *u, uint32_t dma, uint32_t len)
{
    if (!u || !u->mem || dma < u->mem_phys || (uint64_t)(dma - u->mem_phys) + len > u->mem_size) return NULL;
    return u->mem + (dma - u->mem_phys);
}

/* Aligned 64-bit volatile accesses for the bulk, bytes for the edges. */
static int uio_mem_wr(void *ctx, uint32_t dma, const void *src, uint32_t len)
{
    volatile uint8_t *d = h264enc_hal_uio_ptr(ctx, dma, len);
    const uint8_t *s = src;
    if (!d) return -1;
    while (len && ((uintptr_t)d & 7u)) { *d++ = *s++; len--; }
    volatile uint64_t *d64 = (volatile uint64_t *)d;
    for (; len >= 8u; len -= 8u, s += 8) {
        uint64_t v;
        memcpy(&v, s, 8);
        *d64++ = v;
    }
    d = (volatile uint8_t *)d64;
    while (len--) *d++ = *s++;
    return 0;
}

static int uio_mem_rd(void *ctx, uint32_t dma, void *dst, uint32_t len)
{
    const volatile uint8_t *s = h264enc_hal_uio_ptr(ctx, dma, len);
    uint8_t *d = dst;
    if (!s) return -1;
    while (len && ((uintptr_t)s & 7u)) { *d++ = *s++; len--; }
    const volatile uint64_t *s64 = (const volatile uint64_t *)s;
    for (; len >= 8u; len -= 8u, d += 8) {
        const uint64_t v = *s64++;
        memcpy(d, &v, 8);
    }
    s = (const volatile uint8_t *)s64;
    while (len--) *d++ = *s++;
    return 0;
}

static int uio_mem_zero(void *ctx, uint32_t dma, uint32_t len)
{
    volatile uint8_t *d = h264enc_hal_uio_ptr(ctx, dma, len);
    if (!d) return -1;
    while (len && ((uintptr_t)d & 7u)) { *d++ = 0; len--; }
    volatile uint64_t *d64 = (volatile uint64_t *)d;
    for (; len >= 8u; len -= 8u) *d64++ = 0;
    d = (volatile uint8_t *)d64;
    while (len--) *d++ = 0;
    return 0;
}

/* Orders CPU writes to the DMA region before a following register write. */
static void uio_barrier(void *ctx)
{
    (void)ctx;
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static size_t uio_map_size(const char *uio_dev)
{
    const char *base = strrchr(uio_dev, '/');
    base = base ? base + 1 : uio_dev;
    char path[256];
    snprintf(path, sizeof path, "/sys/class/uio/%s/maps/map0/size", base);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long size = 0;
    if (fscanf(f, "%llx", &size) != 1) size = 0;
    fclose(f);
    return (size_t)size;
}

void h264enc_hal_uio_close(struct h264enc_hal_uio *u)
{
    if (!u) return;
    if (u->regs) munmap((void *)u->regs, u->regs_size);
    if (u->mem) munmap((void *)u->mem, (size_t)u->mem_size);
    if (u->uio_fd >= 0) close(u->uio_fd);
    if (u->mem_fd >= 0) close(u->mem_fd);
    u->regs = NULL;
    u->mem = NULL;
    u->uio_fd = u->mem_fd = -1;
}

int h264enc_hal_uio_open(struct h264enc_hal *hal, struct h264enc_hal_uio *u, const char *uio_dev,
                         uint32_t mem_phys, uint64_t mem_size)
{
    if (!hal || !u || !uio_dev) return -EINVAL;
    memset(u, 0, sizeof *u);
    u->uio_fd = u->mem_fd = -1;
    u->mem_phys = mem_phys;
    u->mem_size = mem_size;
    int err;
    if (mem_size == 0 || (uint64_t)mem_phys + mem_size > 0x100000000ull) {
        snprintf(u->error, sizeof u->error, "DMA region 0x%08x+0x%llx must be non-empty and below 4 GB",
                 mem_phys, (unsigned long long)mem_size);
        return -EINVAL;
    }
    u->uio_fd = open(uio_dev, O_RDWR | O_SYNC);
    if (u->uio_fd < 0) {
        err = -errno;
        snprintf(u->error, sizeof u->error, "open %s: %s", uio_dev, strerror(errno));
        goto fail;
    }
    u->regs_size = uio_map_size(uio_dev);
    if (u->regs_size == 0) u->regs_size = H264ENC_REG_WINDOW;
    if (u->regs_size < H264ENC_REG_COUNT * 4u) {
        err = -EINVAL;
        snprintf(u->error, sizeof u->error, "%s map0 is only 0x%zx bytes", uio_dev, u->regs_size);
        goto fail;
    }
    void *regs = mmap(NULL, u->regs_size, PROT_READ | PROT_WRITE, MAP_SHARED, u->uio_fd, 0);
    if (regs == MAP_FAILED) {
        err = -errno;
        snprintf(u->error, sizeof u->error, "mmap %s: %s", uio_dev, strerror(errno));
        goto fail;
    }
    u->regs = regs;
    u->mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (u->mem_fd < 0) {
        err = -errno;
        snprintf(u->error, sizeof u->error, "open /dev/mem: %s", strerror(errno));
        goto fail;
    }
    void *mem = mmap(NULL, (size_t)mem_size, PROT_READ | PROT_WRITE, MAP_SHARED, u->mem_fd, (off_t)mem_phys);
    if (mem == MAP_FAILED) {
        err = -errno;
        snprintf(u->error, sizeof u->error, "mmap /dev/mem 0x%08x+0x%llx: %s", mem_phys,
                 (unsigned long long)mem_size, strerror(errno));
        goto fail;
    }
    u->mem = mem;

    hal->ctx = u;
    hal->reg_rd = uio_reg_rd;
    hal->reg_wr = uio_reg_wr;
    hal->now_us = uio_now_us;
    hal->delay_us = uio_delay_us;
    hal->irq_arm = uio_irq_arm;
    hal->irq_wait = uio_irq_wait;
    hal->mem_wr = uio_mem_wr;
    hal->mem_rd = uio_mem_rd;
    hal->mem_zero = uio_mem_zero;
    hal->barrier = uio_barrier;
    return 0;
fail:
    h264enc_hal_uio_close(u);
    return err;
}
