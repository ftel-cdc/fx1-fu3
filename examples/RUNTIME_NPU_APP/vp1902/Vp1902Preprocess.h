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
    VP1902_PREPROC_NPU_SAURIA_GVU = 4, /* Systolic 32x32 SAURIA (1x3 s=3 identity) + GVU GEMM_FUSED (^0x80) + direct TDMA */
    VP1902_PREPROC_NPU_DFC_SAURIA = 5  /* 1-shot autonomous 113-word DFC GEMM_FUSED (zero per-tile CVA6 MMIO!) */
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
    uint32_t setup_cycles;
    uint32_t compute_wait_cycles;
    uint32_t vbank2_cycles;
    uint32_t ddr_io_cycles;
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

/* Optional hardware acceleration flags for vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex()
 * (auto-probed bit-exact at boot under live ISP CH2 DDR4 load): */
#define VP1902_SAURIA_FLAG_NO_PRELOAD     (1u << 0) /* preload_en=0: skip SRAM_C zero-fill (-4.9 MB DMA, -26% SAURIA cycles) */
#define VP1902_SAURIA_FLAG_AGU_SCATTER    (1u << 1) /* GVU 4D AGU writes planar [R,G,B] into VBANK2 */
#define VP1902_SAURIA_FLAG_PINGPONG       (1u << 2) /* True VBANK2 double-buffer ping-pong (GVU 0x4/0x1: overlap SAURIA+GVU with VBANK2 drain!) */
#define VP1902_SAURIA_FLAG_VBANK2_DIRECT  (1u << 3) /* Direct VBANK2 -> PL DDR4 3-plane TDMA (eliminates SRAM_B staging & 22 flushes; 1 reg/tile!) */
#define VP1902_SAURIA_FLAG_VBANK2_SHIFT   8u        /* Bits [11:8]: VBANK2 read segment tier (auto-probed bit-exact) */
#define VP1902_SAURIA_FLAG_VBANK2_MASK    (0xFu << VP1902_SAURIA_FLAG_VBANK2_SHIFT)
#define VP1902_SAURIA_VBANK2_64B          (0u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* Errata-1 baseline: 64 B (19,200 segs) */
#define VP1902_SAURIA_VBANK2_128B         (1u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* 128 B (9,600 segs) */
#define VP1902_SAURIA_VBANK2_320B         (2u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* 320 B (3,840 segs; 256 B on 2048-px) */
#define VP1902_SAURIA_VBANK2_640B         (3u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* 640 B (1,920 segs; 512 B on 2048-px) */
#define VP1902_SAURIA_VBANK2_1600B        (4u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* 1,600 B (768 segs; 1,024 B on 2048-px) */
#define VP1902_SAURIA_VBANK2_FULL         (5u << VP1902_SAURIA_FLAG_VBANK2_SHIFT) /* Full plane (3,200 B -> 384 segs = 50x fewer!) */

/* Ultra-fast 100% NPU hardware systolic HWC RGB888 -> NCHW INT8 (zp=-128, ^0x80),
 * zero BRAM DMA, zero CPU pixel work, zero 1-byte ReDMA segments:
 *   1. Packs 10 contiguous 320-px half-rows (= 5 rows of 640x640 = 3,200 px = 9,600 B, 128 tiles)
 *      as [C_in=10, H=1, W_in=960] -> 30/32 (93.75%) SAURIA systolic utilization (only 10 contexts/tile!).
 *   2. Runs SAURIA 1x3 stride-3 identity conv (W=I_30 kept permanently on NPU-side SRAM_B via KEEP_B).
 *   3. Streams directly into GVU GEMM_FUSED (Q30 scale=1.0, identity ACT LUT -> bit-exact ^0x80).
 *      With AGU_SCATTER, GVU writes contiguous planar [R,G,B] into VBANK2 -> 64-B Errata-1-safe reads
 *      (19,200 segments total = 64x fewer than 1,228,800!).
 *   4. Uses permanent HOST-side SRAM_B (64 KiB, untouched by SAURIA under KEEP_B) as a double-buffered
 *      3-tile (28,800 B x 2) staging ring so SRAM_B -> PL DDR4 bursts (43 flushes of 3 x 9,600 B)
 *      overlap 100% in parallel with SAURIA + GVU compute!
 * Requires dense HWC (row_stride_bytes == width*3), (width*height) % 32 == 0, and >= 3072 B scratch.
 * IMPORTANT: Caller must invoke runner.resetLutCache() and runner.resetHwShadow() afterwards. */
int vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(const Vp1902NpuDmaPort *port,
                                              uint32_t rgb_src_bus_addr,
                                              uint32_t nchw_dst_bus_addr,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t row_stride_bytes,
                                              uint32_t scratch_bus_addr,
                                              uint8_t *scratch_host_ptr,
                                              uint32_t flags,
                                              vp1902_service_fn service_cb,
                                              void *service_user,
                                              Vp1902PreprocStats *stats);

