#include "Vp1902Preprocess.h"

#include <string.h>

#ifdef FX1_VP1902
#include "fx1_vp1902_memory_map.h"
#include "hal/NpuMmio.h"
#include "uart.h"
#endif

/* VP1902 NPU register offsets from CDC_NPU0_BASE (0x0850_0000):
 *   SAURIA:           0x10000 .. 0x10810 (32x32 INT8 systolic array)
 *   GVU:              0x20000 .. 0x20044 (opcode 2 = GEMM_FUSED, opcode 10 = LUT_DIRECT at +0x44)
 *   Ordinary DMA:     0x30000 .. 0x30030 (IE at +0x04, ISR at +0x0C)
 *   Tensor Sequencer: 0x30080 .. 0x300C0 (HW ref §3.5B; NEVER read +0xC4 TDMA_ID!) */
#define VP1902_DFC_CTRL         0x0000u
#define VP1902_DFC_IE           0x0008u
#define VP1902_DFC_ISR          0x000Cu
#define VP1902_DFC_SHADOW_BASE  0x0010u
#define VP1902_DFC_WORDS_509    113u
#define VP1902_DFC_START_A_OFF  0x0058u
#define VP1902_DFC_V2_START_OFF 0x00A8u
#define VP1902_DFC_ONCHIP_C_ADDR 0x00008000u /* SRAM_A + 32 KiB..72 KiB (< 96 KiB, disjoint from 9,600-B input) */

#define VP1902_SA_OFF           0x10000u
#define VP1902_SA_CTRL          (VP1902_SA_OFF + 0x0000u)
#define VP1902_SA_GIE           (VP1902_SA_OFF + 0x0004u)
#define VP1902_SA_IE            (VP1902_SA_OFF + 0x0008u)
#define VP1902_SA_ISR           (VP1902_SA_OFF + 0x000Cu)

#define VP1902_GVU_OFF          0x20000u
#define VP1902_GVU_CTRL         (VP1902_GVU_OFF + 0x00u)
#define VP1902_GVU_OPCODE       (VP1902_GVU_OFF + 0x04u)
#define VP1902_GVU_LUT_REG      (VP1902_GVU_OFF + 0x08u)
#define VP1902_GVU_GEMM_FUSED   (VP1902_GVU_OFF + 0x0Cu)
#define VP1902_GVU_AGU_DIM0     (VP1902_GVU_OFF + 0x34u)
#define VP1902_GVU_AGU_DIM1     (VP1902_GVU_OFF + 0x38u)
#define VP1902_GVU_AGU_DIM2     (VP1902_GVU_OFF + 0x3Cu)
#define VP1902_GVU_AGU_DIM3     (VP1902_GVU_OFF + 0x40u)
#define VP1902_GVU_LUT_DIRECT   (VP1902_GVU_OFF + 0x44u)
#define VP1902_GVU_OP_GEMM_FUSED 0x00000002u
#define VP1902_GVU_OP_LUT_DIRECT 0x0000000Au
#define VP1902_GVU_LINEAR_DIM0   0x00FF0001u
#define VP1902_GVU_LINEAR_DIM1   0x00030100u

#define VP1902_DMA_OFF          0x30000u
#define VP1902_DMA_CTRL         (VP1902_DMA_OFF + 0x00u)
#define VP1902_DMA_IE           (VP1902_DMA_OFF + 0x04u)
#define VP1902_DMA_ISR          (VP1902_DMA_OFF + 0x0Cu)
#define VP1902_DMA_RADDR        (VP1902_DMA_OFF + 0x10u)
#define VP1902_DMA_WADDR        (VP1902_DMA_OFF + 0x20u)
#define VP1902_DMA_BTT          (VP1902_DMA_OFF + 0x30u)
#define VP1902_DMA1D_MAX_BTT    65536u

#define VP1902_NPU_BUS_SRAMA    0x00000000u /* 96 KiB host-side buffer */
#define VP1902_NPU_BUS_SRAMB    0x00040000u /* 64 KiB host-side buffer */
#define VP1902_NPU_BUS_SRAMC    0x00080000u /* 40 KiB partial sum buffer (320 beats x 128 B) */
#define VP1902_NPU_SRAMB_CAP    65536u
#define VP1902_NPU_BUS_VBANK0   0x00100000u /* 25,600 B = 800 x 32-lane beats */
#define VP1902_NPU_BUS_VBANK1   0x00120000u /* LUT preload source */
#define VP1902_NPU_BUS_VBANK2   0x00140000u /* GVU vector output bank */
#define VP1902_NPU_BUS_SBANK    0x00180000u /* 3 KiB scalar scale/shift bank */
#define VP1902_SBANK_SHIFT_OFF  2456u       /* HW ref §5.2: shifts at SBANK + 0x998 */
#define VP1902_VBANK0_CAP       25600u
#define VP1902_VBANK2_SEG_MAX   64u         /* Errata 1: <= 64 B per GVU-bank read */

#define VP1902_TDMA_BASE        (VP1902_DMA_OFF + 0x80u)
#define VP1902_TDMA_CTRL        (VP1902_TDMA_BASE + 0x00u)
#define VP1902_TDMA_OP          (VP1902_TDMA_BASE + 0x04u)
#define VP1902_TDMA_RADDR       (VP1902_TDMA_BASE + 0x08u)
#define VP1902_TDMA_WADDR       (VP1902_TDMA_BASE + 0x0Cu)
#define VP1902_TDMA_CNT01       (VP1902_TDMA_BASE + 0x10u)
#define VP1902_TDMA_CNT2        (VP1902_TDMA_BASE + 0x14u)
#define VP1902_TDMA_GRP_BYTES   (VP1902_TDMA_BASE + 0x18u)
#define VP1902_TDMA_ROW_BYTES   (VP1902_TDMA_BASE + 0x1Cu)
#define VP1902_TDMA_RS0         (VP1902_TDMA_BASE + 0x20u)
#define VP1902_TDMA_WS0         (VP1902_TDMA_BASE + 0x24u)
#define VP1902_TDMA_RS1         (VP1902_TDMA_BASE + 0x28u)
#define VP1902_TDMA_WS1         (VP1902_TDMA_BASE + 0x2Cu)
#define VP1902_TDMA_RS2         (VP1902_TDMA_BASE + 0x30u)
#define VP1902_TDMA_WS2         (VP1902_TDMA_BASE + 0x34u)
#define VP1902_TDMA_PADL        (VP1902_TDMA_BASE + 0x38u)
#define VP1902_TDMA_PADR        (VP1902_TDMA_BASE + 0x3Cu)
#define VP1902_TDMA_FULL        (VP1902_TDMA_BASE + 0x40u)

#define VP1902_TDMA_DEFAULT_STRIP_ROWS 0u
#define VP1902_TDMA_DEFAULT_POLL_LIMIT 50000000u
#define VP1902_TDMA_POLL_STRIDE        32u
#define VP1902_DMA_POLL_STRIDE         16u

static inline void vp1902_mem_fence(void)
{
#if defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

#ifdef FX1_VP1902
static uint32_t hw_npu_rd(void *u, uint32_t off)
{
    (void)u;
    return fx1_npu_mmio_read32(off);
}
static void hw_npu_wr(void *u, uint32_t off, uint32_t val)
{
    (void)u;
    fx1_npu_mmio_write32(off, val);
}
static void hw_npu_fence(void *u)
{
    (void)u;
    fx1_npu_mmio_fence();
}
static uint32_t hw_npu_cycles(void *u)
{
    (void)u;
    return fx1_cycles();
}

void vp1902_npu_dma_default_port(Vp1902NpuDmaPort *port)
{
    if (!port) return;
    memset(port, 0, sizeof(*port));
    port->npu_read32 = hw_npu_rd;
    port->npu_write32 = hw_npu_wr;
    port->npu_fence = hw_npu_fence;
    port->cycles = hw_npu_cycles;
    port->strip_rows = VP1902_TDMA_DEFAULT_STRIP_ROWS;
    port->poll_limit = VP1902_TDMA_DEFAULT_POLL_LIMIT;
}
#else
void vp1902_npu_dma_default_port(Vp1902NpuDmaPort *port)
{
    if (port) memset(port, 0, sizeof(*port));
}
#endif

static int run_dma1d_burst(const Vp1902NpuDmaPort *port,
                           uint32_t raddr,
                           uint32_t waddr,
                           uint32_t btt,
                           uint32_t poll_limit,
                           uint32_t *total_polls)
{
    while (btt > 0u) {
        const uint32_t chunk = (btt > VP1902_DMA1D_MAX_BTT) ? VP1902_DMA1D_MAX_BTT : btt;
        port->npu_write32(port->user, VP1902_DMA_RADDR, raddr);
        port->npu_write32(port->user, VP1902_DMA_WADDR, waddr);
        port->npu_write32(port->user, VP1902_DMA_BTT,   chunk);
        port->npu_write32(port->user, VP1902_DMA_CTRL,  0x3u);
        bool done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            if ((k & (VP1902_DMA_POLL_STRIDE - 1u)) == 0u || (k + 1u) == poll_limit) {
                if (total_polls) ++(*total_polls);
                if ((port->npu_read32(port->user, VP1902_DMA_ISR) & 0x3u) == 0x3u) {
                    port->npu_write32(port->user, VP1902_DMA_ISR, 0x3u);
                    done = true;
                    break;
                }
            }
        }
        if (!done) return -4;
        raddr += chunk;
        waddr += chunk;
        btt -= chunk;
    }
    return 0;
}

static bool vp1902_ranges_overlap(uint64_t a_begin, uint64_t a_end,
                                  uint64_t b_begin, uint64_t b_end)
{
    return a_begin < b_end && b_begin < a_end;
}

/* Wide 64-bit bounds and disjoint-footprint check per neo_dma_tensor_copy.md:
 *   last_src = RADDR + (W-1)*3 + (H-1)*row_stride + (3-1)*1 + 1 - 1
 *   last_dst = WADDR + 3*H*W - 1
 */
static bool vp1902_check_disjoint_images(uint32_t rgb_src_bus_addr,
                                         uint32_t nchw_dst_bus_addr,
                                         uint32_t width,
                                         uint32_t height,
                                         uint32_t row_stride_bytes)
{
    const uint64_t plane_bytes = (uint64_t)width * (uint64_t)height;
    const uint64_t dst_bytes = plane_bytes * 3u;
    const uint64_t src_span = (uint64_t)(height - 1u) * (uint64_t)row_stride_bytes + (uint64_t)width * 3u;
    const uint64_t src_end = (uint64_t)rgb_src_bus_addr + src_span;
    const uint64_t dst_end = (uint64_t)nchw_dst_bus_addr + dst_bytes;
    const uint64_t limit = UINT64_C(0x100000000);
    if (rgb_src_bus_addr == 0u || nchw_dst_bus_addr == 0u ||
        plane_bytes == 0u || dst_bytes > UINT32_MAX ||
        src_end > limit || dst_end > limit ||
        vp1902_ranges_overlap(rgb_src_bus_addr, src_end, nchw_dst_bus_addr, dst_end)) {
        return false;
    }
    return true;
}

typedef struct {
    uint32_t raddr;
    uint32_t waddr;
    uint32_t n0;
    uint32_t n1;
    uint32_t n2;
    uint32_t row_bytes;
    uint32_t rs0;
    uint32_t ws0;
    uint32_t rs1;
    uint32_t ws1;
    uint32_t rs2;
    uint32_t ws2;
} Vp1902TdmaCopyDesc;

/* Issues one 3D-stride TDMA_OP=0 COPY descriptor strictly following neo_dma_tensor_copy.md:
 *   1. Confirm tensor CTRL[1] (BUSY) is clear; clear any stale sticky DONE (CTRL[2]).
 *   2. Clear stale writer interrupt status (DMA_ISR = 0x2).
 *   3. Program OP=0, bases, counts, segment length, strides, zero padding fields; fence; START (0x1).
 *   4. Poll CTRL & 0x4 (DONE) with CTRL & 0x2 (BUSY) clear; clear DONE (0x2) & DMA_ISR (0x3). */
static int run_tdma_copy_3d(const Vp1902NpuDmaPort *port,
                            const Vp1902TdmaCopyDesc *d,
                            uint32_t poll_limit,
                            uint32_t *total_polls,
                            vp1902_service_fn service_cb,
                            void *service_user)
{
    if (!d || d->n0 == 0u || d->n0 > 0xFFFFu ||
        d->n1 == 0u || d->n1 > 0xFFFFu ||
        d->n2 == 0u || d->n2 > 0xFFFFu ||
        d->row_bytes == 0u) {
        return -2;
    }

    uint32_t ctrl = port->npu_read32(port->user, VP1902_TDMA_CTRL);
    if ((ctrl & 0x2u) != 0u) return -3;
    if ((ctrl & 0x4u) != 0u) {
        port->npu_write32(port->user, VP1902_TDMA_CTRL, 0x2u);
        if (port->npu_fence) port->npu_fence(port->user);
        vp1902_mem_fence();
        if ((port->npu_read32(port->user, VP1902_TDMA_CTRL) & 0x6u) != 0u) return -3;
    }

    port->npu_write32(port->user, VP1902_DMA_ISR,        0x2u);
    port->npu_write32(port->user, VP1902_TDMA_OP,        0u);
    port->npu_write32(port->user, VP1902_TDMA_RADDR,     d->raddr);
    port->npu_write32(port->user, VP1902_TDMA_WADDR,     d->waddr);
    port->npu_write32(port->user, VP1902_TDMA_CNT01,     (d->n0 & 0xFFFFu) | ((d->n1 & 0xFFFFu) << 16));
    port->npu_write32(port->user, VP1902_TDMA_CNT2,      d->n2 & 0xFFFFu);
    port->npu_write32(port->user, VP1902_TDMA_GRP_BYTES, 0u);
    port->npu_write32(port->user, VP1902_TDMA_ROW_BYTES, d->row_bytes);
    port->npu_write32(port->user, VP1902_TDMA_RS0,       d->rs0);
    port->npu_write32(port->user, VP1902_TDMA_WS0,       d->ws0);
    port->npu_write32(port->user, VP1902_TDMA_RS1,       d->rs1);
    port->npu_write32(port->user, VP1902_TDMA_WS1,       d->ws1);
    port->npu_write32(port->user, VP1902_TDMA_RS2,       d->rs2);
    port->npu_write32(port->user, VP1902_TDMA_WS2,       d->ws2);
    port->npu_write32(port->user, VP1902_TDMA_PADL,      0u);
    port->npu_write32(port->user, VP1902_TDMA_PADR,      0u);
    port->npu_write32(port->user, VP1902_TDMA_FULL,      0u);
    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    port->npu_write32(port->user, VP1902_TDMA_CTRL,      0x1u);

    bool done = false;
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if ((k & (VP1902_TDMA_POLL_STRIDE - 1u)) == 0u || (k + 1u) == poll_limit) {
            if (total_polls) ++(*total_polls);
            ctrl = port->npu_read32(port->user, VP1902_TDMA_CTRL);
            if ((ctrl & 0x4u) != 0u && (ctrl & 0x2u) == 0u) {
                done = true;
                break;
            }
        }
        if (service_cb && ((k & 2047u) == 2047u)) {
            service_cb(service_user);
        }
    }
    if (!done) return -3;

    port->npu_write32(port->user, VP1902_TDMA_CTRL, 0x2u);
    port->npu_write32(port->user, VP1902_DMA_ISR,   0x3u);
    return 0;
}

