/* Host-only stand-in for the FX1 BSP header: the DMA ownership calls of neon_video.c are recorded by the mock.
 * Selected by -I in the test Makefile. */
#ifndef FX1_FW_H
#define FX1_FW_H

#include <stdint.h>

typedef enum {
    FX1_DMA_TO_DEVICE = 1,
    FX1_DMA_FROM_DEVICE = 2,
    FX1_DMA_BIDIRECTIONAL = 3,
} fx1_dma_dir_t;

void mock_dma_event(uint32_t complete, uintptr_t addr, uint32_t bytes, fx1_dma_dir_t dir);

static inline void fx1_dma_prepare(const volatile void *addr, uint32_t bytes, fx1_dma_dir_t dir) {
    mock_dma_event(0U, (uintptr_t)addr, bytes, dir);
}

static inline void fx1_dma_complete(const volatile void *addr, uint32_t bytes, fx1_dma_dir_t dir) {
    mock_dma_event(1U, (uintptr_t)addr, bytes, dir);
}

#endif /* FX1_FW_H */
