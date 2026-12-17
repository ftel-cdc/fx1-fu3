#ifndef VP1902_PREPROCESS_H
#define VP1902_PREPROCESS_H

#include <stdbool.h>
#include <stdint.h>
#include "Vp1902ModelPkg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*vp1902_service_fn)(void *user);

typedef enum {
    VP1902_PREPROC_NPU_DMA = 0,        /* NPU ReDMA Tensor Sequencer 0x0853_0080 (direct PL DDR4 3D COPY) */
    VP1902_PREPROC_CPU_PACKED32 = 1,   /* CVA6 32-bit word-load packed HWC->NCHW + fused XOR (reference) */
    VP1902_PREPROC_NPU_SRAM = 2,       /* NPU ReDMA burst DDR->SRAM_A, on-chip 3D COPY SRAM_A->SRAM_B, 3D COPY->DDR */
    VP1902_PREPROC_NPU_SRAM_GVU = 3,   /* Fused 100% NPU-DMA+GVU: DDR->SRAM_A->(3D COPY)->SRAM_B->VBANK0->GVU->SRAM_A->DDR */
    VP1902_PREPROC_NPU_SAURIA_GVU = 4  /* Systolic 32x32 SAURIA (1x3 s=3 identity) + GVU GEMM_FUSED (^0x80) + 32-B TDMA */
} Vp1902PreprocMode;

typedef struct {
    uint32_t (*npu_read32)(void *user, uint32_t npu_offset);
    void (*npu_write32)(void *user, uint32_t npu_offset, uint32_t value);
    void (*npu_fence)(void *user);
    uint32_t (*cycles)(void *user);
    void *user;
    uint32_t strip_rows;   /* Rows per Tensor Sequencer descriptor (0 -> full frame) */
    uint32_t poll_limit;   /* Max poll loops per descriptor (0 -> default 50,000,000) */
} Vp1902NpuDmaPort;

typedef struct {
    Vp1902PreprocMode mode_used;
    bool xor_used_gvu;
    uint32_t dma_cycles;
    uint32_t xor_cycles;
    uint32_t descriptors_issued;
    uint32_t poll_reads;
    uint32_t source_bus_addr;
    uint32_t destination_bus_addr;
    uint32_t source_bytes;
    uint32_t destination_bytes;
    uint32_t segment_bytes;
    uint32_t segment_count;
} Vp1902PreprocStats;

/* Populates default bare-metal FX1_VP1902 NPU ReDMA/GVU port. */
void vp1902_npu_dma_default_port(Vp1902NpuDmaPort *port);

/* Converts packed HWC RGB888 (height x width x 3, row stride row_stride_bytes) at
 * rgb_src_bus_addr to planar NCHW [1, 3, height, width] (uint8) at nchw_dst_bus_addr
 * using the VP1902 NPU internal ReDMA Tensor Sequencer (TDMA_OP=0 COPY at 0x0853_0080). */
int vp1902_npu_dma_hwc_to_nchw(const Vp1902NpuDmaPort *port,
                               uint32_t rgb_src_bus_addr,
                               uint32_t nchw_dst_bus_addr,
                               uint32_t width,
                               uint32_t height,
                               uint32_t row_stride_bytes,
                               vp1902_service_fn service_cb,
                               void *service_user,
                               Vp1902PreprocStats *stats);

/* On-chip NPU SRAM-staged variant (100% NPU DMA, zero BRAM DMA):
 *   1. Bursts each <= 64 KiB strip (34 rows = 65,280 B for 640x640 -> 19 strips) PL DDR4 -> SRAM_A.
 *   2. Runs on-chip 3D-stride TDMA_OP=0 COPY (neo_dma_tensor_copy.md) SRAM_A -> SRAM_B
 *      (n0=W, n1=h_cur, n2=3, ROW_BYTES=1, RS0=3, WS0=1, RS1=row_stride, WS1=W, RS2=1, WS2=h_cur*W).
 *   3. Writes all 3 contiguous planes SRAM_B -> PL DDR4 with one 3D-stride TDMA_OP=0 COPY
 *      (n0=1, n1=1, n2=3, ROW_BYTES=h_cur*W, RS2=h_cur*W, WS2=H*W). */
int vp1902_npu_dma_sram_hwc_to_nchw(const Vp1902NpuDmaPort *port,
                                    uint32_t rgb_src_bus_addr,
                                    uint32_t nchw_dst_bus_addr,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t row_stride_bytes,
                                    vp1902_service_fn service_cb,
                                    void *service_user,
                                    Vp1902PreprocStats *stats);

/* Fused 100% on-chip NPU-DMA + GVU LUT_DIRECT (opcode 10) HWC RGB888 -> NCHW INT8 (zp=-128, ^0x80),
 * zero BRAM DMA, zero CPU pixel work, zero 1-B or 64-B PL DDR4 stalls:
 *   1. Bursts each <= 64 KiB strip (34 rows = 65,280 B for 640x640 -> 19 strips) PL DDR4 -> SRAM_A.
 *   2. On-chip 3D-stride TDMA_OP=0 COPY (neo_dma_tensor_copy.md) SRAM_A -> SRAM_B
 *      (n0=W, n1=h_cur, n2=3, ROW_BYTES=1, RS0=3, WS0=1, RS1=row_stride, WS1=W, RS2=1, WS2=h_cur*W).
 *   3. Per channel c=0..2 (plane <= 25,600 B): 128-bit DMA_1D SRAM_B -> VBANK0,
 *      GVU LUT_DIRECT -> VBANK2 (^0x80 bit-exact), then on-chip 64-B TDMA_OP=0 COPY
 *      VBANK2 -> SRAM_A + c*strip_plane (Errata-1 safe, zero PL DDR4 traffic).
 *   4. Single 3-plane 3D-stride TDMA_OP=0 COPY SRAM_A -> PL DDR4
 *      (n0=1, n1=1, n2=3, ROW_BYTES=h_cur*W, RS2=h_cur*W, WS2=H*W: 21,760 B full AXI bursts).
 * IMPORTANT: Caller must reset NPU LUT/HW shadow cache afterwards. */
