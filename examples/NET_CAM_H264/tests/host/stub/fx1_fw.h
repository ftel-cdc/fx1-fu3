/* Host stand-in for the FX1 BSP calls cam_pad.c makes (DMA ownership: nothing to do on the host). */
#ifndef FX1_FW_H
#define FX1_FW_H
#include <stdint.h>
typedef enum { FX1_DMA_FROM_DEVICE = 0, FX1_DMA_TO_DEVICE = 1 } fx1_dma_dir_t;
static inline void fx1_dma_complete(const volatile void *addr, uint32_t bytes, fx1_dma_dir_t dir) {
    (void)addr;
    (void)bytes;
    (void)dir;
}
static inline void fx1_dma_prepare(const volatile void *addr, uint32_t bytes, fx1_dma_dir_t dir) {
    (void)addr;
    (void)bytes;
    (void)dir;
}
#endif