int vp1902_npu_dma_hwc_to_nchw(const Vp1902NpuDmaPort *port,
                               uint32_t rgb_src_bus_addr,
                               uint32_t nchw_dst_bus_addr,
                               uint32_t width,
                               uint32_t height,
                               uint32_t row_stride_bytes,
                               vp1902_service_fn service_cb,
                               void *service_user,
                               Vp1902PreprocStats *stats)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu) {
        return -1;
    }
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    if (row_stride_bytes < min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }

    const uint32_t plane_bytes = width * height;
    uint32_t strip_rows = port->strip_rows ? port->strip_rows : height;
    if (strip_rows > height) strip_rows = height;
    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = port->cycles ? port->cycles(port->user) : 0u;
    uint32_t descs = 0u;
    uint32_t total_polls = 0u;

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    port->npu_write32(port->user, VP1902_DMA_IE, 0u); /* Polling mode */

    for (uint32_t y0 = 0u; y0 < height; y0 += strip_rows) {
        const uint32_t h_cur = (height - y0) < strip_rows ? (height - y0) : strip_rows;
        const Vp1902TdmaCopyDesc desc = {
            rgb_src_bus_addr + y0 * row_stride_bytes,
            nchw_dst_bus_addr + y0 * width,
            width, h_cur, 3u,
            1u,
            3u, 1u,
            row_stride_bytes, width,
            1u, plane_bytes
        };
        if (run_tdma_copy_3d(port, &desc, poll_limit, &total_polls, service_cb, service_user) != 0) {
            return -3;
        }
        ++descs;
        if (service_cb) {
            service_cb(service_user);
        }
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_DMA;
        stats->xor_used_gvu = false;
        stats->dma_cycles = port->cycles ? (port->cycles(port->user) - t0) : 0u;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = descs;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = rgb_src_bus_addr;
        stats->destination_bus_addr = nchw_dst_bus_addr;
        stats->source_bytes = plane_bytes * 3u;
        stats->destination_bytes = plane_bytes * 3u;
        stats->segment_bytes = 1u;
        stats->segment_count = plane_bytes * 3u;
    }
    return 0;
}

int vp1902_npu_dma_sram_hwc_to_nchw(const Vp1902NpuDmaPort *port,
                                    uint32_t rgb_src_bus_addr,
                                    uint32_t nchw_dst_bus_addr,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t row_stride_bytes,
                                    vp1902_service_fn service_cb,
                                    void *service_user,
                                    Vp1902PreprocStats *stats)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu) {
        return -1;
    }
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    if (row_stride_bytes < min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }

    /* Cap each strip to <= 64 KiB so DDR->SRAM_A fits in a single Ordinary DMA burst
     * and transposed NCHW fits inside SRAM_B (64 KiB). For 640x640: 34 rows = 65,280 B -> 19 strips. */
    const uint32_t max_rows_a = VP1902_DMA1D_MAX_BTT / row_stride_bytes;
    const uint32_t max_rows_b = VP1902_NPU_SRAMB_CAP / min_stride;
    uint32_t strip_rows = max_rows_a < max_rows_b ? max_rows_a : max_rows_b;
    if (strip_rows == 0u) return -2;
    if (strip_rows > height) strip_rows = height;

    const uint32_t plane_bytes = width * height;
    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = port->cycles ? port->cycles(port->user) : 0u;
    uint32_t descs = 0u;
    uint32_t total_polls = 0u;

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    port->npu_write32(port->user, VP1902_DMA_IE, 0u); /* Polling mode */

    for (uint32_t y0 = 0u; y0 < height; y0 += strip_rows) {
        const uint32_t h_cur = (height - y0) < strip_rows ? (height - y0) : strip_rows;
        const uint32_t src_bytes = h_cur * row_stride_bytes;
        const uint32_t strip_plane = h_cur * width;

        /* 1. Single <= 64 KiB 128-bit burst: PL DDR4 -> SAURIA SRAM_A. */
        if (run_dma1d_burst(port, rgb_src_bus_addr + y0 * row_stride_bytes,
                            VP1902_NPU_BUS_SRAMA, src_bytes, poll_limit, &total_polls) != 0) {
            return -3;
        }
        ++descs;

        /* 2. On-chip 3D-stride TDMA_OP=0 COPY: SRAM_A (HWC) -> SRAM_B (NCHW), zero PL DDR4 traffic. */
        const Vp1902TdmaCopyDesc xpose = {
            VP1902_NPU_BUS_SRAMA,
            VP1902_NPU_BUS_SRAMB,
            width, h_cur, 3u,
            1u,
            3u, 1u,
            row_stride_bytes, width,
            1u, strip_plane
        };
        if (run_tdma_copy_3d(port, &xpose, poll_limit, &total_polls, service_cb, service_user) != 0) {
            return -3;
        }
        ++descs;

        /* 3. Single 3-plane 3D-stride TDMA_OP=0 COPY: SRAM_B -> PL DDR4 (3 full AXI bursts). */
        const Vp1902TdmaCopyDesc wb = {
            VP1902_NPU_BUS_SRAMB,
            nchw_dst_bus_addr + y0 * width,
            1u, 1u, 3u,
            strip_plane,
            0u, 0u,
            0u, 0u,
            strip_plane, plane_bytes
        };
        if (run_tdma_copy_3d(port, &wb, poll_limit, &total_polls, service_cb, service_user) != 0) {
            return -3;
        }
        ++descs;
        if (service_cb) service_cb(service_user);
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_SRAM;
        stats->xor_used_gvu = false;
        stats->dma_cycles = port->cycles ? (port->cycles(port->user) - t0) : 0u;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = descs;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = rgb_src_bus_addr;
        stats->destination_bus_addr = nchw_dst_bus_addr;
        stats->source_bytes = plane_bytes * 3u;
        stats->destination_bytes = plane_bytes * 3u;
        stats->segment_bytes = 1u;
        stats->segment_count = plane_bytes * 3u;
    }
    return 0;
}

static void fill_identity_lut256(uint8_t *lut_ptr)
{
    if (((uintptr_t)lut_ptr & 3u) == 0u) {
        uint32_t *w = (uint32_t *)(void *)lut_ptr;
        for (uint32_t i = 0u; i < 64u; ++i) {
            const uint32_t b = i << 2;
            w[i] = b | ((b + 1u) << 8) | ((b + 2u) << 16) | ((b + 3u) << 24);
        }
    } else {
        for (uint32_t i = 0u; i < 256u; ++i) {
            lut_ptr[i] = (uint8_t)i;
        }
    }
}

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
                                         Vp1902PreprocStats *stats)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu ||
        lut_scratch_bus_addr == 0u) {
        return -1;
    }
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    if (row_stride_bytes < min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }

    /* Per-channel GVU LUT_DIRECT processes strip_plane = h_cur * width bytes (must be a multiple of 32 B). */
    uint32_t row_align = 32u;
    uint32_t tmp_w = width;
    while ((row_align > 1u) && ((tmp_w & 1u) == 0u)) {
        row_align >>= 1;
        tmp_w >>= 1;
    }
    if ((height % row_align) != 0u) return -2;

    /* Max strip rows bounded by:
     *   - 64 KiB single Ordinary DMA burst DDR -> SRAM_A (65,536 / 1920 = 34 rows for 640x640)
     *   - 64 KiB SRAM_B capacity (65,536 / 1920 = 34 rows)
     *   - 25,600 B VBANK0 capacity per single channel plane (25,600 / 640 = 40 rows)
     * -> 34 rows/strip (19 strips for 640x640: 18 x 34 + 28; 1 strip for 64x64). */
    const uint32_t max_rows_a = VP1902_DMA1D_MAX_BTT / row_stride_bytes;
    const uint32_t max_rows_b = VP1902_NPU_SRAMB_CAP / min_stride;
    const uint32_t max_rows_v = VP1902_VBANK0_CAP / width;
    uint32_t strip_rows = max_rows_a < max_rows_b ? max_rows_a : max_rows_b;
    if (max_rows_v < strip_rows) strip_rows = max_rows_v;
    strip_rows = (strip_rows / row_align) * row_align;
    if (strip_rows == 0u) return -2;
    if (strip_rows > height) strip_rows = height;

#ifdef FX1_VP1902
    uint8_t *lut_ptr = lut_scratch_host_ptr
        ? lut_scratch_host_ptr
        : (uint8_t *)(uintptr_t)lut_scratch_bus_addr;
#else
    uint8_t *lut_ptr = lut_scratch_host_ptr;
    if (!lut_ptr) return -1;
#endif

    const uint32_t plane_bytes = width * height;
    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = port->cycles ? port->cycles(port->user) : 0u;
    uint32_t descs = 0u;
    uint32_t total_polls = 0u;

    fill_identity_lut256(lut_ptr);
    vp1902_mem_fence();
    if (port->npu_fence) port->npu_fence(port->user);
    port->npu_write32(port->user, VP1902_DMA_IE, 0u); /* Polling mode */

    /* Load 256-B identity LUT once into GVU VBANK1 (0x0012_0000). */
    if (run_dma1d_burst(port, lut_scratch_bus_addr, VP1902_NPU_BUS_VBANK1,
                        256u, poll_limit, &total_polls) != 0) {
        return -3;
    }
    ++descs;

    port->npu_write32(port->user, VP1902_GVU_AGU_DIM0, VP1902_GVU_LINEAR_DIM0);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM1, VP1902_GVU_LINEAR_DIM1);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM2, 0u);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM3, 0u);

    for (uint32_t y0 = 0u; y0 < height; y0 += strip_rows) {
        const uint32_t h_cur = (height - y0) < strip_rows ? (height - y0) : strip_rows;
        const uint32_t src_bytes = h_cur * row_stride_bytes;
        const uint32_t strip_plane = h_cur * width;

        /* 1. Single <= 64 KiB 128-bit burst: PL DDR4 -> SAURIA SRAM_A. */
        if (run_dma1d_burst(port, rgb_src_bus_addr + y0 * row_stride_bytes,
                            VP1902_NPU_BUS_SRAMA, src_bytes, poll_limit, &total_polls) != 0) {
            return -4;
        }
        ++descs;

        /* 2. On-chip 3D-stride TDMA_OP=0 COPY: SRAM_A (HWC) -> SRAM_B (NCHW), zero PL DDR4 traffic. */
        const Vp1902TdmaCopyDesc xpose = {
            VP1902_NPU_BUS_SRAMA,
            VP1902_NPU_BUS_SRAMB,
            width, h_cur, 3u,
            1u,
            3u, 1u,
            row_stride_bytes, width,
            1u, strip_plane
        };
        if (run_tdma_copy_3d(port, &xpose, poll_limit, &total_polls, service_cb, service_user) != 0) {
            return -5;
        }
        ++descs;

        /* 3. Per-channel on-chip GVU LUT_DIRECT (^0x80) -> SRAM_A (SRAM_A is dead after Step 2).
         *    Staging VBANK2 64-B Errata-1 segments into on-chip SRAM_A avoids 19,200 64-B PL DDR4
         *    write-response stalls and lets Step 4 stream 21,760-B full AXI bursts to PL DDR4! */
        const uint32_t n64 = strip_plane / VP1902_VBANK2_SEG_MAX;
        const uint32_t done64 = n64 * VP1902_VBANK2_SEG_MAX;
        for (uint32_t c = 0u; c < 3u; ++c) {
            const uint32_t ch_off = c * strip_plane;

            /* 3a. On-chip 128-bit burst: SRAM_B[c] -> GVU VBANK0. */
            if (run_dma1d_burst(port, VP1902_NPU_BUS_SRAMB + ch_off, VP1902_NPU_BUS_VBANK0,
                                strip_plane, poll_limit, &total_polls) != 0) {
                return -6;
            }
            ++descs;

            /* 3b. On-chip GVU LUT_DIRECT (opcode 10): VBANK0 -> VBANK2 (^0x80 bit-exact). */
            port->npu_write32(port->user, VP1902_GVU_OPCODE,     VP1902_GVU_OP_LUT_DIRECT);
            port->npu_write32(port->user, VP1902_GVU_LUT_DIRECT, strip_plane >> 5);
            port->npu_write32(port->user, VP1902_GVU_LUT_REG,    0x1u);
            port->npu_write32(port->user, VP1902_GVU_CTRL,       0x1u);

            bool gvu_done = false;
            for (uint32_t k = 0u; k < poll_limit; ++k) {
                ++total_polls;
                if ((port->npu_read32(port->user, VP1902_GVU_CTRL) & 0x2u) == 0x2u) {
                    gvu_done = true;
                    break;
                }
            }
            port->npu_write32(port->user, VP1902_GVU_CTRL, 0xCu);
            if (!gvu_done) return -7;

            /* 3c. On-chip 64-B Errata-1-safe TDMA_OP=0 COPY: VBANK2 -> SRAM_A[c]. */
            if (n64 > 0u) {
                const Vp1902TdmaCopyDesc v2s = {
                    VP1902_NPU_BUS_VBANK2,
                    VP1902_NPU_BUS_SRAMA + ch_off,
                    n64, 1u, 1u,
                    VP1902_VBANK2_SEG_MAX,
                    VP1902_VBANK2_SEG_MAX, VP1902_VBANK2_SEG_MAX,
                    0u, 0u,
                    0u, 0u
                };
                if (run_tdma_copy_3d(port, &v2s, poll_limit, &total_polls, NULL, NULL) != 0) {
                    return -8;
                }
                ++descs;
            }
            if (strip_plane > done64) {
                if (run_dma1d_burst(port, VP1902_NPU_BUS_VBANK2 + done64,
                                    VP1902_NPU_BUS_SRAMA + ch_off + done64,
                                    strip_plane - done64, poll_limit, &total_polls) != 0) {
                    return -9;
                }
                ++descs;
            }
        }

        /* 4. Single 3-plane 3D-stride TDMA_OP=0 COPY: SRAM_A -> PL DDR4 (21,760 B full AXI bursts!). */
        const Vp1902TdmaCopyDesc wb = {
            VP1902_NPU_BUS_SRAMA,
            nchw_dst_bus_addr + y0 * width,
            1u, 1u, 3u,
            strip_plane,
            0u, 0u,
            0u, 0u,
            strip_plane, plane_bytes
        };
        if (run_tdma_copy_3d(port, &wb, poll_limit, &total_polls, service_cb, service_user) != 0) {
            return -10;
        }
        ++descs;
        if (service_cb) service_cb(service_user);
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_SRAM_GVU;
        stats->xor_used_gvu = true;
        stats->dma_cycles = port->cycles ? (port->cycles(port->user) - t0) : 0u;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = descs;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = rgb_src_bus_addr;
        stats->destination_bus_addr = nchw_dst_bus_addr;
        stats->source_bytes = plane_bytes * 3u;
        stats->destination_bytes = plane_bytes * 3u;
        stats->segment_bytes = 1u;
        stats->segment_count = plane_bytes * 3u;
    }
    return 0;
}

