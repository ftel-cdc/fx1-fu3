/*
 * h264enc_hal_linux_uio.h - HAL for Linux user space (e.g. Versal A72).
 *
 *   registers + IRQ : /dev/uioN (generic-uio / uio_pdrv_genirq), map 0 = the
 *                     encoder's 64 KiB register window, level IRQ;
 *   DMA buffers     : a reserved, no-map physical region mapped from
 *                     /dev/mem with O_SYNC (uncached: the encoder DMA is not
 *                     cache-coherent).
 *
 * The region is device memory for the CPU: copy in and out only with the
 * HAL mem_* functions (aligned 64-bit accesses, no unaligned or DC ZVA
 * accesses, which can fault on device memory), never plain memcpy/memset.
 * The encoder has 32-bit DMA addresses: the region must lie below 4 GB; on
 * the VP1902 the SISLAB release requires DDR_LOW0 (below 2 GB).
 * Needs root (or access to /dev/mem and /dev/uioN).
 */
#ifndef H264ENC_HAL_LINUX_UIO_H
#define H264ENC_HAL_LINUX_UIO_H

#include <stddef.h>
#include <stdint.h>

#include "h264enc_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

struct h264enc_hal_uio {
    int uio_fd, mem_fd;
    volatile uint32_t *regs;
    size_t regs_size;
    volatile uint8_t *mem;      /* CPU view of the DMA region */
    uint32_t mem_phys;          /* DMA (physical) address of mem[0] */
    uint64_t mem_size;
    char error[160];            /* last error text (open) */
};

/* Opens uio_dev (e.g. "/dev/uio0") and maps [mem_phys, mem_phys + mem_size)
 * from /dev/mem. Fills hal (ops + ctx = u). Returns 0, or < 0 (-errno) with
 * u->error set; on failure everything opened is closed again. */
int h264enc_hal_uio_open(struct h264enc_hal *hal, struct h264enc_hal_uio *u, const char *uio_dev,
                         uint32_t mem_phys, uint64_t mem_size);
void h264enc_hal_uio_close(struct h264enc_hal_uio *u);

/* CPU pointer for [dma, dma + len), NULL if outside the region. Device
 * memory: use the HAL copy functions on it. */
volatile uint8_t *h264enc_hal_uio_ptr(struct h264enc_hal_uio *u, uint32_t dma, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_HAL_LINUX_UIO_H */
