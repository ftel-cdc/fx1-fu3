// hal/CpuDirectMmio.h -- register pages of neo_lite rev-2 CPU-direct interface (SAURIA/GVU/DMA/SYNC)
#pragma once
#include <stdint.h>
#include "hal/NpuMmio.h"
#include "soc/regs/soc_regs_npu_v4.h"

#define CD_SAURIA CDC_NPU_VP_CPU_DIRECT_SAURIA_BASE
#define CD_GVU    CDC_NPU_VP_CPU_DIRECT_GVU_BASE
#define CD_DMA    CDC_NPU_VP_CPU_DIRECT_DMA_BASE
#define CD_POLL_LIMIT 50000000u

struct CdMmioStats {
  uint64_t reg_writes;
  uint64_t polls;
  uint64_t dma_cmds;
  uint64_t opgen_cmds;
  uint64_t starts;
  uint64_t soft_resets;
  uint64_t sync_cmds;
  uint64_t sync_bytes;
};

static inline void cd_wr32(uint32_t off, uint32_t val, CdMmioStats *st) {
  fx1_npu_mmio_write32(off, val);
  if (st) ++st->reg_writes;
}

static inline int cd_poll(uint32_t off, uint32_t mask, uint32_t val, CdMmioStats *st) {
  for (uint32_t k = 0; k < CD_POLL_LIMIT; ++k) {
    if (st) ++st->polls;
    if ((fx1_npu_mmio_read32(off) & mask) == val) return 0;
  }
  return -1;
}

static inline int cd_dma1d(uint32_t src, uint32_t dst, uint32_t n, int zero, CdMmioStats *st) {
  while (n) {
    const uint32_t k = n > 65536u ? 65536u : n;
    if (!zero) cd_wr32(CD_DMA + 0x10u, src, st);
    cd_wr32(CD_DMA + 0x20u, dst, st);
    cd_wr32(CD_DMA + 0x30u, k, st);
    cd_wr32(CD_DMA + 0x00u, zero ? 0x102u : 0x3u, st);
    if (cd_poll(CD_DMA + 0x0Cu, 0x2u, 0x2u, st)) return -1;
    cd_wr32(CD_DMA + 0x0Cu, 0x3u, st);
    if (st) ++st->dma_cmds;
    src += k;
    dst += k;
    n -= k;
  }
  return 0;
}

static inline void cd_sync(uint32_t sys, uint32_t n, uint32_t dir, CdMmioStats *st) {
#ifdef NEON_CD_SHARED_DRAM
  (void)sys; (void)n; (void)dir; (void)st;
#else
  if (n == 0) return;
  fx1_npu_mmio_fence();
  cd_wr32(CDC_NPU_VP_CPU_DIRECT_SYNC_ADDR, sys, st);
  cd_wr32(CDC_NPU_VP_CPU_DIRECT_SYNC_SIZE, n, st);
  cd_wr32(CDC_NPU_VP_CPU_DIRECT_SYNC_CMD, dir, st);
  if (st) {
    ++st->sync_cmds;
    st->sync_bytes += n;
  }
#endif
}