static void sauria_pack_field(uint32_t words[29], uint32_t *bit_pos, uint32_t val, uint32_t width)
{
    uint32_t pos = *bit_pos;
    uint32_t rem = width;
    uint32_t v = val;
    while (rem > 0u) {
        const uint32_t wi = pos >> 5;
        const uint32_t bo = pos & 31u;
        const uint32_t take = (32u - bo) < rem ? (32u - bo) : rem;
        const uint32_t mask = (take == 32u) ? 0xFFFFFFFFu : ((1u << take) - 1u);
        words[wi] |= (v & mask) << bo;
        v >>= take;
        pos += take;
        rem -= take;
    }
    *bit_pos = pos;
}

typedef struct {
    uint32_t regs[16];
    bool valid;
} Vp1902TdmaShadow;

static inline void fast_npu_wr(const Vp1902NpuDmaPort *port, bool direct_hw, uint32_t off, uint32_t val)
{
#ifdef FX1_VP1902
    if (__builtin_expect(direct_hw, 1)) {
        fx1_npu_mmio_write32(off, val);
        return;
    }
#else
    (void)direct_hw;
#endif
    port->npu_write32(port->user, off, val);
}

static inline uint32_t fast_npu_rd(const Vp1902NpuDmaPort *port, bool direct_hw, uint32_t off)
{
#ifdef FX1_VP1902
    if (__builtin_expect(direct_hw, 1)) {
        return fx1_npu_mmio_read32(off);
    }
#else
    (void)direct_hw;
#endif
    return port->npu_read32(port->user, off);
}

static inline uint32_t fast_cycles(const Vp1902NpuDmaPort *port, bool direct_hw)
{
#ifdef FX1_VP1902
    if (__builtin_expect(direct_hw, 1)) {
        return fx1_cycles();
    }
#else
    (void)direct_hw;
#endif
    return port->cycles ? port->cycles(port->user) : 0u;
}

static inline void fast_poll_backoff(void)
{
#if defined(__riscv) && defined(FX1_VP1902)
    uint32_t cnt = 12u;
    __asm__ volatile("1: addi %0, %0, -1; bnez %0, 1b" : "+r"(cnt) ::);
#endif
}

/* Non-blocking launch + deferred sync for 1-D DMA (<= 64 KiB): enables true 3-engine
 * asynchronous overlap where DMA_1D prefetches tile[t+1] into DMA-side SRAM_A while CVA6
 * concurrently completes tile[t] GVU DONE / SA_ISR / GVU_CTRL=0x4 / SA_CTRL READY! */
static inline void launch_dma1d_async(const Vp1902NpuDmaPort *port,
                                      bool direct_hw,
                                      uint32_t raddr,
                                      uint32_t waddr,
                                      uint32_t chunk)
{
    fast_npu_wr(port, direct_hw, VP1902_DMA_RADDR, raddr);
    fast_npu_wr(port, direct_hw, VP1902_DMA_WADDR, waddr);
    fast_npu_wr(port, direct_hw, VP1902_DMA_BTT,   chunk);
    fast_npu_wr(port, direct_hw, VP1902_DMA_CTRL,  0x3u);
}

static int wait_dma1d_async(const Vp1902NpuDmaPort *port,
                            bool direct_hw,
                            uint32_t poll_limit,
                            uint32_t *total_polls)
{
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if (total_polls) ++(*total_polls);
        if ((fast_npu_rd(port, direct_hw, VP1902_DMA_ISR) & 0x3u) == 0x3u) {
            fast_npu_wr(port, direct_hw, VP1902_DMA_ISR, 0x3u);
            return 0;
        }
        fast_poll_backoff();
    }
    return -4;
}

/* Fast inline-MMIO 1-D DMA burst for tight SAURIA+GVU pipeline (with light ALU backoff on miss). */
static int run_dma1d_burst_fast(const Vp1902NpuDmaPort *port,
                                bool direct_hw,
                                uint32_t raddr,
                                uint32_t waddr,
                                uint32_t btt,
                                uint32_t poll_limit,
                                uint32_t *total_polls)
{
    while (btt > 0u) {
        const uint32_t chunk = (btt > VP1902_DMA1D_MAX_BTT) ? VP1902_DMA1D_MAX_BTT : btt;
        launch_dma1d_async(port, direct_hw, raddr, waddr, chunk);
        if (wait_dma1d_async(port, direct_hw, poll_limit, total_polls) != 0) return -4;
        raddr += chunk;
        waddr += chunk;
        btt -= chunk;
    }
    return 0;
}

static int run_dma1d_zero_fast(const Vp1902NpuDmaPort *port,
                               bool direct_hw,
                               uint32_t waddr,
                               uint32_t btt,
                               uint32_t poll_limit,
                               uint32_t *total_polls)
{
    while (btt > 0u) {
        const uint32_t chunk = (btt > VP1902_DMA1D_MAX_BTT) ? VP1902_DMA1D_MAX_BTT : btt;
        fast_npu_wr(port, direct_hw, VP1902_DMA_WADDR, waddr);
        fast_npu_wr(port, direct_hw, VP1902_DMA_BTT,   chunk);
        fast_npu_wr(port, direct_hw, VP1902_DMA_CTRL,  0x102u);
        bool done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            if (total_polls) ++(*total_polls);
            if ((fast_npu_rd(port, direct_hw, VP1902_DMA_ISR) & 0x2u) == 0x2u) {
                fast_npu_wr(port, direct_hw, VP1902_DMA_ISR, 0x3u);
                done = true;
                break;
            }
            fast_poll_backoff();
        }
        if (!done) return -4;
        waddr += chunk;
        btt -= chunk;
    }
    return 0;
}

/* Ultra-fast 1-register-update TDMA launch (ONLY TDMA_WADDR changes between consecutive direct tiles!). */
static int run_tdma_relaunch_waddr(const Vp1902NpuDmaPort *port,
                                   bool direct_hw,
                                   uint32_t waddr,
                                   Vp1902TdmaShadow *shadow,
                                   uint32_t poll_limit,
                                   uint32_t *total_polls)
{
    fast_npu_wr(port, direct_hw, VP1902_TDMA_WADDR, waddr);
    if (shadow) shadow->regs[2] = waddr;
    fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x1u);

    bool done = false;
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if (total_polls) ++(*total_polls);
        const uint32_t ctrl = fast_npu_rd(port, direct_hw, VP1902_TDMA_CTRL);
        if ((ctrl & 0x4u) != 0u && (ctrl & 0x2u) == 0u) {
            done = true;
            break;
        }
        fast_poll_backoff();
    }
    if (!done) return -3;

    fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x2u);
    fast_npu_wr(port, direct_hw, VP1902_DMA_ISR,   0x3u);
    return 0;
}

/* Shadow-cached, inline-MMIO 3D-stride TDMA_OP=0 COPY for tight SAURIA+GVU pipeline:
 *   - First call (!shadow->valid) checks BUSY/DONE and clears stale DMA_ISR per neo_dma_tensor_copy.md.
 *   - Subsequent calls skip the redundant pre-check read and write only modified descriptor words. */
static int run_tdma_copy_3d_cached(const Vp1902NpuDmaPort *port,
                                   bool direct_hw,
                                   const Vp1902TdmaCopyDesc *d,
                                   Vp1902TdmaShadow *shadow,
                                   uint32_t poll_limit,
                                   uint32_t *total_polls,
                                   vp1902_service_fn service_cb,
                                   void *service_user)
{
    if (!d || d->n0 == 0u || d->n0 > 0xFFFFu ||
        d->n1 == 0u || d->n1 > 0xFFFFu ||
        d->n2 == 0u || d->n2 > 0xFFFFu ||
        d->row_bytes == 0u) {
        return -2;
    }

    uint32_t ctrl = 0u;
    if (!shadow || !shadow->valid) {
        ctrl = fast_npu_rd(port, direct_hw, VP1902_TDMA_CTRL);
        if ((ctrl & 0x2u) != 0u) return -3;
        if ((ctrl & 0x4u) != 0u) {
            fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x2u);
            if ((fast_npu_rd(port, direct_hw, VP1902_TDMA_CTRL) & 0x6u) != 0u) return -3;
        }
        fast_npu_wr(port, direct_hw, VP1902_DMA_ISR, 0x2u);
    }

    const uint32_t regs[16] = {
        0u,
        d->raddr,
        d->waddr,
        (d->n0 & 0xFFFFu) | ((d->n1 & 0xFFFFu) << 16),
        d->n2 & 0xFFFFu,
        0u,
        d->row_bytes,
        d->rs0,
        d->ws0,
        d->rs1,
        d->ws1,
        d->rs2,
        d->ws2,
        0u,
        0u,
        0u
    };

    for (uint32_t k = 0u; k < 16u; ++k) {
        if (!shadow || !shadow->valid || shadow->regs[k] != regs[k]) {
            fast_npu_wr(port, direct_hw, VP1902_TDMA_OP + 4u * k, regs[k]);
            if (shadow) shadow->regs[k] = regs[k];
        }
    }
    if (shadow) shadow->valid = true;
    fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x1u);

    bool done = false;
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if (total_polls) ++(*total_polls);
        ctrl = fast_npu_rd(port, direct_hw, VP1902_TDMA_CTRL);
        if ((ctrl & 0x4u) != 0u && (ctrl & 0x2u) == 0u) {
            done = true;
            break;
        }
        if (service_cb && ((k & 1023u) == 1023u)) {
            service_cb(service_user);
        }
        fast_poll_backoff();
    }
    if (!done) return -3;

    fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x2u);
    fast_npu_wr(port, direct_hw, VP1902_DMA_ISR,   0x3u);
    return 0;
}

/* Resolves requested on-chip VBANK2->SRAM_B segment length tier to an exact 64-B-aligned
 * divisor of tile_px (minimum 64 B). */
static uint32_t resolve_vbank2_seg_bytes(uint32_t flags, uint32_t tile_px)
{
    static const uint32_t kTargets[6] = {64u, 128u, 320u, 640u, 1600u, 0xFFFFFFFFu};
    uint32_t tier = (flags & VP1902_SAURIA_FLAG_VBANK2_MASK) >> VP1902_SAURIA_FLAG_VBANK2_SHIFT;
    if (tier > 5u) tier = 5u;
    uint32_t target = kTargets[tier];
    if (target >= tile_px) return tile_px;
    /* Find largest multiple-of-64 divisor of tile_px <= target. */
    for (uint32_t cand = target & ~63u; cand >= 64u; cand -= 64u) {
        if ((tile_px % cand) == 0u) return cand;
    }
    return VP1902_VBANK2_SEG_MAX;
}

/* Encodes the exact 29 SAURIA rev-2 configuration words (libsauria_cfg.h / sauria.py) for:
 *   B_w=3, B_h=1, d=1, s=3, c_til=c_in, k_til=3*c_in, h_til=1, w_til=w_sub (multiple of 32),
 *   X_used=3*c_in (<=30), Y_used=32, preload_en (0 or 1), stream=1, cin_last=1, oc_last=0. */
static void encode_sauria_hwc_1x3_s3(uint32_t c_in, uint32_t w_sub, bool preload_en, uint32_t words[29])
{
    memset(words, 0, 29u * sizeof(uint32_t));
    const uint32_t k_til = c_in * 3u;
    const uint32_t n_ctx = w_sub >> 5;
    const uint32_t a_w = w_sub * 3u;
    const uint32_t cols_active = ((1u << k_til) - 1u) << (32u - k_til);
    uint32_t pos = 0u;

    /* CON bank (2 words: 0x0200..0x0204) */
    sauria_pack_field(words, &pos, 3u * c_in - 1u, 18u); /* INCNTLIM = 3*1*c_in - 1 */
    sauria_pack_field(words, &pos, 1u,             15u); /* ACT_REPS = cdiv(k_til, k_til) */
    sauria_pack_field(words, &pos, n_ctx,          15u); /* WEI_REPS = cdiv(w_sub, 32) * 1 */
    sauria_pack_field(words, &pos, 0u,              2u); /* THRES */
    pos = (pos + 31u) & ~31u;

    /* ACT bank (17 words: 0x0400..0x0440) */
    sauria_pack_field(words, &pos, 129u,        18u); /* XLIM = (1+31*3)+3+1-1+32 */
    sauria_pack_field(words, &pos, 32u,         18u); /* XSTEP = SRAMA_N */
    sauria_pack_field(words, &pos, a_w,         18u); /* YLIM = A_w * 1 */
    sauria_pack_field(words, &pos, a_w,         18u); /* YSTEP = A_w * 1 */
    sauria_pack_field(words, &pos, a_w * c_in,  18u); /* CHLIM = A_w * 1 * c_in */
    sauria_pack_field(words, &pos, a_w,         18u); /* CHSTEP = A_w * 1 */
    sauria_pack_field(words, &pos, a_w,         18u); /* TIL_XLIM = n_ctx * 96 */
    sauria_pack_field(words, &pos, 96u,         18u); /* TIL_XSTEP = 32 * 3 */
    sauria_pack_field(words, &pos, a_w * 3u,    18u); /* TIL_YLIM = 1 * (A_w * 3) */
    sauria_pack_field(words, &pos, a_w * 3u,    18u); /* TIL_YSTEP = A_w * 3 */
    sauria_pack_field(words, &pos, 0u,          32u); /* DIL_PAT[31:0] */
    sauria_pack_field(words, &pos, 0xE0000000u, 32u); /* DIL_PAT[63:32] (B_w=3, d=1) */
    sauria_pack_field(words, &pos, 0xFFFFFFFFu, 32u); /* ROWS_ACTIVE (bitrev of 32 ones) */
    for (uint32_t y = 0u; y < 32u; ++y) {
        sauria_pack_field(words, &pos, y * 3u, 8u);   /* PER_ROW_OFF[y] = y * stride */
    }
    pos = (pos + 31u) & ~31u;

    /* WEI bank (5 words: 0x0600..0x0610) */
    sauria_pack_field(words, &pos, k_til * 3u * c_in, 17u); /* WLIM = k_til * 3 * 1 * c_in */
    sauria_pack_field(words, &pos, k_til,             17u); /* WSTEP = k_til */
    sauria_pack_field(words, &pos, 33u,               17u); /* KLIM = SRAMB_N + 1 */
    sauria_pack_field(words, &pos, 32u,               17u); /* KSTEP = SRAMB_N */
    sauria_pack_field(words, &pos, k_til,             17u); /* TIL_KLIM = k_til */
    sauria_pack_field(words, &pos, k_til,             17u); /* TIL_KSTEP = X_used */
    sauria_pack_field(words, &pos, cols_active,       32u); /* COLS_ACTIVE */
    sauria_pack_field(words, &pos, 0u,                 1u); /* WALIGNED = 0 */
    pos = (pos + 31u) & ~31u;

    /* OUT bank (5 words: 0x0800..0x0810) */
    const uint32_t ck_total = w_sub * k_til;
    sauria_pack_field(words, &pos, n_ctx,            15u); /* NCONTEXTS */
    sauria_pack_field(words, &pos, 64u,              15u); /* CXLIM = Y_used + SRAMC_N */
    sauria_pack_field(words, &pos, 32u,              15u); /* CXSTEP = SRAMC_N */
    sauria_pack_field(words, &pos, ck_total,         15u); /* CKLIM = w_sub * 1 * k_til */
    sauria_pack_field(words, &pos, w_sub,            15u); /* CKSTEP = w_sub */
    sauria_pack_field(words, &pos, w_sub,            15u); /* TIL_CYLIM = w_sub */
    sauria_pack_field(words, &pos, 32u,              15u); /* TIL_CYSTEP = Y_used */
    sauria_pack_field(words, &pos, ck_total,         15u); /* TIL_CKLIM = w_sub * k_til */
    sauria_pack_field(words, &pos, ck_total,         15u); /* TIL_CKSTEP = w_sub * k_til */
    sauria_pack_field(words, &pos, 32u - k_til,       8u); /* INACTIVE_COLS = 32 - X_used */
    sauria_pack_field(words, &pos, preload_en ? 1u : 0u, 1u); /* PRELOAD_EN */
    /* OUT4 bits [17]=psum_stream_en, [18]=cin_last, [19]=oc_tile_last(0 on VP1902). */
    words[28] |= (1u << 17) | (1u << 18);
}

