// hal/CpuDirectMmio.h -- register pages of neo_lite rev-2 CPU-direct interface (SAURIA/GVU/DMA/SYNC)
#pragma once
#include <stdint.h>
#include "hal/NpuMmio.h"
#ifdef NEON_FX1_FPGA
/* VP1902 bring-up bitstream: 64 KiB windows, no SYNC page (BRAM is shared, uncached), DFC page present. */
#ifndef NEON_CD_SHARED_DRAM
#define NEON_CD_SHARED_DRAM 1
#endif
#define CD_DFC    VP1902_NPU_DFC_OFF
#define CD_SAURIA VP1902_NPU_SAURIA_OFF
#define CD_GVU    VP1902_NPU_GVU_OFF
#define CD_DMA    VP1902_NPU_DMA_OFF
#define CD_GVU_BANK_READ_MAX VP1902_GVU_BANK_READ_MAX
/* GVU-bank read cap in force: CD_GVU_BANK_READ_MAX (errata 1) unless the long-read self-test raised it to
 * VP1902_GVU_BANK_HALF (CpuDirectExecutor::gvuLongReadSelfTest, GVU_LONG_READ=1 builds). */
#ifdef __cplusplus
extern "C" uint32_t g_cd_gvu_read_max;
#else
extern uint32_t g_cd_gvu_read_max;
#endif
#define CD_GVU_READ_CAP() g_cd_gvu_read_max
#else
#include "soc/regs/soc_regs_npu_v4.h"
#define CD_SAURIA CDC_NPU_VP_CPU_DIRECT_SAURIA_BASE
#define CD_GVU    CDC_NPU_VP_CPU_DIRECT_GVU_BASE
#define CD_DMA    CDC_NPU_VP_CPU_DIRECT_DMA_BASE
#define CD_GVU_BANK_READ_MAX 65536u            /* VP model: no read-length errata */
#define CD_GVU_READ_CAP() CD_GVU_BANK_READ_MAX
#endif
#define CD_POLL_LIMIT 50000000u

/* True when a DMA source address lies in a GVU bank (VBANK0/1/2: NPU-local 0x100000..0x17FFFF), whose long reads are
 * corrupted on the VP1902 (errata 1, gvu_scratchpad.sv:683-687). */
static inline int cd_is_gvu_bank(uint32_t a) { return a >= 0x00100000u && a < 0x00180000u; }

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

/* Under an RTOS (NEON_NPU_RTOS_WAIT, components/neon_npu_yolo): a wait polls CD_POLL_BURST times, then the platform
 * decides between two reads whether the task sleeps; DFC jobs can end with the NEO control interrupt. Without the macro:
 * busy polling, no interrupt. */
#ifdef NEON_NPU_RTOS_WAIT
#ifdef __cplusplus
extern "C" {
#endif
void neon_npu_wait_start(void);
int neon_npu_wait_more(void); /* 0: the time limit of a wait has passed */
uint32_t neon_npu_dfc_arm(void);
void neon_npu_dfc_wait(void);
#ifdef __cplusplus
}
#endif
#define CD_POLL_BURST 256u
#endif

static inline int cd_poll(uint32_t off, uint32_t mask, uint32_t val, CdMmioStats *st) {
#ifdef NEON_NPU_RTOS_WAIT
  for (uint32_t k = 0; k < CD_POLL_BURST; ++k) {
    if (st) ++st->polls;
    if ((fx1_npu_mmio_read32(off) & mask) == val) return 0;
  }
  neon_npu_wait_start();
  do {
    if (st) ++st->polls;
    if ((fx1_npu_mmio_read32(off) & mask) == val) return 0;
  } while (neon_npu_wait_more());
#else
  for (uint32_t k = 0; k < CD_POLL_LIMIT; ++k) {
    if (st) ++st->polls;
    if ((fx1_npu_mmio_read32(off) & mask) == val) return 0;
  }
#endif
  return -1;
}

static inline int cd_dma1d(uint32_t src, uint32_t dst, uint32_t n, int zero, CdMmioStats *st) {
  // GVU-bank sources are split into CD_GVU_READ_CAP()-byte commands (65536 on the VP: unchanged behaviour; 64 on the
  // FPGA, 32768 after the long-read self-test).
  const uint32_t cap = (!zero && cd_is_gvu_bank(src)) ? CD_GVU_READ_CAP() : 65536u;
  while (n) {
    const uint32_t k = n > cap ? cap : n;
    if (!zero) cd_wr32(CD_DMA + 0x10u, src, st);
    cd_wr32(CD_DMA + 0x20u, dst, st);
    cd_wr32(CD_DMA + 0x30u, k, st);
    cd_wr32(CD_DMA + 0x00u, zero ? 0x102u : 0x3u, st);
#ifdef NEON_FX1_FPGA
    // A copy completes when both the reader and the writer are done (HW §3.5A: poll (ISR & 3) == 3).
    if (cd_poll(CD_DMA + 0x0Cu, zero ? 0x2u : 0x3u, zero ? 0x2u : 0x3u, st)) return -1;
#else
    if (cd_poll(CD_DMA + 0x0Cu, 0x2u, 0x2u, st)) return -1;
#endif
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