int vp1902_npu_sram_gvu_hwc_to_nchw_int8(const Vp1902NpuDmaPort *port,
                                         uint32_t rgb_src_bus_addr,
                                         uint32_t nchw_dst_bus_addr,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t row_stride_bytes,
                                         uint32_t lut_scratch_bus_addr,
                                         uint8_t *lut_scratch_host_ptr,
                                         vp1902_service_fn service_cb,
                                         void *service_user,
                                         Vp1902PreprocStats *stats);

/* Ultra-fast 100% NPU hardware systolic HWC RGB888 -> NCHW INT8 (zp=-128, ^0x80),
 * zero BRAM DMA, zero CPU pixel work, zero 1-byte ReDMA segments (32x fewer TDMA segments!):
 *   1. Treats packed HWC RGB888 as [C_in=1, H=1, W_in=3*w_til] (w_til=3200 px = 5 rows for 640x640 -> 128 tiles).
 *   2. Runs SAURIA 32x32 systolic 1x3 stride-3 identity conv (W=I_3 kept in SRAM_B via KEEP_B)
 *      pipelined with next-tile DDR->SRAM_A prefetch & SRAM_C zero-fill.
 *   3. Streams directly into GVU GEMM_FUSED (Q30 scale=1.0, identity ACT LUT -> bit-exact ^0x80)
 *      emitting 32-byte planar chunks [R(32B), G(32B), B(32B)] into VBANK2.
 *   4. On-chip 32-B Errata-1-safe 3D COPY VBANK2->SRAM_A+0x4000 (300 segs/tile = 38,400 total vs 1,228,800!),
 *      then single 3-plane 3D COPY SRAM_A+0x4000->PL DDR4 (3,200-B full AXI bursts).
 * Requires dense HWC (row_stride_bytes == width*3), (width*height) % 32 == 0, and >= 2048 B scratch.
 * IMPORTANT: Caller must invoke runner.resetLutCache() and runner.resetHwShadow() afterwards. */
int vp1902_npu_sauria_gvu_hwc_to_nchw_int8(const Vp1902NpuDmaPort *port,
                                           uint32_t rgb_src_bus_addr,
                                           uint32_t nchw_dst_bus_addr,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t row_stride_bytes,
                                           uint32_t scratch_bus_addr,
                                           uint8_t *scratch_host_ptr,
                                           vp1902_service_fn service_cb,
                                           void *service_user,
                                           Vp1902PreprocStats *stats);

/* 64-byte round-trip self-test verifying NPU ReDMA access to a DATA BRAM buffer (DDR <-> BRAM)
 * for CpuDirectExecutor graph acceleration (CDP1 window / SRAM_C bias cache / UPSAMPLE).
 * NOT used for HWC->NCHW preprocess. Returns 0 on exact match, negative on error/mismatch. */
int vp1902_probe_bram_dma(const Vp1902NpuDmaPort *port,
                          uint32_t ddr_scratch_bus_addr,
                          uint8_t *ddr_scratch_host_ptr,
                          uint32_t bram_scratch_bus_addr,
                          uint8_t *bram_scratch_host_ptr);

/* Hardware NPU GVU LUT_DIRECT (opcode 10, reg 0x44) in-place uint8 -> int8 (zp=-128, ^0x80).
 * Uses identity table lut[i] = i loaded into VBANK1 (0x120000); because GVU LUT_DIRECT indexes
 * by int8(x) + 128 == (x ^ 0x80), output[j] = x ^ 0x80 in 32-lane hardware (25,600 B/chunk;
 * VBANK2 readback via Tensor Sequencer 64-B segments respecting Errata-1).
 * total_bytes must be a positive multiple of 32.
 * lut_scratch_host_ptr may be NULL on bare-metal FX1_VP1902 (defaults to lut_scratch_bus_addr).
 * IMPORTANT: Caller must invoke runner.resetLutCache() afterwards so Conv2D reloads its SiLU LUT. */
int vp1902_npu_gvu_xor_msb(const Vp1902NpuDmaPort *port,
                           uint32_t nchw_bus_addr,
                           uint32_t total_bytes,
                           uint32_t lut_scratch_bus_addr,
                           uint8_t *lut_scratch_host_ptr,
                           vp1902_service_fn service_cb,
                           void *service_user,
                           uint32_t *cycles_out);

/* CPU fallback in-place uint8 [0..255] -> int8 [-128..127] (zp=-128) via 32-bit word XOR
 * 0x80808080u on an NCHW buffer in PL DDR4, followed by `fence iorw, iorw`. */
int vp1902_nchw_xor_msb_inplace(uint8_t *nchw_buf,
                                uint32_t total_bytes,
                                vp1902_service_fn service_cb,
                                void *service_user);

/* Pure CPU fallback/reference: packed NHWC RGB888 -> planar NCHW INT8/UINT8 (cpu_packed32). */
int vp1902_rgb888_to_nchw(const uint8_t *rgb_nhwc,
                          uint8_t *nchw_dst,
                          uint32_t width,
                          uint32_t height,
                          uint32_t encoding,
                          vp1902_service_fn service_cb,
                          void *service_user);

#ifdef __cplusplus
}
#endif

#endif /* VP1902_PREPROCESS_H */