static void write_sauria_cfg_words(const Vp1902NpuDmaPort *port, bool direct_hw, const uint32_t words[29])
{
    static const uint16_t kBase[4] = {0x0200u, 0x0400u, 0x0600u, 0x0800u};
    static const uint8_t  kCnt[4]  = {2u, 17u, 5u, 5u};
    uint32_t q = 0u;
    for (uint32_t r = 0u; r < 4u; ++r) {
        for (uint32_t j = 0u; j < kCnt[r]; ++j, ++q) {
            fast_npu_wr(port, direct_hw, VP1902_SA_OFF + (uint32_t)kBase[r] + 4u * j, words[q]);
        }
    }
}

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
                                              Vp1902PreprocStats *stats)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu ||
        scratch_bus_addr == 0u) {
        return -1;
    }
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    if (row_stride_bytes != min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }
    const uint32_t plane_bytes = width * height;
    if ((plane_bytes & 31u) != 0u) return -2;

#ifdef FX1_VP1902
    const bool direct_hw = (port->npu_read32 == hw_npu_rd &&
                            port->npu_write32 == hw_npu_wr &&
                            port->cycles == hw_npu_cycles);
#else
    const bool direct_hw = false;
#endif

    /* Select maximum-utilization systolic geometry (30/32 cols for 640x640/160x40, 24/32 cols for 64x64):
     *   - 640x640 (409,600 px): c_in=10, w_sub=320 -> tile_px=3200 (10 ctx x 30 ch = 300 beats, 128 tiles)
     *   - 64x64   (  4,096 px): c_in=8,  w_sub=256 -> tile_px=2048 ( 8 ctx x 24 ch = 192 beats,   2 tiles)
     *   - Generic (32-aligned): c_in=1,  w_sub=largest divisor <= 3392 -> k_til=3 */
    uint32_t c_in = 1u;
    uint32_t w_sub = 32u;
    if ((plane_bytes % 3200u) == 0u) {
        c_in = 10u;
        w_sub = 320u;
    } else if ((plane_bytes % 2048u) == 0u) {
        c_in = 8u;
        w_sub = 256u;
    } else {
        c_in = 1u;
        w_sub = 32u;
        const uint32_t max_w = (plane_bytes < 3392u) ? plane_bytes : 3392u;
        for (uint32_t cand = max_w & ~31u; cand >= 32u; cand -= 32u) {
            if ((plane_bytes % cand) == 0u) {
                w_sub = cand;
                break;
            }
        }
    }

    const uint32_t k_til = c_in * 3u;
    const uint32_t n_ctx = w_sub >> 5;
    const uint32_t tile_px = c_in * w_sub;
    const uint32_t tile_bytes = tile_px * 3u;
    const uint32_t n_beats = n_ctx * k_til;
    const uint32_t n_tiles = plane_bytes / tile_px;
    const bool use_preload = ((flags & VP1902_SAURIA_FLAG_NO_PRELOAD) == 0u);
    const bool agu_scatter = ((flags & VP1902_SAURIA_FLAG_AGU_SCATTER) != 0u) &&
                             ((tile_px & 63u) == 0u) && (k_til <= 256u) && (n_ctx <= 256u);
    const bool use_pingpong = ((flags & VP1902_SAURIA_FLAG_PINGPONG) != 0u) && (n_tiles >= 2u);
    const bool vbank2_direct = agu_scatter && ((flags & VP1902_SAURIA_FLAG_VBANK2_DIRECT) != 0u);
    const uint32_t vbank2_seg = agu_scatter ? resolve_vbank2_seg_bytes(flags, tile_px) : 32u;

#ifdef FX1_VP1902
    uint8_t *scratch_ptr = scratch_host_ptr
        ? scratch_host_ptr
        : (uint8_t *)(uintptr_t)scratch_bus_addr;
#else
    uint8_t *scratch_ptr = scratch_host_ptr;
    if (!scratch_ptr) return -1;
#endif

    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = fast_cycles(port, direct_hw);
    uint32_t descs = 0u;
    uint32_t total_polls = 0u;
    uint32_t compute_wait_cycles = 0u;
    uint32_t vbank2_cycles = 0u;
    uint32_t ddr_io_cycles = 0u;

    /* One-time setup data in <= 4 KiB PL DDR4 scratch (total <= 2,880 B):
     *   +0x000 (256 B):  identity ACT LUT [0..255] -> ACT_LUT[int8(x)+128] = x ^ 0x80
     *   +0x100 (<=928 B): identity weights I_{k_til} [c_in][tap=3][k=3*c_in] (padded to 32 B)
     *   +0x500 (1280 B): n_beats x Q30 scale = 0x40000000 (exact 1.0)
     *   +0xA00 (320 B):  n_beats x shift = 30 */
    const uint32_t off_lut    = 0x000u;
    const uint32_t off_wei    = 0x100u;
    const uint32_t off_scales = 0x500u;
    const uint32_t off_shifts = 0xA00u;
    const uint32_t wei_raw    = c_in * 3u * k_til;
    const uint32_t wei_bytes  = (wei_raw + 31u) & ~31u;

    bool need_fill_scratch = true;
#ifdef FX1_VP1902
    static uint32_t s_cached_scratch_bus = 0u;
    static uint32_t s_cached_c_in = 0u;
    static uint32_t s_cached_w_sub = 0u;
    if (direct_hw &&
        s_cached_scratch_bus == scratch_bus_addr &&
        s_cached_c_in == c_in &&
        s_cached_w_sub == w_sub &&
        (((uintptr_t)scratch_ptr & 3u) == 0u)) {
        const volatile uint32_t *sw = (const volatile uint32_t *)(const void *)scratch_ptr;
        if (sw[(off_lut + 252u) >> 2] == 0xFFFEFDFCu &&
            sw[off_wei >> 2] == 0x00000001u &&
            sw[off_scales >> 2] == 0x40000000u &&
            sw[off_shifts >> 2] == 0x1E1E1E1Eu) {
            need_fill_scratch = false;
        }
    }
