/* Host stand-in for the FX1 BSP pieces neon_rtp_stream.c uses: time base and DMA ownership calls. */
#ifndef FX1_FW_H
#define FX1_FW_H
#include <stdint.h>
#define FX1_MTIME_HZ 100000000U
typedef enum { FX1_DMA_FROM_DEVICE = 0, FX1_DMA_TO_DEVICE = 1 } fx1_dma_dir_t;
static inline void fx1_dma_prepare(const volatile void *addr, uint32_t bytes, fx1_dma_dir_t dir) {
    (void)addr;
    (void)bytes;
    (void)dir;
}
uint64_t fx1_mtime(void);
#endif