/* Convenience wrapper calling vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex() with
 * flags = VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER. */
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

/* Optional flags for 1-shot autonomous DFC GEMM_FUSED preprocess (VP1902 509ede1 / 113 words):
 *   - Bits [11:8] reuse VP1902_SAURIA_VBANK2_* segment tiers (64B..3200B OPGEN COPY writeback).
 *   - VP1902_DFC_FLAG_MINI_C:       P_KSTEP=32, D_PY_STEP=1, D_PK_STEP=1 (128 B dummy C-DMA vs 40,960 B).
 *   - VP1902_DFC_FLAG_ONCHIP_C:     START_C=0x00008000 (on-chip SRAM_A tail, zero PL DDR4 / zero BRAM).
 *   - VP1902_DFC_FLAG_MINI_C4:      P_KSTEP=4, D_PY_STEP=1, D_PK_STEP=1 (16 B = 1 single 128-bit AXI beat!).
 *   - VP1902_DFC_FLAG_ONCHIP_CONST: Preload LUT+WEI+SBANK (4,064 B) into BOTH SRAM_A banks at 0x00008000
 *                                   and place START_C at 0x0000A000 (eliminates ~511 KB PL DDR4 const/C traffic). */
#define VP1902_DFC_FLAG_MINI_C       (1u << 0)
#define VP1902_DFC_FLAG_ONCHIP_C     (1u << 1)
#define VP1902_DFC_FLAG_MINI_C4      (1u << 2)
#define VP1902_DFC_FLAG_ONCHIP_CONST (1u << 3)
#define VP1902_DFC_FLAG_TILE512      (1u << 4) /* c_in=10, w_sub=512 (512 beats, 80 tiles vs 128 on 64 KiB SRAM_C) */

typedef struct {
    const Vp1902NpuDmaPort *port;
    bool direct_hw;
    bool onchip_const;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t scratch_bus_addr;
    uint32_t rgb_src_bus_addr;
    uint32_t nchw_dst_bus_addr;
    uint32_t c_in;
    uint32_t w_sub;
    uint32_t plane_bytes;
    uint32_t n_tiles;
    uint32_t seg_bytes;
    uint32_t chunks;
    uint32_t poll_limit;
    uint32_t t0;
    uint32_t tw0;
    uint32_t setup_cycles;
    uint32_t total_polls;
    bool active;
} Vp1902DfcAsyncJob;

/* Invalidates the cached 113-word DFC shadow state (call whenever another DFC job ran). */
void vp1902_npu_dfc_invalidate_cache(void);

/* 1-shot autonomous hardware DFC GEMM_FUSED (0x0850_0000, 113 shadow words) HWC RGB888 -> NCHW INT8
 * (zp=-128, ^0x80), 100% NPU hardware, zero BRAM DMA, zero per-tile CVA6 MMIO:
 *   - Uses ct=32 (WALIGNED=1: 30 real R/G/B channels + 2 dummy channels skipped by OPGEN COPY),
 *     c_in=10, w_sub=320 (128 tiles for 640x640), preload_en=0 (immune to errata_dfc_send_c_spill!).
 *   - Scratch in PL DDR4 requires >= 48 KiB (0x0000: LUT 256 B, 0x0100: WEI 960 B,
 *     0x0500: SBANK 2,776 B, 0x2000: dedicated 40 KiB START_C sink for DMA_SEND_C).
 *   - On warm calls with unchanged geometry/flags, updates ONLY SRAMA_DRAM_START (0x58) and
 *     VBANK2_DRAM_START (0xA8), issues DF_CTRL=0x1, polls DF_CTRL[1], and clears all 7 sticky regs.
 * IMPORTANT: Caller must invoke runner.resetLutCache() and runner.resetHwShadow() afterwards. */
int vp1902_npu_dfc_sauria_start(const Vp1902NpuDmaPort *port,
                                uint32_t rgb_src_bus_addr,
                                uint32_t nchw_dst_bus_addr,
                                uint32_t width,
                                uint32_t height,
                                uint32_t row_stride_bytes,
                                uint32_t scratch_bus_addr,
                                uint8_t *scratch_host_ptr,
                                uint32_t flags,
                                Vp1902DfcAsyncJob *job);

bool vp1902_npu_dfc_sauria_poll_done(const Vp1902DfcAsyncJob *job);

int vp1902_npu_dfc_sauria_wait(Vp1902DfcAsyncJob *job,
                               vp1902_service_fn service_cb,
                               void *service_user,
                               Vp1902PreprocStats *stats);

int vp1902_npu_dfc_sauria_hwc_to_nchw_int8(const Vp1902NpuDmaPort *port,
                                           uint32_t rgb_src_bus_addr,
                                           uint32_t nchw_dst_bus_addr,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t row_stride_bytes,
                                           uint32_t scratch_bus_addr,
                                           uint8_t *scratch_host_ptr,
                                           uint32_t flags,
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