#endif
    if (need_fill_scratch) {
        if (((uintptr_t)scratch_ptr & 3u) == 0u) {
            uint32_t *w_lut = (uint32_t *)(void *)(scratch_ptr + off_lut);
            for (uint32_t q = 0u; q < 64u; ++q) {
                const uint32_t b = q * 4u;
                w_lut[q] = b | ((b + 1u) << 8) | ((b + 2u) << 16) | ((b + 3u) << 24);
            }
            uint32_t *w_wei = (uint32_t *)(void *)(scratch_ptr + off_wei);
            for (uint32_t q = 0u; q < (wei_bytes >> 2); ++q) w_wei[q] = 0u;
            for (uint32_t ci = 0u; ci < c_in; ++ci) {
                for (uint32_t tap = 0u; tap < 3u; ++tap) {
                    const uint32_t k = tap * c_in + ci;
                    scratch_ptr[off_wei + (ci * 3u + tap) * k_til + k] = 1u;
                }
            }
            uint32_t *w_sc = (uint32_t *)(void *)(scratch_ptr + off_scales);
            for (uint32_t i = 0u; i < n_beats; ++i) w_sc[i] = 0x40000000u;
            uint32_t *w_sh = (uint32_t *)(void *)(scratch_ptr + off_shifts);
            const uint32_t sh_words = (n_beats + 3u) >> 2;
            for (uint32_t q = 0u; q < sh_words; ++q) w_sh[q] = 0x1E1E1E1Eu;
        } else {
            fill_identity_lut256(scratch_ptr + off_lut);
            memset(scratch_ptr + off_wei, 0, wei_bytes);
            for (uint32_t ci = 0u; ci < c_in; ++ci) {
                for (uint32_t tap = 0u; tap < 3u; ++tap) {
                    const uint32_t k = tap * c_in + ci;
                    scratch_ptr[off_wei + (ci * 3u + tap) * k_til + k] = 1u;
                }
            }
            for (uint32_t i = 0u; i < n_beats; ++i) {
                const uint32_t off = off_scales + 4u * i;
                scratch_ptr[off + 0u] = 0x00u;
                scratch_ptr[off + 1u] = 0x00u;
                scratch_ptr[off + 2u] = 0x00u;
                scratch_ptr[off + 3u] = 0x40u;
                scratch_ptr[off_shifts + i] = 30u;
            }
        }
        vp1902_mem_fence();
        if (port->npu_fence) port->npu_fence(port->user);
#ifdef FX1_VP1902
        if (direct_hw) {
            s_cached_scratch_bus = scratch_bus_addr;
            s_cached_c_in = c_in;
            s_cached_w_sub = w_sub;
        }
#endif
    }

    fast_npu_wr(port, direct_hw, VP1902_DMA_IE, 0u);
    fast_npu_wr(port, direct_hw, VP1902_SA_GIE, 1u);
    fast_npu_wr(port, direct_hw, VP1902_SA_IE,  1u);

    /* Load LUT -> VBANK1 and scales/shifts -> SBANK.
     * In PINGPONG mode, populate BOTH SBANK & VBANK1 ping-pong halves once at init. */
    if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_lut, VP1902_NPU_BUS_VBANK1,
                             256u, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_scales, VP1902_NPU_BUS_SBANK,
                             n_beats * 4u, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_shifts, VP1902_NPU_BUS_SBANK + VP1902_SBANK_SHIFT_OFF,
                             n_beats, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (use_pingpong) {
        fast_npu_wr(port, direct_hw, VP1902_GVU_CTRL, 0x8u);
        if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_lut, VP1902_NPU_BUS_VBANK1,
                                 256u, poll_limit, &total_polls) != 0) return -3;
        ++descs;
        if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_scales, VP1902_NPU_BUS_SBANK,
                                 n_beats * 4u, poll_limit, &total_polls) != 0) return -3;
        ++descs;
        if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_shifts, VP1902_NPU_BUS_SBANK + VP1902_SBANK_SHIFT_OFF,
                                 n_beats, poll_limit, &total_polls) != 0) return -3;
        ++descs;
    }

    /* Load identity weights -> SRAM_B and preload tile 0 RGB -> SRAM_A ONCE. */
    if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr + off_wei, VP1902_NPU_BUS_SRAMB,
                             wei_bytes, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst_fast(port, direct_hw, rgb_src_bus_addr, VP1902_NPU_BUS_SRAMA,
                             tile_bytes, poll_limit, &total_polls) != 0) return -4;
    ++descs;
    if (use_preload) {
        if (run_dma1d_zero_fast(port, direct_hw, VP1902_NPU_BUS_SRAMC, n_beats * 128u,
                                poll_limit, &total_polls) != 0) return -4;
        ++descs;
    }

    /* Configure GVU AGU (4D planar scatter or linear), GEMM_FUSED, OPCODE, and ACT LUT ONCE. */
    if (agu_scatter) {
        fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM0, ((k_til - 1u) << 16) | n_ctx);
        fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM1, ((n_ctx - 1u) << 16) | 1u);
    } else {
        fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM0, VP1902_GVU_LINEAR_DIM0);
        fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM1, VP1902_GVU_LINEAR_DIM1);
    }
    fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM2,   0u);
    fast_npu_wr(port, direct_hw, VP1902_GVU_AGU_DIM3,   0u);
    fast_npu_wr(port, direct_hw, VP1902_GVU_GEMM_FUSED, 0u);
    fast_npu_wr(port, direct_hw, VP1902_GVU_OPCODE,     VP1902_GVU_OP_GEMM_FUSED);
    fast_npu_wr(port, direct_hw, VP1902_GVU_LUT_REG,    0x1u);

    /* Cache & write all 29 SAURIA config words ONCE (skip bit-packing on repeated frames!). */
    static uint32_t s_sa_words[29];
    static uint32_t s_sa_c_in = 0u;
    static uint32_t s_sa_w_sub = 0u;
    static bool     s_sa_preload = false;
    if (s_sa_c_in != c_in || s_sa_w_sub != w_sub || s_sa_preload != use_preload) {
        encode_sauria_hwc_1x3_s3(c_in, w_sub, use_preload, s_sa_words);
        s_sa_c_in = c_in;
        s_sa_w_sub = w_sub;
        s_sa_preload = use_preload;
    }
    write_sauria_cfg_words(port, direct_hw, s_sa_words);

    const uint32_t setup_cycles = fast_cycles(port, direct_hw) - t0;

    uint32_t batch_cap = VP1902_NPU_SRAMB_CAP / tile_bytes;
    if (batch_cap == 0u) batch_cap = 1u;

    Vp1902TdmaShadow tdma_sh;
    memset(&tdma_sh, 0, sizeof(tdma_sh));

    uint32_t cur_batch_start_p0 = 0u;
    uint32_t cur_batch_tiles = (n_tiles < batch_cap) ? n_tiles : batch_cap;
    uint32_t cur_in_batch = 0u;
    bool pending_flush = false;
    uint32_t flush_p0 = 0u;
    uint32_t flush_plane = 0u;
    bool direct_tdma_primed = false;

    /* Confirm SAURIA READY once before tile 0; for tiles 1..n_tiles-1 in PINGPONG mode,
     * SA_CTRL READY is polled asynchronously while DMA_1D Prefetch(t+1) is in flight! */
    if (use_pingpong) {
        bool sa_ready0 = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((fast_npu_rd(port, direct_hw, VP1902_SA_CTRL) & 0x8u) == 0x8u) {
                sa_ready0 = true;
                break;
            }
        }
        if (!sa_ready0) return -5;
    }

    for (uint32_t tile_idx = 0u; tile_idx < n_tiles; ++tile_idx) {
        /* 1. Enable GVU (rising edge swaps VBANK2 in PINGPONG mode!) and immediately launch
         *    SAURIA with final-Cin trigger (bit 20) + KEEP_B (bit 18 for tile > 0). */
        if (!use_pingpong) {
            bool sa_ready = false;
            for (uint32_t k = 0u; k < poll_limit; ++k) {
                ++total_polls;
                if ((fast_npu_rd(port, direct_hw, VP1902_SA_CTRL) & 0x8u) == 0x8u) {
                    sa_ready = true;
                    break;
                }
            }
            if (!sa_ready) return -5;
        }
        fast_npu_wr(port, direct_hw, VP1902_GVU_CTRL, 0x1u);
        const uint32_t sa_start = 0x00100001u | ((tile_idx > 0u) ? (1u << 18) : 0u);
        fast_npu_wr(port, direct_hw, VP1902_SA_CTRL, sa_start);

        /* 2. OVERLAPPED WITH SAURIA + GVU COMPUTING tile_idx:
         *    - In PINGPONG mode (tile_idx > 0): drain tile_idx-1 from DMA-side VBANK2 directly to
         *      PL DDR4 (1 reg update/tile!) OR to SRAM_B 6-tile batch.
         *    - Launch tile_idx+1 RGB prefetch PL DDR4 -> DMA-side SRAM_A ASYNCHRONOUSLY (non-blocking)
         *      so it flies in hardware concurrently with GVU DONE / SA_ISR / GVU 0x4 / SA_READY! */
        if (use_pingpong && tile_idx > 0u) {
            const uint32_t drained_tile = tile_idx - 1u;
            const uint32_t tv0 = fast_cycles(port, direct_hw);
            if (vbank2_direct) {
                const uint32_t dst_addr = nchw_dst_bus_addr + drained_tile * tile_px;
                if (direct_tdma_primed) {
                    if (run_tdma_relaunch_waddr(port, direct_hw, dst_addr, &tdma_sh,
                                                poll_limit, &total_polls) != 0) return -9;
                } else {
                    const Vp1902TdmaCopyDesc gather = {
                        VP1902_NPU_BUS_VBANK2,
                        dst_addr,
                        tile_px / vbank2_seg, 3u, 1u,
                        vbank2_seg,
                        vbank2_seg, vbank2_seg,
                        tile_px, plane_bytes,
                        0u, 0u
                    };
                    if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                                poll_limit, &total_polls, NULL, NULL) != 0) return -9;
                    direct_tdma_primed = true;
                }
                vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
                ++descs;
            } else {
                const uint32_t cur_batch_plane = cur_batch_tiles * tile_px;
                const uint32_t dst_slot_addr = VP1902_NPU_BUS_SRAMB + cur_in_batch * tile_px;
                Vp1902TdmaCopyDesc gather;
                if (agu_scatter) {
                    gather.raddr     = VP1902_NPU_BUS_VBANK2;
                    gather.waddr     = dst_slot_addr;
                    gather.n0        = tile_px / vbank2_seg;
                    gather.n1        = 3u;
                    gather.n2        = 1u;
                    gather.row_bytes = vbank2_seg;
                    gather.rs0       = vbank2_seg;
                    gather.ws0       = vbank2_seg;
                    gather.rs1       = tile_px;
                    gather.ws1       = cur_batch_plane;
                    gather.rs2       = 0u;
                    gather.ws2       = 0u;
                } else {
                    gather.raddr     = VP1902_NPU_BUS_VBANK2;
                    gather.waddr     = dst_slot_addr;
                    gather.n0        = n_ctx;
                    gather.n1        = c_in;
                    gather.n2        = 3u;
                    gather.row_bytes = 32u;
                    gather.rs0       = k_til * 32u;
                    gather.ws0       = 32u;
                    gather.rs1       = 32u;
                    gather.ws1       = w_sub;
                    gather.rs2       = c_in * 32u;
                    gather.ws2       = cur_batch_plane;
                }
                if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                            poll_limit, &total_polls, NULL, NULL) != 0) {
                    return -9;
                }
                vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
                ++descs;

                ++cur_in_batch;
                if (cur_in_batch == cur_batch_tiles) {
                    const Vp1902TdmaCopyDesc wb = {
                        VP1902_NPU_BUS_SRAMB,
                        nchw_dst_bus_addr + cur_batch_start_p0,
                        1u, 1u, 3u,
                        cur_batch_plane,
                        0u, 0u,
                        0u, 0u,
                        cur_batch_plane, plane_bytes
                    };
                    const uint32_t td0 = fast_cycles(port, direct_hw);
                    if (run_tdma_copy_3d_cached(port, direct_hw, &wb, &tdma_sh, poll_limit, &total_polls,
                                                service_cb, service_user) != 0) return -10;
                    ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
                    ++descs;

                    cur_in_batch = 0u;
                    cur_batch_start_p0 += cur_batch_plane;
                    const uint32_t rem_tiles = n_tiles - tile_idx;
                    cur_batch_tiles = (rem_tiles < batch_cap) ? rem_tiles : batch_cap;
                }
            }
        } else if (pending_flush) {
            const Vp1902TdmaCopyDesc wb = {
                VP1902_NPU_BUS_SRAMB,
                nchw_dst_bus_addr + flush_p0,
                1u, 1u, 3u,
                flush_plane,
                0u, 0u,
                0u, 0u,
                flush_plane, plane_bytes
            };
            const uint32_t td0 = fast_cycles(port, direct_hw);
            if (run_tdma_copy_3d_cached(port, direct_hw, &wb, &tdma_sh, poll_limit, &total_polls,
                                        service_cb, service_user) != 0) return -10;
            ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
            ++descs;
            pending_flush = false;
        }

        bool prefetch_async_in_flight = false;
        uint32_t td_async0 = 0u;
        if (tile_idx + 1u < n_tiles) {
            const uint32_t p_next = (tile_idx + 1u) * tile_px;
            if (use_pingpong && tile_bytes <= VP1902_DMA1D_MAX_BTT) {
                if (use_preload) {
                    const uint32_t td0 = fast_cycles(port, direct_hw);
                    if (run_dma1d_zero_fast(port, direct_hw, VP1902_NPU_BUS_SRAMC, n_beats * 128u,
                                            poll_limit, &total_polls) != 0) return -6;
                    ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
                    ++descs;
                }
                /* Fire non-blocking DMA_1D DDR -> SRAM_A[dma] (zero GVU bank access!). */
                td_async0 = fast_cycles(port, direct_hw);
                launch_dma1d_async(port, direct_hw, rgb_src_bus_addr + p_next * 3u,
                                   VP1902_NPU_BUS_SRAMA, tile_bytes);
                ++descs;
                prefetch_async_in_flight = true;
            } else {
                const uint32_t td0 = fast_cycles(port, direct_hw);
                if (run_dma1d_burst_fast(port, direct_hw, rgb_src_bus_addr + p_next * 3u, VP1902_NPU_BUS_SRAMA,
                                         tile_bytes, poll_limit, &total_polls) != 0) return -6;
                ++descs;
                if (use_preload) {
                    if (run_dma1d_zero_fast(port, direct_hw, VP1902_NPU_BUS_SRAMC, n_beats * 128u,
                                            poll_limit, &total_polls) != 0) return -6;
                    ++descs;
                }
                ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
            }
        }

        /* 3. Wait GVU DONE (overlapped with async DMA_1D Prefetch(t+1) in PINGPONG mode!),
         *    clear SA_ISR & GVU_CTRL (0x4 = no swap on t < n_tiles-1), and pre-poll SA_CTRL READY
         *    for t+1 while DMA_1D finishes in hardware! */
        const uint32_t tc0 = fast_cycles(port, direct_hw);
        bool gvu_done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((fast_npu_rd(port, direct_hw, VP1902_GVU_CTRL) & 0x2u) == 0x2u) {
                gvu_done = true;
                break;
            }
            fast_poll_backoff();
        }
        fast_npu_wr(port, direct_hw, VP1902_SA_ISR, 0x1u);
        const uint32_t gvu_ack = (use_pingpong && (tile_idx + 1u < n_tiles)) ? 0x4u : 0xCu;
        fast_npu_wr(port, direct_hw, VP1902_GVU_CTRL, gvu_ack);
        if (prefetch_async_in_flight) {
            bool sa_ready_next = false;
            for (uint32_t k = 0u; k < poll_limit; ++k) {
                ++total_polls;
                if ((fast_npu_rd(port, direct_hw, VP1902_SA_CTRL) & 0x8u) == 0x8u) {
                    sa_ready_next = true;
                    break;
                }
            }
            if (!sa_ready_next) return -5;
        }
        compute_wait_cycles += (fast_cycles(port, direct_hw) - tc0);
        if (!gvu_done) return -8;

        if (service_cb && ((tile_idx & 7u) == 7u)) service_cb(service_user);

        /* Sync async DMA_1D Prefetch(t+1) STRICTLY BEFORE next tile's GVU_CTRL=0x1 / SA_CTRL=START! */
        if (prefetch_async_in_flight) {
            const uint32_t tw0 = fast_cycles(port, direct_hw);
            if (wait_dma1d_async(port, direct_hw, poll_limit, &total_polls) != 0) return -6;
            ddr_io_cycles += (fast_cycles(port, direct_hw) - tw0) + (tc0 - td_async0);
        }

        /* 4. Non-PINGPONG serial drain of tile_idx from VBANK2 -> PL DDR4 or SRAM_B. */
        if (!use_pingpong) {
            const uint32_t tv0 = fast_cycles(port, direct_hw);
            if (vbank2_direct) {
                const uint32_t dst_addr = nchw_dst_bus_addr + tile_idx * tile_px;
                if (direct_tdma_primed) {
                    if (run_tdma_relaunch_waddr(port, direct_hw, dst_addr, &tdma_sh,
                                                poll_limit, &total_polls) != 0) return -9;
                } else {
                    const Vp1902TdmaCopyDesc gather = {
                        VP1902_NPU_BUS_VBANK2,
                        dst_addr,
                        tile_px / vbank2_seg, 3u, 1u,
                        vbank2_seg,
                        vbank2_seg, vbank2_seg,
                        tile_px, plane_bytes,
                        0u, 0u
                    };
                    if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                                poll_limit, &total_polls, NULL, NULL) != 0) return -9;
                    direct_tdma_primed = true;
                }
                vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
                ++descs;
            } else {
                const uint32_t cur_batch_plane = cur_batch_tiles * tile_px;
                const uint32_t dst_slot_addr = VP1902_NPU_BUS_SRAMB + cur_in_batch * tile_px;
                Vp1902TdmaCopyDesc gather;
                if (agu_scatter) {
                    gather.raddr     = VP1902_NPU_BUS_VBANK2;
                    gather.waddr     = dst_slot_addr;
                    gather.n0        = tile_px / vbank2_seg;
                    gather.n1        = 3u;
                    gather.n2        = 1u;
                    gather.row_bytes = vbank2_seg;
                    gather.rs0       = vbank2_seg;
                    gather.ws0       = vbank2_seg;
                    gather.rs1       = tile_px;
                    gather.ws1       = cur_batch_plane;
                    gather.rs2       = 0u;
                    gather.ws2       = 0u;
                } else {
                    gather.raddr     = VP1902_NPU_BUS_VBANK2;
                    gather.waddr     = dst_slot_addr;
                    gather.n0        = n_ctx;
                    gather.n1        = c_in;
                    gather.n2        = 3u;
                    gather.row_bytes = 32u;
                    gather.rs0       = k_til * 32u;
                    gather.ws0       = 32u;
                    gather.rs1       = 32u;
                    gather.ws1       = w_sub;
                    gather.rs2       = c_in * 32u;
                    gather.ws2       = cur_batch_plane;
                }
                if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                            poll_limit, &total_polls, NULL, NULL) != 0) {
                    return -9;
                }
                vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
                ++descs;

                ++cur_in_batch;
                if (cur_in_batch == cur_batch_tiles) {
                    pending_flush = true;
                    flush_p0 = cur_batch_start_p0;
                    flush_plane = cur_batch_plane;
                    cur_in_batch = 0u;
                    const uint32_t rem_tiles = n_tiles - (tile_idx + 1u);
                    cur_batch_start_p0 = (tile_idx + 1u) * tile_px;
                    cur_batch_tiles = (rem_tiles < batch_cap) ? rem_tiles : batch_cap;
                }
            }
        }
    }

    /* Epilogue: in PINGPONG mode, drain the final tile (n_tiles - 1). */
    if (use_pingpong) {
        const uint32_t tv0 = fast_cycles(port, direct_hw);
        if (vbank2_direct) {
            const uint32_t dst_addr = nchw_dst_bus_addr + (n_tiles - 1u) * tile_px;
            if (direct_tdma_primed) {
                if (run_tdma_relaunch_waddr(port, direct_hw, dst_addr, &tdma_sh,
                                            poll_limit, &total_polls) != 0) return -9;
            } else {
                const Vp1902TdmaCopyDesc gather = {
                    VP1902_NPU_BUS_VBANK2,
                    dst_addr,
                    tile_px / vbank2_seg, 3u, 1u,
                    vbank2_seg,
                    vbank2_seg, vbank2_seg,
                    tile_px, plane_bytes,
                    0u, 0u
                };
                if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                            poll_limit, &total_polls, NULL, NULL) != 0) return -9;
            }
            vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
            ++descs;
        } else {
            const uint32_t cur_batch_plane = cur_batch_tiles * tile_px;
            const uint32_t dst_slot_addr = VP1902_NPU_BUS_SRAMB + cur_in_batch * tile_px;
            Vp1902TdmaCopyDesc gather;
            if (agu_scatter) {
                gather.raddr     = VP1902_NPU_BUS_VBANK2;
                gather.waddr     = dst_slot_addr;
                gather.n0        = tile_px / vbank2_seg;
                gather.n1        = 3u;
                gather.n2        = 1u;
                gather.row_bytes = vbank2_seg;
                gather.rs0       = vbank2_seg;
                gather.ws0       = vbank2_seg;
                gather.rs1       = tile_px;
                gather.ws1       = cur_batch_plane;
                gather.rs2       = 0u;
                gather.ws2       = 0u;
            } else {
                gather.raddr     = VP1902_NPU_BUS_VBANK2;
                gather.waddr     = dst_slot_addr;
                gather.n0        = n_ctx;
                gather.n1        = c_in;
                gather.n2        = 3u;
                gather.row_bytes = 32u;
                gather.rs0       = k_til * 32u;
                gather.ws0       = 32u;
                gather.rs1       = 32u;
                gather.ws1       = w_sub;
                gather.rs2       = c_in * 32u;
                gather.ws2       = cur_batch_plane;
            }
            if (run_tdma_copy_3d_cached(port, direct_hw, &gather, &tdma_sh,
                                        poll_limit, &total_polls, NULL, NULL) != 0) {
                return -9;
            }
            vbank2_cycles += (fast_cycles(port, direct_hw) - tv0);
            ++descs;

            const Vp1902TdmaCopyDesc wb = {
                VP1902_NPU_BUS_SRAMB,
                nchw_dst_bus_addr + cur_batch_start_p0,
                1u, 1u, 3u,
                cur_batch_plane,
                0u, 0u,
                0u, 0u,
                cur_batch_plane, plane_bytes
            };
            const uint32_t td0 = fast_cycles(port, direct_hw);
            if (run_tdma_copy_3d_cached(port, direct_hw, &wb, &tdma_sh, poll_limit, &total_polls,
                                        service_cb, service_user) != 0) return -10;
            ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
            ++descs;
        }
    } else if (pending_flush) {
        const Vp1902TdmaCopyDesc wb = {
            VP1902_NPU_BUS_SRAMB,
            nchw_dst_bus_addr + flush_p0,
            1u, 1u, 3u,
            flush_plane,
            0u, 0u,
            0u, 0u,
            flush_plane, plane_bytes
        };
        const uint32_t td0 = fast_cycles(port, direct_hw);
        if (run_tdma_copy_3d_cached(port, direct_hw, &wb, &tdma_sh, poll_limit, &total_polls,
                                    service_cb, service_user) != 0) return -10;
        ddr_io_cycles += (fast_cycles(port, direct_hw) - td0);
        ++descs;
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_SAURIA_GVU;
        stats->xor_used_gvu = true;
        stats->dma_cycles = fast_cycles(port, direct_hw) - t0;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = descs;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = rgb_src_bus_addr;
        stats->destination_bus_addr = nchw_dst_bus_addr;
        stats->source_bytes = plane_bytes * 3u;
        stats->destination_bytes = plane_bytes * 3u;
        stats->segment_bytes = vbank2_seg;
        stats->segment_count = (plane_bytes / vbank2_seg) * 3u;
        stats->setup_cycles = setup_cycles;
        stats->compute_wait_cycles = compute_wait_cycles;
        stats->vbank2_cycles = vbank2_cycles;
        stats->ddr_io_cycles = ddr_io_cycles;
    }
    return 0;
}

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
                                           Vp1902PreprocStats *stats)
{
    return vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(
        port, rgb_src_bus_addr, nchw_dst_bus_addr, width, height, row_stride_bytes,
        scratch_bus_addr, scratch_host_ptr,
        VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER,
        service_cb, service_user, stats);
}

/* Encodes 29 SAURIA rev-2 core words for DFC GEMM_FUSED (ct=32, WALIGNED=1, preload_en=0,
 * psum_stream_en=1, cin_last=0 because DFC drives SA_CTRL[20] on the last Cin slice).
 * Exact C twin of Q3/fx1_tools/fpga/dfc.py::pack_core_words(1, 3, 1, 3, c_in, 32, 1, w_sub, 32, 0). */
static void encode_sauria_hwc_1x3_s3_dfc32(uint32_t c_in, uint32_t w_sub, uint32_t words[29])
{
    memset(words, 0, 29u * sizeof(uint32_t));
    const uint32_t ct = 32u;
    const uint32_t n_ctx = w_sub >> 5;
    const uint32_t a_w = w_sub * 3u;
    uint32_t pos = 0u;

    /* CON bank (words 0..1) */
    sauria_pack_field(words, &pos, 3u * c_in - 1u, 18u); /* INCNTLIM = 3*1*c_in - 1 */
    sauria_pack_field(words, &pos, 1u,             15u); /* ACT_REPS = 1 */
    sauria_pack_field(words, &pos, n_ctx,          15u); /* WEI_REPS = w_sub / 32 */
    sauria_pack_field(words, &pos, 0u,              2u); /* THRES */
    pos = (pos + 31u) & ~31u;

    /* ACT bank (words 2..18) */
    sauria_pack_field(words, &pos, 129u,        18u); /* XLIM */
    sauria_pack_field(words, &pos, 32u,         18u); /* XSTEP */
    sauria_pack_field(words, &pos, a_w,         18u); /* YLIM */
    sauria_pack_field(words, &pos, a_w,         18u); /* YSTEP */
    sauria_pack_field(words, &pos, a_w * c_in,  18u); /* CHLIM */
    sauria_pack_field(words, &pos, a_w,         18u); /* CHSTEP */
    sauria_pack_field(words, &pos, a_w,         18u); /* TIL_XLIM */
    sauria_pack_field(words, &pos, 96u,         18u); /* TIL_XSTEP = 32 * 3 */
    sauria_pack_field(words, &pos, a_w * 3u,    18u); /* TIL_YLIM */
    sauria_pack_field(words, &pos, a_w * 3u,    18u); /* TIL_YSTEP */
    sauria_pack_field(words, &pos, 0u,          32u); /* DIL_PAT[31:0] */
    sauria_pack_field(words, &pos, 0xE0000000u, 32u); /* DIL_PAT[63:32] (kw=3, dil=1) */
    sauria_pack_field(words, &pos, 0xFFFFFFFFu, 32u); /* ROWS_ACTIVE */
    for (uint32_t y = 0u; y < 32u; ++y) {
        sauria_pack_field(words, &pos, y * 3u, 8u);   /* PER_ROW_OFF[y] = y * 3 */
    }
    pos = (pos + 31u) & ~31u;

    /* WEI bank (words 19..23): ct=32 -> WALIGNED=1, KLIM=1, COLS_ACTIVE=0xFFFFFFFF */
    sauria_pack_field(words, &pos, ct * 3u * c_in, 17u); /* WLIM */
    sauria_pack_field(words, &pos, ct,             17u); /* WSTEP */
    sauria_pack_field(words, &pos, 1u,             17u); /* KLIM = 1 when WALIGNED=1 */
    sauria_pack_field(words, &pos, 32u,            17u); /* KSTEP */
    sauria_pack_field(words, &pos, ct,             17u); /* TIL_KLIM */
    sauria_pack_field(words, &pos, ct,             17u); /* TIL_KSTEP */
    sauria_pack_field(words, &pos, 0xFFFFFFFFu,    32u); /* COLS_ACTIVE */
    sauria_pack_field(words, &pos, 1u,              1u); /* WALIGNED = 1 */
    pos = (pos + 31u) & ~31u;

    /* OUT bank (words 24..28): preload_en=0, psum_stream_en=1, cin_last=0 */
    const uint32_t ck_total = w_sub * ct;
    sauria_pack_field(words, &pos, n_ctx,    15u); /* NCONTEXTS */
    sauria_pack_field(words, &pos, 64u,      15u); /* CXLIM */
    sauria_pack_field(words, &pos, 32u,      15u); /* CXSTEP */
    sauria_pack_field(words, &pos, ck_total, 15u); /* CKLIM */
    sauria_pack_field(words, &pos, w_sub,    15u); /* CKSTEP */
    sauria_pack_field(words, &pos, w_sub,    15u); /* TIL_CYLIM */
    sauria_pack_field(words, &pos, 32u,      15u); /* TIL_CYSTEP */
    sauria_pack_field(words, &pos, ck_total, 15u); /* TIL_CKLIM */
    sauria_pack_field(words, &pos, ck_total, 15u); /* TIL_CKSTEP */
    sauria_pack_field(words, &pos, 0u,        8u); /* INACTIVE_COLS = 0 */
    sauria_pack_field(words, &pos, 0u,        1u); /* PRELOAD_EN = 0 (defeats errata_dfc_send_c_spill) */
    words[28] |= (1u << 17);                       /* psum_stream_en = 1, cin_last = 0 */
}

static bool s_dfc_shadow_valid = false;
static bool s_dfc_consts_valid = false;
static bool s_dfc_img_valid = false;
static uint32_t s_dfc_img_cache[VP1902_DFC_WORDS_509];
static uint32_t s_dfc_cached_w = 0u;
static uint32_t s_dfc_cached_h = 0u;
static uint32_t s_dfc_cached_flags = 0u;
static uint32_t s_dfc_cached_scratch = 0u;
static uint32_t s_dfc_cached_c_in = 0u;
static uint32_t s_dfc_cached_w_sub = 0u;

void vp1902_npu_dfc_invalidate_cache(void)
{
    /* Q5/Q6 whole-graph DFC jobs overwrite the 113 hardware shadow regs (0x010..0x1D0),
     * but NEVER touch preproc's DDR LUT+WEI+SBANK (0xD84D0000) or BRAM s_dfc_img_cache[]. */
    s_dfc_shadow_valid = false;
}

int vp1902_npu_dfc_sauria_start(const Vp1902NpuDmaPort *port,
                                uint32_t rgb_src_bus_addr,
                                uint32_t nchw_dst_bus_addr,
                                uint32_t width,
                                uint32_t height,
                                uint32_t row_stride_bytes,
                                uint32_t scratch_bus_addr,
                                uint8_t *scratch_host_ptr,
                                uint32_t flags,
                                Vp1902DfcAsyncJob *job)
{
    if (!port || !port->npu_read32 || !port->npu_write32 || !job ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu ||
        scratch_bus_addr == 0u) {
        return -1;
    }
    memset(job, 0, sizeof(*job));
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    if (row_stride_bytes != min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }
    const uint32_t plane_bytes = width * height;
    const bool want_t512 = ((flags & VP1902_DFC_FLAG_TILE512) != 0u);
    uint32_t c_in = 0u;
    uint32_t w_sub = 0u;
    if (want_t512 && (plane_bytes % 5120u) == 0u) {
        c_in = 10u;
        w_sub = 512u;
    } else if (!want_t512 && (plane_bytes % 3200u) == 0u) {
        c_in = 10u;
        w_sub = 320u;
    } else if (!want_t512 && (plane_bytes % 2048u) == 0u) {
        c_in = 8u;
        w_sub = 256u;
    } else {
        return -2;
    }

    const uint32_t ct = 32u; /* WALIGNED=1: 3*c_in real channels + (32-3*c_in) dummy zero channels */
    const uint32_t wv = w_sub >> 5;
    const uint32_t tile_px = c_in * w_sub;
    const uint32_t tile_bytes = tile_px * 3u;
    const uint32_t n_tiles = plane_bytes / tile_px;
    const uint32_t beats = ct * wv; /* 512 for TILE512 (80 tiles), 320 for 640x640 (128 tiles), 256 for 64x64 */
    if (n_tiles == 0u || n_tiles > 0xFFFFu || beats > 512u) return -2;

    const uint32_t seg_bytes = resolve_vbank2_seg_bytes(flags, tile_px);
    const uint32_t chunks = tile_px / seg_bytes;
    if (chunks == 0u || chunks > 0xFFFFu) return -2;
    const bool mini_c4 = ((flags & VP1902_DFC_FLAG_MINI_C4) != 0u);
    const bool mini_c = mini_c4 || ((flags & VP1902_DFC_FLAG_MINI_C) != 0u);
    const bool onchip_const = ((flags & VP1902_DFC_FLAG_ONCHIP_CONST) != 0u);
    const bool onchip_c = onchip_const || ((flags & VP1902_DFC_FLAG_ONCHIP_C) != 0u);

#ifdef FX1_VP1902
    const bool direct_hw = (port->npu_read32 == hw_npu_rd &&
                            port->npu_write32 == hw_npu_wr &&
                            port->cycles == hw_npu_cycles);
    uint8_t *scratch_ptr = scratch_host_ptr
        ? scratch_host_ptr
        : (uint8_t *)(uintptr_t)scratch_bus_addr;
#else
    const bool direct_hw = false;
    uint8_t *scratch_ptr = scratch_host_ptr;
    if (!scratch_ptr) return -1;
#endif

    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = fast_cycles(port, direct_hw);
    uint32_t total_polls = 0u;

    /* Scratch layout (>= 48 KiB in PL DDR4, 64-B aligned regions):
     *   +0x0000 (  256 B): identity LUT [0..255] -> GVU ACT LUT implements exact ^0x80
     *   +0x0100 (  960 B): identity weights [c_in][tap=3][ct=32] (dummy channels 3*c_in..31 are 0)
     *   +0x0500 (2,776 B): full SBANK image (0x000..4*beats scales=0x40000000, 0x998.. shifts=30)
     *   +0x2000 (40,960 B): dedicated START_C sink for DMA_SEND_C (isolated from LUT/WEI/SBANK!) */
    const uint32_t off_lut   = 0x0000u;
    const uint32_t off_wei   = 0x0100u;
    const uint32_t off_sbank = 0x0500u;
    const uint32_t off_c_buf = 0x2000u;
    const uint32_t wei_bytes = c_in * 3u * ct;
    const uint32_t sb_btt    = VP1902_SBANK_SHIFT_OFF + beats;

    bool need_fill_consts = true;
#ifdef FX1_VP1902
    if (direct_hw &&
        s_dfc_consts_valid &&
        s_dfc_cached_scratch == scratch_bus_addr &&
        s_dfc_cached_c_in == c_in &&
        s_dfc_cached_w_sub == w_sub &&
        (((uintptr_t)scratch_ptr & 3u) == 0u)) {
        const volatile uint32_t *sw = (const volatile uint32_t *)(const void *)scratch_ptr;
        if (sw[(off_lut + 252u) >> 2] == 0xFFFEFDFCu &&
            sw[off_wei >> 2] == 0x00000001u &&
            sw[off_sbank >> 2] == 0x40000000u &&
            sw[(off_sbank + VP1902_SBANK_SHIFT_OFF) >> 2] == 0x1E1E1E1Eu) {
            need_fill_consts = false;
        }
    }
#endif
    if (need_fill_consts) {
        fill_identity_lut256(scratch_ptr + off_lut);
        memset(scratch_ptr + off_wei, 0, wei_bytes);
        for (uint32_t ci = 0u; ci < c_in; ++ci) {
            for (uint32_t tap = 0u; tap < 3u; ++tap) {
                const uint32_t k = tap * c_in + ci;
                scratch_ptr[off_wei + (ci * 3u + tap) * ct + k] = 1u;
            }
        }
        memset(scratch_ptr + off_sbank, 0, sb_btt);
        for (uint32_t p = 0u; p < beats; ++p) {
            const uint32_t o = off_sbank + 4u * p;
            scratch_ptr[o + 0u] = 0x00u;
            scratch_ptr[o + 1u] = 0x00u;
            scratch_ptr[o + 2u] = 0x00u;
            scratch_ptr[o + 3u] = 0x40u;
            scratch_ptr[off_sbank + VP1902_SBANK_SHIFT_OFF + p] = 30u;
        }
        vp1902_mem_fence();
        if (port->npu_fence) port->npu_fence(port->user);
    }

    /* When ONCHIP_CONST is enabled, preload LUT+WEI+SBANK (4,064 B = 0x0FE0) into BOTH SRAM_A
     * ping-pong banks at 0x00008000 (32 KiB..36 KiB, disjoint from 9,600-B input tile at 0..0x257F),
     * flipping ONLY SRAM_A via SA_CTRL=(1<<16)|(1<<18)|(1<<19). Every tile's START_B, SB_START,
     * V1_START, and START_C (0x0000A000) then runs 100% on-chip with ZERO PL DDR4 traffic! */
    const uint32_t const_base = onchip_const ? VP1902_DFC_ONCHIP_C_ADDR : scratch_bus_addr;
    if (onchip_const) {
        const uint32_t preload_bytes = (off_sbank + sb_btt + 31u) & ~31u; /* 4,064 B for 640x640 */
        fast_npu_wr(port, direct_hw, VP1902_DMA_IE, 0u);
        if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr, VP1902_DFC_ONCHIP_C_ADDR,
                                 preload_bytes, poll_limit, &total_polls) != 0) {
            return -4;
        }
        /* Manual buffer-switch on SRAM_A only (KEEP_B=1, KEEP_C=1) so bank 1 is identical. */
        fast_npu_wr(port, direct_hw, VP1902_SA_CTRL, (1u << 16) | (1u << 18) | (1u << 19));
        if (run_dma1d_burst_fast(port, direct_hw, scratch_bus_addr, VP1902_DFC_ONCHIP_C_ADDR,
                                 preload_bytes, poll_limit, &total_polls) != 0) {
            return -4;
        }
    }

    const bool warm_shadow =
        direct_hw &&
        s_dfc_shadow_valid &&
        s_dfc_cached_w == width &&
        s_dfc_cached_h == height &&
        s_dfc_cached_flags == flags &&
        s_dfc_cached_scratch == scratch_bus_addr &&
        fast_npu_rd(port, direct_hw, 0x0ACu) == 0x03810000u &&
        fast_npu_rd(port, direct_hw, 0x064u) == (n_tiles - 1u);

    if (warm_shadow) {
        /* Hot path: ONLY 2 DFC shadow words change between frames (rgb_src & nchw_dst)! */
        fast_npu_wr(port, direct_hw, VP1902_DFC_START_A_OFF,  rgb_src_bus_addr);
        fast_npu_wr(port, direct_hw, VP1902_DFC_V2_START_OFF, nchw_dst_bus_addr);
    } else if (direct_hw &&
               s_dfc_img_valid &&
               s_dfc_cached_w == width &&
               s_dfc_cached_h == height &&
               s_dfc_cached_flags == flags &&
               s_dfc_cached_scratch == scratch_bus_addr) {
        /* Warm BRAM template reload: patch only rgb_src & nchw_dst and burst-write 113 regs. */
        s_dfc_img_cache[(VP1902_DFC_START_A_OFF - VP1902_DFC_SHADOW_BASE) >> 2] = rgb_src_bus_addr;
        s_dfc_img_cache[(VP1902_DFC_V2_START_OFF - VP1902_DFC_SHADOW_BASE) >> 2] = nchw_dst_bus_addr;
        for (uint32_t i = 0u; i < VP1902_DFC_WORDS_509; ++i) {
            fast_npu_wr(port, direct_hw, VP1902_DFC_SHADOW_BASE + 4u * i, s_dfc_img_cache[i]);
        }
    } else {
        uint32_t img[VP1902_DFC_WORDS_509];
        memset(img, 0, sizeof(img));
        const uint32_t c_addr = onchip_const
            ? (VP1902_DFC_ONCHIP_C_ADDR + off_c_buf)
            : (onchip_c ? VP1902_DFC_ONCHIP_C_ADDR : (scratch_bus_addr + off_c_buf));
        const uint32_t p_kstep = mini_c4 ? 4u : (mini_c ? 32u : (ct * w_sub));

        /* Words 0..20 (DFC 0x010..0x060): controller & SAURIA DMA arguments */
        img[(0x010u - 0x010u) >> 2] = (n_tiles - 1u) & 0xFFFFu;        /* LIM_XY: yl=0, xl=n_tiles-1 */
        img[(0x014u - 0x010u) >> 2] = 0u;                              /* LIM_CK: kl=0, cl=0 */
        img[(0x018u - 0x010u) >> 2] = 0u;                              /* P_XSTEP */
        img[(0x01Cu - 0x010u) >> 2] = 0u;                              /* P_YSTEP */
        img[(0x020u - 0x010u) >> 2] = p_kstep;                         /* P_KSTEP (16B mini4 / 128B mini / 40KiB) */
        img[(0x024u - 0x010u) >> 2] = tile_bytes;                      /* I_XSTEP = 9,600 B */
        img[(0x028u - 0x010u) >> 2] = 0u;                              /* I_YSTEP */
        img[(0x02Cu - 0x010u) >> 2] = 0u;                              /* I_CSTEP */
        img[(0x030u - 0x010u) >> 2] = 0u;                              /* W_KSTEP */
        img[(0x034u - 0x010u) >> 2] = wei_bytes;                       /* W_CSTEP = 960 B */
        img[(0x038u - 0x010u) >> 2] = 0u;                              /* D_IY_LIM */
        img[(0x03Cu - 0x010u) >> 2] = 0u;                              /* D_IC_LIM */
        img[(0x040u - 0x010u) >> 2] = mini_c ? 1u : w_sub;             /* D_PY_STEP */
        img[(0x044u - 0x010u) >> 2] = mini_c ? 1u : w_sub;             /* D_PK_STEP */
        img[(0x048u - 0x010u) >> 2] = w_sub * 3u;                      /* D_IY_STEP */
        img[(0x04Cu - 0x010u) >> 2] = w_sub * 3u;                      /* D_IC_STEP */
        img[(0x050u - 0x010u) >> 2] = ct;                              /* D_W_STEP = 32 */
        img[(0x054u - 0x010u) >> 2] = tile_bytes;                      /* D_I_ETT = 9,600 B */
        img[(0x058u - 0x010u) >> 2] = rgb_src_bus_addr;                /* START_A */
        img[(0x05Cu - 0x010u) >> 2] = const_base + off_wei;            /* START_B */
        img[(0x060u - 0x010u) >> 2] = c_addr;                          /* START_C */

        /* Words 21..38 (DFC 0x064..0x0A8): GVU tile limit, SBANK, LUT (VBANK1), VBANK2 deltas */
        img[(0x064u - 0x010u) >> 2] = n_tiles - 1u;                    /* TILE_LIM */
        img[(0x068u - 0x010u) >> 2] = sb_btt;                          /* SB_BTT */
        img[(0x06Cu - 0x010u) >> 2] = 0u;                              /* SB_MOVE = 0 (same SBANK all tiles) */
        img[(0x080u - 0x010u) >> 2] = 256u;                            /* V1_BTT = 256 B LUT */
        img[(0x084u - 0x010u) >> 2] = 0u;                              /* V1_MOVE */
        img[(0x08Cu - 0x010u) >> 2] = tile_px;                         /* V2_SRC = X-tile delta (3,200 B) */
        img[(0x090u - 0x010u) >> 2] = 0u;                              /* V2_DST */
        img[(0x098u - 0x010u) >> 2] = 0u;                              /* V2_MOVE */
        img[(0x09Cu - 0x010u) >> 2] = const_base + off_sbank;          /* SB_START */
        img[(0x0A4u - 0x010u) >> 2] = const_base + off_lut;            /* V1_START */
        img[(0x0A8u - 0x010u) >> 2] = nchw_dst_bus_addr;               /* V2_START */

        /* Words 39..40 (DFC 0x0AC..0x0B0): DF_FLAGS & DF_OPCODE */
        img[(0x0ACu - 0x010u) >> 2] = 0x03810000u;                     /* loop_order=1, Cw/Ch/Ck_eq=1 */
        img[(0x0B0u - 0x010u) >> 2] = 0u;                              /* OP_GEMM_FUSED */

        /* Words 41..69 (DFC 0x0B4..0x124): 29 SAURIA rev-2 core words */
        encode_sauria_hwc_1x3_s3_dfc32(c_in, w_sub, &img[(0x0B4u - 0x010u) >> 2]);

        /* Words 70..85 (DFC 0x128..0x164): GVU shadow (gvu(off) = 0x124 + off) */
        img[(0x12Cu - 0x010u) >> 2] = 1u;                              /* gvu(0x08) LUT_REG = 1 */
        img[(0x130u - 0x010u) >> 2] = 0x00000080u;                     /* gvu(0x0C) GEMM_FUSED: OPGEN COPY, skip_act=0, zp=0 */
        img[(0x158u - 0x010u) >> 2] = ((ct - 1u) << 16) | wv;          /* gvu(0x34) AGU_DIM0: ch stride=wv */
        img[(0x15Cu - 0x010u) >> 2] = ((wv - 1u) << 16) | 1u;          /* gvu(0x38) AGU_DIM1: wv stride=1 */
        img[(0x160u - 0x010u) >> 2] = wv;                              /* gvu(0x3C) AGU_DIM2: row stride=wv */
        img[(0x164u - 0x010u) >> 2] = 32u * wv;                        /* gvu(0x40) AGU_DIM3: ch group */

        /* Words 86..103 (DFC 0x168..0x1AC): OPGEN COPY writeback template (opgen(off) = off + 0xEC) */
        img[(0x174u - 0x010u) >> 2] = VP1902_NPU_BUS_VBANK2;           /* opgen(0x88) RADDR = VBANK2 */
        img[(0x17Cu - 0x010u) >> 2] = (3u << 16) | (chunks & 0xFFFFu); /* opgen(0x90) CNT01: n1=3 planes, n0=chunks */
        img[(0x180u - 0x010u) >> 2] = 1u;                              /* opgen(0x94) CNT2: n2=1 */
        img[(0x188u - 0x010u) >> 2] = seg_bytes;                       /* opgen(0x9C) ROW_BYTES */
        img[(0x18Cu - 0x010u) >> 2] = seg_bytes;                       /* opgen(0xA0) RS0 */
        img[(0x190u - 0x010u) >> 2] = seg_bytes;                       /* opgen(0xA4) WS0 */
        img[(0x194u - 0x010u) >> 2] = tile_px;                         /* opgen(0xA8) RS1 = 3,200 B (plane stride in VBANK2) */
        img[(0x198u - 0x010u) >> 2] = plane_bytes;                     /* opgen(0xAC) WS1 = 409,600 B (plane stride in DDR4) */
        /* Words 104..112 (DFC 0x1B0..0x1D0): 9-word input geometry bank stays 0 (legacy D_I_ETT load) */

        for (uint32_t i = 0u; i < VP1902_DFC_WORDS_509; ++i) {
            fast_npu_wr(port, direct_hw, VP1902_DFC_SHADOW_BASE + 4u * i, img[i]);
        }
        if (direct_hw) {
            memcpy(s_dfc_img_cache, img, sizeof(s_dfc_img_cache));
            s_dfc_img_valid = true;
        }
    }

    const uint32_t setup_cycles = fast_cycles(port, direct_hw) - t0;

    /* Launch 1-shot DFC job (exact CpuDirectExecutor::dfcStart sequence). */
    fast_npu_wr(port, direct_hw, VP1902_DFC_IE,   0x0u);
    fast_npu_wr(port, direct_hw, VP1902_DFC_CTRL, 0x2u);
    fast_npu_wr(port, direct_hw, VP1902_DFC_ISR,  0x1u);
    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        vp1902_mem_fence();
    }
    fast_npu_wr(port, direct_hw, VP1902_DFC_CTRL, 0x1u);

    job->port = port;
    job->direct_hw = direct_hw;
    job->onchip_const = onchip_const;
    job->width = width;
    job->height = height;
    job->flags = flags;
    job->scratch_bus_addr = scratch_bus_addr;
    job->rgb_src_bus_addr = rgb_src_bus_addr;
    job->nchw_dst_bus_addr = nchw_dst_bus_addr;
    job->c_in = c_in;
    job->w_sub = w_sub;
    job->plane_bytes = plane_bytes;
    job->n_tiles = n_tiles;
    job->seg_bytes = seg_bytes;
    job->chunks = chunks;
    job->poll_limit = poll_limit;
    job->t0 = t0;
    job->tw0 = fast_cycles(port, direct_hw);
    job->setup_cycles = setup_cycles;
    job->total_polls = total_polls;
    job->active = true;
    return 0;
}

bool vp1902_npu_dfc_sauria_poll_done(const Vp1902DfcAsyncJob *job)
{
    if (!job || !job->active || !job->port) return true;
    return (fast_npu_rd(job->port, job->direct_hw, VP1902_DFC_CTRL) & 0x2u) != 0u;
}

int vp1902_npu_dfc_sauria_wait(Vp1902DfcAsyncJob *job,
                               vp1902_service_fn service_cb,
                               void *service_user,
                               Vp1902PreprocStats *stats)
{
    if (!job || !job->active || !job->port) return -1;
    const Vp1902NpuDmaPort *port = job->port;
    const bool direct_hw = job->direct_hw;
    uint32_t total_polls = job->total_polls;
    const uint32_t t_wait_enter = fast_cycles(port, direct_hw);
    bool done = false;
    for (uint32_t k = 0u; k < job->poll_limit; ++k) {
        ++total_polls;
        if ((fast_npu_rd(port, direct_hw, VP1902_DFC_CTRL) & 0x2u) != 0u) {
            done = true;
            break;
        }
        if (service_cb && ((k & 255u) == 255u)) {
            service_cb(service_user);
        }
        fast_poll_backoff();
    }
    const uint32_t wait_cycles = fast_cycles(port, direct_hw) - t_wait_enter;

    /* Exact CpuDirectExecutor::dfcWait sticky completion cleanup across all 4 sub-blocks. */
    fast_npu_wr(port, direct_hw, VP1902_DFC_CTRL,  0x2u);
    fast_npu_wr(port, direct_hw, VP1902_DFC_ISR,   0x1u);
    fast_npu_wr(port, direct_hw, VP1902_DMA_ISR,   0x3u);
    fast_npu_wr(port, direct_hw, VP1902_TDMA_CTRL, 0x2u);
    fast_npu_wr(port, direct_hw, VP1902_SA_ISR,    0x1u);
    fast_npu_wr(port, direct_hw, VP1902_SA_CTRL,   0x2u);
    fast_npu_wr(port, direct_hw, VP1902_GVU_CTRL,  0x4u);
    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        vp1902_mem_fence();
    }
    job->active = false;

    if (!done) {
        s_dfc_shadow_valid = false;
        return -3;
    }

    if (direct_hw) {
        s_dfc_shadow_valid = true;
        s_dfc_consts_valid = true;
        s_dfc_cached_w = job->width;
        s_dfc_cached_h = job->height;
        s_dfc_cached_flags = job->flags;
        s_dfc_cached_scratch = job->scratch_bus_addr;
        s_dfc_cached_c_in = job->c_in;
        s_dfc_cached_w_sub = job->w_sub;
    }

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_DFC_SAURIA;
        stats->xor_used_gvu = true;
        stats->dma_cycles = job->setup_cycles + wait_cycles;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = job->onchip_const ? 3u : 1u;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = job->rgb_src_bus_addr;
        stats->destination_bus_addr = job->nchw_dst_bus_addr;
        stats->source_bytes = job->plane_bytes * 3u;
        stats->destination_bytes = job->plane_bytes * 3u;
        stats->segment_bytes = job->seg_bytes;
        stats->segment_count = job->n_tiles * 3u * job->chunks;
        stats->setup_cycles = job->setup_cycles;
        stats->compute_wait_cycles = wait_cycles;
        stats->vbank2_cycles = 0u;
        stats->ddr_io_cycles = 0u;
    }
    return 0;
}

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
                                           Vp1902PreprocStats *stats)
{
    Vp1902DfcAsyncJob job;
    const int rc = vp1902_npu_dfc_sauria_start(port, rgb_src_bus_addr, nchw_dst_bus_addr,
                                               width, height, row_stride_bytes,
                                               scratch_bus_addr, scratch_host_ptr, flags, &job);
    if (rc != 0) return rc;
    return vp1902_npu_dfc_sauria_wait(&job, service_cb, service_user, stats);
}

int vp1902_probe_bram_dma(const Vp1902NpuDmaPort *port,
                          uint32_t ddr_scratch_bus_addr,
                          uint8_t *ddr_scratch_host_ptr,
                          uint32_t bram_scratch_bus_addr,
                          uint8_t *bram_scratch_host_ptr)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        ddr_scratch_bus_addr == 0u || bram_scratch_bus_addr == 0u) {
        return -1;
    }
#ifdef FX1_VP1902
    uint8_t *ddr_ptr = ddr_scratch_host_ptr
        ? ddr_scratch_host_ptr
        : (uint8_t *)(uintptr_t)ddr_scratch_bus_addr;
    uint8_t *bram_ptr = bram_scratch_host_ptr
        ? bram_scratch_host_ptr
        : (uint8_t *)(uintptr_t)bram_scratch_bus_addr;
#else
    uint8_t *ddr_ptr = ddr_scratch_host_ptr;
    uint8_t *bram_ptr = bram_scratch_host_ptr;
    if (!ddr_ptr || !bram_ptr) return -1;
#endif
    const uint32_t poll_limit = port->poll_limit && port->poll_limit < 500000u
        ? port->poll_limit : 500000u;

    for (uint32_t i = 0u; i < 64u; ++i) {
        ddr_ptr[i] = (uint8_t)((i * 19u + 7u) & 0xFFu);
        bram_ptr[i] = 0x5Au;
    }
    vp1902_mem_fence();
    if (port->npu_fence) port->npu_fence(port->user);

    /* Direction 1: PL DDR4 -> DATA BRAM */
    if (run_dma1d_burst(port, ddr_scratch_bus_addr, bram_scratch_bus_addr,
                        64u, poll_limit, NULL) != 0) {
        return -2;
    }
    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint8_t want = (uint8_t)((i * 19u + 7u) & 0xFFu);
        if (bram_ptr[i] != want) return -3;
        bram_ptr[i] = (uint8_t)(want ^ 0xA5u);
        ddr_ptr[i] = 0x33u;
    }
    vp1902_mem_fence();
    if (port->npu_fence) port->npu_fence(port->user);

    /* Direction 2: DATA BRAM -> PL DDR4 */
    if (run_dma1d_burst(port, bram_scratch_bus_addr, ddr_scratch_bus_addr,
                        64u, poll_limit, NULL) != 0) {
        return -4;
    }
    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint8_t want = (uint8_t)(((i * 19u + 7u) & 0xFFu) ^ 0xA5u);
        if (ddr_ptr[i] != want) return -5;
    }
    return 0;
}

int vp1902_npu_gvu_xor_msb(const Vp1902NpuDmaPort *port,
                           uint32_t nchw_bus_addr,
                           uint32_t total_bytes,
                           uint32_t lut_scratch_bus_addr,
                           uint8_t *lut_scratch_host_ptr,
                           vp1902_service_fn service_cb,
                           void *service_user,
                           uint32_t *cycles_out)
{
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        total_bytes == 0u || (total_bytes & 31u) != 0u || lut_scratch_bus_addr == 0u) {
        return -1;
    }
#ifdef FX1_VP1902
    uint8_t *lut_ptr = lut_scratch_host_ptr
        ? lut_scratch_host_ptr
        : (uint8_t *)(uintptr_t)lut_scratch_bus_addr;
#else
    uint8_t *lut_ptr = lut_scratch_host_ptr;
    if (!lut_ptr) return -1;
#endif

    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = port->cycles ? port->cycles(port->user) : 0u;
    uint32_t total_polls = 0u;

    /* Populate 256-B identity LUT [0..255] in PL DDR4 scratch.
     * GVU LUT_DIRECT (opcode 10) indexes table[int8(x) + 128] == table[x ^ 0x80], so
     * table[i] = i transforms uint8 pixel x -> (x ^ 0x80) = int8 (zp=-128) bit-exact! */
    fill_identity_lut256(lut_ptr);
    vp1902_mem_fence();
    if (port->npu_fence) port->npu_fence(port->user);
    port->npu_write32(port->user, VP1902_DMA_IE, 0u);

    /* Load 256-B LUT into GVU VBANK1 (0x0012_0000). */
    if (run_dma1d_burst(port, lut_scratch_bus_addr, VP1902_NPU_BUS_VBANK1,
                        256u, poll_limit, &total_polls) != 0) {
        return -2;
    }

    for (uint32_t off = 0u; off < total_bytes; off += VP1902_VBANK0_CAP) {
        const uint32_t chunk = (total_bytes - off) < VP1902_VBANK0_CAP
            ? (total_bytes - off) : VP1902_VBANK0_CAP;
        const uint32_t addr = nchw_bus_addr + off;

        /* 1. Burst input chunk PL DDR4 -> GVU VBANK0 (0x0010_0000). */
        if (run_dma1d_burst(port, addr, VP1902_NPU_BUS_VBANK0,
                            chunk, poll_limit, &total_polls) != 0) {
            return -3;
        }

        /* 2. Execute GVU LUT_DIRECT (opcode 10). */
        if (off == 0u) {
            port->npu_write32(port->user, VP1902_GVU_AGU_DIM0, VP1902_GVU_LINEAR_DIM0);
            port->npu_write32(port->user, VP1902_GVU_AGU_DIM1, VP1902_GVU_LINEAR_DIM1);
            port->npu_write32(port->user, VP1902_GVU_AGU_DIM2, 0u);
            port->npu_write32(port->user, VP1902_GVU_AGU_DIM3, 0u);
        }
        port->npu_write32(port->user, VP1902_GVU_OPCODE,     VP1902_GVU_OP_LUT_DIRECT);
        port->npu_write32(port->user, VP1902_GVU_LUT_DIRECT, chunk >> 5); /* beats = bytes / 32 */
        port->npu_write32(port->user, VP1902_GVU_LUT_REG,    0x1u);
        port->npu_write32(port->user, VP1902_GVU_CTRL,       0x1u);       /* ENABLE */

        bool gvu_done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((port->npu_read32(port->user, VP1902_GVU_CTRL) & 0x2u) == 0x2u) {
                gvu_done = true;
                break;
            }
        }
        port->npu_write32(port->user, VP1902_GVU_CTRL, 0xCu); /* clear done + swap back */
        if (!gvu_done) {
            return -4;
        }

        /* 3. Stage VBANK2 -> on-chip SRAM_A in 64-B segments (Errata 1, zero PL DDR4 64-B stalls),
         *    then burst SRAM_A -> PL DDR4 in one full 128-bit DMA_1D transfer (<= 25,600 B). */
        const uint32_t n64 = chunk / VP1902_VBANK2_SEG_MAX;
        const uint32_t done64 = n64 * VP1902_VBANK2_SEG_MAX;
        if (n64 > 0u) {
            const Vp1902TdmaCopyDesc v2s = {
                VP1902_NPU_BUS_VBANK2,
                VP1902_NPU_BUS_SRAMA,
                n64, 1u, 1u,
                VP1902_VBANK2_SEG_MAX,
                VP1902_VBANK2_SEG_MAX, VP1902_VBANK2_SEG_MAX,
                0u, 0u,
                0u, 0u
            };
            if (run_tdma_copy_3d(port, &v2s, poll_limit, &total_polls, NULL, NULL) != 0) {
                return -5;
            }
        }
        if (chunk > done64) {
            if (run_dma1d_burst(port, VP1902_NPU_BUS_VBANK2 + done64,
                                VP1902_NPU_BUS_SRAMA + done64,
                                chunk - done64, poll_limit, &total_polls) != 0) {
                return -6;
            }
        }
        if (run_dma1d_burst(port, VP1902_NPU_BUS_SRAMA, addr,
                            chunk, poll_limit, &total_polls) != 0) {
            return -7;
        }
        if (service_cb) {
            service_cb(service_user);
        }
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();
    if (cycles_out) {
        *cycles_out = port->cycles ? (port->cycles(port->user) - t0) : 0u;
    }
    return 0;
}

int vp1902_nchw_xor_msb_inplace(uint8_t *nchw_buf,
                                uint32_t total_bytes,
                                vp1902_service_fn service_cb,
                                void *service_user)
{
    if (!nchw_buf || total_bytes == 0u) return -1;

    vp1902_mem_fence();
    if ((((uintptr_t)nchw_buf & 3u) == 0u) && ((total_bytes & 3u) == 0u)) {
        uint32_t *words = (uint32_t *)(void *)nchw_buf;
        const uint32_t count = total_bytes >> 2;
        for (uint32_t i = 0u; i < count; ++i) {
            words[i] ^= 0x80808080u;
            if (service_cb && ((i & 8191u) == 8191u)) {
                service_cb(service_user);
            }
        }
    } else {
        for (uint32_t i = 0u; i < total_bytes; ++i) {
            nchw_buf[i] ^= 0x80u;
            if (service_cb && ((i & 32767u) == 32767u)) {
                service_cb(service_user);
            }
        }
    }
    vp1902_mem_fence();
    return 0;
}

int vp1902_rgb888_to_nchw(const uint8_t *rgb_nhwc,
                          uint8_t *nchw_dst,
                          uint32_t width,
                          uint32_t height,
                          uint32_t encoding,
                          vp1902_service_fn service_cb,
                          void *service_user)
{
    if (!rgb_nhwc || !nchw_dst || width == 0u || height == 0u) {
        return -1;
    }
    if (encoding != VP1902_INPUT_ENC_UINT8 && encoding != VP1902_INPUT_ENC_INT8_M128) {
        return -1;
    }

    const uint32_t plane_bytes = width * height;
    const uint8_t xor_byte = (encoding == VP1902_INPUT_ENC_INT8_M128) ? 0x80u : 0x00u;
    const uint32_t xor_word = (encoding == VP1902_INPUT_ENC_INT8_M128) ? 0x80808080u : 0x00000000u;

    if (((width & 3u) == 0u) && (((uintptr_t)nchw_dst & 3u) == 0u) && ((plane_bytes & 3u) == 0u)) {
        uint32_t *dst_r = (uint32_t *)(void *)(nchw_dst);
        uint32_t *dst_g = (uint32_t *)(void *)(nchw_dst + plane_bytes);
        uint32_t *dst_b = (uint32_t *)(void *)(nchw_dst + 2u * plane_bytes);
        const uint32_t quads_per_row = width >> 2;

        if (((uintptr_t)rgb_nhwc & 3u) == 0u) {
            const uint32_t *src32 = (const uint32_t *)(const void *)rgb_nhwc;
            for (uint32_t y = 0u; y < height; ++y) {
                if (service_cb && ((y & 31u) == 0u)) {
                    service_cb(service_user);
                }
                for (uint32_t q = 0u; q < quads_per_row; ++q) {
                    const uint32_t w0 = src32[0];
                    const uint32_t w1 = src32[1];
                    const uint32_t w2 = src32[2];
                    src32 += 3;

                    const uint32_t rw = (w0 & 0x000000FFu)
                                      | ((w0 >> 16) & 0x0000FF00u)
                                      | (w1 & 0x00FF0000u)
                                      | ((w2 << 16) & 0xFF000000u);
                    const uint32_t gw = ((w0 >> 8) & 0x000000FFu)
                                      | ((w1 << 8) & 0x0000FF00u)
                                      | ((w1 >> 8) & 0x00FF0000u)
                                      | ((w2 << 8) & 0xFF000000u);
                    const uint32_t bw = ((w0 >> 16) & 0x000000FFu)
                                      | (w1 & 0x0000FF00u)
                                      | ((w2 << 16) & 0x00FF0000u)
                                      | (w2 & 0xFF000000u);
                    *dst_r++ = rw ^ xor_word;
                    *dst_g++ = gw ^ xor_word;
                    *dst_b++ = bw ^ xor_word;
                }
            }
        } else {
            const uint8_t *src = rgb_nhwc;
            for (uint32_t y = 0u; y < height; ++y) {
                if (service_cb && ((y & 31u) == 0u)) {
                    service_cb(service_user);
                }
                for (uint32_t q = 0u; q < quads_per_row; ++q) {
                    const uint32_t r0 = src[0],  g0 = src[1],  b0 = src[2];
                    const uint32_t r1 = src[3],  g1 = src[4],  b1 = src[5];
                    const uint32_t r2 = src[6],  g2 = src[7],  b2 = src[8];
                    const uint32_t r3 = src[9],  g3 = src[10], b3 = src[11];
                    src += 12;

                    *dst_r++ = (r0 | (r1 << 8) | (r2 << 16) | (r3 << 24)) ^ xor_word;
                    *dst_g++ = (g0 | (g1 << 8) | (g2 << 16) | (g3 << 24)) ^ xor_word;
                    *dst_b++ = (b0 | (b1 << 8) | (b2 << 16) | (b3 << 24)) ^ xor_word;
                }
            }
        }
    } else {
        uint8_t *dst_r = nchw_dst;
        uint8_t *dst_g = nchw_dst + plane_bytes;
        uint8_t *dst_b = nchw_dst + 2u * plane_bytes;
        const uint8_t *src = rgb_nhwc;

        for (uint32_t y = 0u; y < height; ++y) {
            if (service_cb && ((y & 31u) == 0u)) {
                service_cb(service_user);
            }
            for (uint32_t x = 0u; x < width; ++x) {
                *dst_r++ = (uint8_t)(src[0] ^ xor_byte);
                *dst_g++ = (uint8_t)(src[1] ^ xor_byte);
                *dst_b++ = (uint8_t)(src[2] ^ xor_byte);
                src += 3;
            }
        }
    }

    vp1902_mem_fence();
    return 0;
}
