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

static int run_dma1d_zero(const Vp1902NpuDmaPort *port,
                          uint32_t waddr,
                          uint32_t btt,
                          uint32_t poll_limit,
                          uint32_t *total_polls)
{
    while (btt > 0u) {
        const uint32_t chunk = (btt > VP1902_DMA1D_MAX_BTT) ? VP1902_DMA1D_MAX_BTT : btt;
        port->npu_write32(port->user, VP1902_DMA_WADDR, waddr);
        port->npu_write32(port->user, VP1902_DMA_BTT,   chunk);
        port->npu_write32(port->user, VP1902_DMA_CTRL,  0x102u); /* write-zero writer only */
        bool done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            if ((k & (VP1902_DMA_POLL_STRIDE - 1u)) == 0u || (k + 1u) == poll_limit) {
                if (total_polls) ++(*total_polls);
                if ((port->npu_read32(port->user, VP1902_DMA_ISR) & 0x2u) == 0x2u) {
                    port->npu_write32(port->user, VP1902_DMA_ISR, 0x3u);
                    done = true;
                    break;
                }
            }
        }
        if (!done) return -4;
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

/* Encodes the exact 29 SAURIA rev-2 configuration words (libsauria_cfg.h / sauria.py) for:
 *   B_w=3, B_h=1, d=1, s=3, c_til=1, k_til=3, h_til=1, w_til (multiple of 32, <= 3392),
 *   X_used=3, Y_used=32, preload_en=1 (incntlim=2, Errata-4 safe!), stream=1, cin_last=1, oc_last=0. */
static void encode_sauria_hwc_1x3_s3(uint32_t w_til, uint32_t words[29])
{
    memset(words, 0, 29u * sizeof(uint32_t));
    const uint32_t n_ctx = w_til >> 5;
    const uint32_t a_w = w_til * 3u;
    uint32_t pos = 0u;

    /* CON bank (2 words: 0x0200..0x0204) */
    sauria_pack_field(words, &pos, 2u,    18u); /* INCNTLIM = 3*1*1 - 1 */
    sauria_pack_field(words, &pos, 1u,    15u); /* ACT_REPS = cdiv(3, 3) */
    sauria_pack_field(words, &pos, n_ctx, 15u); /* WEI_REPS = cdiv(w_til, 32) * 1 */
    sauria_pack_field(words, &pos, 0u,     2u); /* THRES */
    pos = (pos + 31u) & ~31u;

    /* ACT bank (17 words: 0x0400..0x0440) */
    sauria_pack_field(words, &pos, 129u,        18u); /* XLIM = (1+31*3)+3+1-1+32 */
    sauria_pack_field(words, &pos, 32u,         18u); /* XSTEP = SRAMA_N */
    sauria_pack_field(words, &pos, a_w,         18u); /* YLIM = A_w * 1 */
    sauria_pack_field(words, &pos, a_w,         18u); /* YSTEP = A_w * 1 */
    sauria_pack_field(words, &pos, a_w,         18u); /* CHLIM = A_w * 1 * 1 */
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
    sauria_pack_field(words, &pos, 9u,          17u); /* WLIM = 3 * 3 * 1 * 1 */
    sauria_pack_field(words, &pos, 3u,          17u); /* WSTEP = k_til */
    sauria_pack_field(words, &pos, 33u,         17u); /* KLIM = SRAMB_N + 1 */
    sauria_pack_field(words, &pos, 32u,         17u); /* KSTEP = SRAMB_N */
    sauria_pack_field(words, &pos, 3u,          17u); /* TIL_KLIM = k_til */
    sauria_pack_field(words, &pos, 3u,          17u); /* TIL_KSTEP = X_used */
    sauria_pack_field(words, &pos, 0xE0000000u, 32u); /* COLS_ACTIVE = ((1<<3)-1)<<29 */
    sauria_pack_field(words, &pos, 0u,           1u); /* WALIGNED = 0 */
    pos = (pos + 31u) & ~31u;

    /* OUT bank (5 words: 0x0800..0x0810) */
    sauria_pack_field(words, &pos, n_ctx,  15u); /* NCONTEXTS */
    sauria_pack_field(words, &pos, 64u,    15u); /* CXLIM = Y_used + SRAMC_N */
    sauria_pack_field(words, &pos, 32u,    15u); /* CXSTEP = SRAMC_N */
    sauria_pack_field(words, &pos, a_w,    15u); /* CKLIM = w_til * 1 * 3 */
    sauria_pack_field(words, &pos, w_til,  15u); /* CKSTEP = w_til */
    sauria_pack_field(words, &pos, w_til,  15u); /* TIL_CYLIM = w_til */
    sauria_pack_field(words, &pos, 32u,    15u); /* TIL_CYSTEP = Y_used */
    sauria_pack_field(words, &pos, a_w,    15u); /* TIL_CKLIM = w_til * 3 */
    sauria_pack_field(words, &pos, a_w,    15u); /* TIL_CKSTEP = w_til * 3 */
    sauria_pack_field(words, &pos, 29u,     8u); /* INACTIVE_COLS = 32 - 3 */
    sauria_pack_field(words, &pos, 1u,      1u); /* PRELOAD_EN = 1 (incntlim=2, Errata-4 safe) */
    /* OUT4 bits [17]=psum_stream_en, [18]=cin_last, [19]=oc_tile_last(0 on VP1902). */
    words[28] |= (1u << 17) | (1u << 18);
}

static void write_sauria_cfg_words(const Vp1902NpuDmaPort *port, const uint32_t words[29])
{
    static const uint16_t kBase[4] = {0x0200u, 0x0400u, 0x0600u, 0x0800u};
    static const uint8_t  kCnt[4]  = {2u, 17u, 5u, 5u};
    uint32_t q = 0u;
    for (uint32_t r = 0u; r < 4u; ++r) {
        for (uint32_t j = 0u; j < kCnt[r]; ++j, ++q) {
            port->npu_write32(port->user, VP1902_SA_OFF + (uint32_t)kBase[r] + 4u * j, words[q]);
        }
    }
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
    if (!port || !port->npu_read32 || !port->npu_write32 ||
        width == 0u || height == 0u || width > 0xFFFFu || height > 0xFFFFu ||
        scratch_bus_addr == 0u) {
        return -1;
    }
    const uint32_t min_stride = width * 3u;
    if (row_stride_bytes == 0u) row_stride_bytes = min_stride;
    /* Flattened 1D systolic pass requires dense packed HWC rows and plane_bytes % 32 == 0. */
    if (row_stride_bytes != min_stride) return -2;
    if (!vp1902_check_disjoint_images(rgb_src_bus_addr, nchw_dst_bus_addr,
                                      width, height, row_stride_bytes)) {
        return -2;
    }
    const uint32_t plane_bytes = width * height;
    if ((plane_bytes & 31u) != 0u) return -2;

    /* Pick tile pixel count w_til (multiple of 32, <= 3392 so 3*(w_til/32) <= 318 <= 320 beats
     * and 3*w_til <= 10,176 B < 16 KiB SRAM_A input window). Prefer 3200 (5 rows of 640x640 -> 128 tiles). */
    uint32_t w_til = 3200u;
    if (plane_bytes <= 3392u) {
        w_til = plane_bytes;
    } else if ((plane_bytes % 3200u) != 0u) {
        w_til = 3200u;
        for (uint32_t cand = 3392u; cand >= 32u; cand -= 32u) {
            if ((plane_bytes % cand) == 0u) {
                w_til = cand;
                break;
            }
        }
    }

#ifdef FX1_VP1902
    uint8_t *scratch_ptr = scratch_host_ptr
        ? scratch_host_ptr
        : (uint8_t *)(uintptr_t)scratch_bus_addr;
#else
    uint8_t *scratch_ptr = scratch_host_ptr;
    if (!scratch_ptr) return -1;
#endif

    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : VP1902_TDMA_DEFAULT_POLL_LIMIT;
    const uint32_t t0 = port->cycles ? port->cycles(port->user) : 0u;
    uint32_t descs = 0u;
    uint32_t total_polls = 0u;

    /* Prepare one-time setup data in 4 KiB PL DDR4 scratch (total 1,920 B):
     *   +0x000 (256 B):  identity ACT LUT [0..255] -> ACT_LUT[int8(x)+128] = x ^ 0x80
     *   +0x100 (64 B):   3x3 identity weights [1,0,0, 0,1,0, 0,0,1] zero-padded to 32 B
     *   +0x140 (1280 B): 320 x Q30 scale = 0x40000000 (exact 1.0)
     *   +0x640 (320 B):  320 x shift = 30 */
    const uint32_t off_lut    = 0x000u;
    const uint32_t off_wei    = 0x100u;
    const uint32_t off_scales = 0x140u;
    const uint32_t off_shifts = 0x640u;
    const uint32_t max_beats  = (w_til >> 5) * 3u;

    fill_identity_lut256(scratch_ptr + off_lut);
    memset(scratch_ptr + off_wei, 0, 32u);
    scratch_ptr[off_wei + 0u] = 1u;
    scratch_ptr[off_wei + 4u] = 1u;
    scratch_ptr[off_wei + 8u] = 1u;
    for (uint32_t i = 0u; i < max_beats; ++i) {
        const uint32_t off = off_scales + 4u * i;
        scratch_ptr[off + 0u] = 0x00u;
        scratch_ptr[off + 1u] = 0x00u;
        scratch_ptr[off + 2u] = 0x00u;
        scratch_ptr[off + 3u] = 0x40u; /* 0x40000000 little-endian */
        scratch_ptr[off_shifts + i] = 30u;
    }
    vp1902_mem_fence();
    if (port->npu_fence) port->npu_fence(port->user);

    port->npu_write32(port->user, VP1902_DMA_IE, 0u);
    port->npu_write32(port->user, VP1902_SA_GIE, 1u);
    port->npu_write32(port->user, VP1902_SA_IE,  1u);

    /* Load LUT -> VBANK1, scales/shifts -> SBANK, identity weights -> SRAM_B ONCE for the entire frame. */
    if (run_dma1d_burst(port, scratch_bus_addr + off_lut, VP1902_NPU_BUS_VBANK1,
                        256u, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst(port, scratch_bus_addr + off_scales, VP1902_NPU_BUS_SBANK,
                        max_beats * 4u, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst(port, scratch_bus_addr + off_shifts, VP1902_NPU_BUS_SBANK + VP1902_SBANK_SHIFT_OFF,
                        max_beats, poll_limit, &total_polls) != 0) return -3;
    ++descs;
    if (run_dma1d_burst(port, scratch_bus_addr + off_wei, VP1902_NPU_BUS_SRAMB,
                        32u, poll_limit, &total_polls) != 0) return -3;
    ++descs;

    /* Preload tile 0 RGB into SRAM_A[+0x0000] and zero-fill SRAM_C before entering pipelined loop. */
    const uint32_t w0 = (plane_bytes < w_til) ? plane_bytes : w_til;
    if (run_dma1d_burst(port, rgb_src_bus_addr, VP1902_NPU_BUS_SRAMA,
                        w0 * 3u, poll_limit, &total_polls) != 0) return -4;
    ++descs;
    if (run_dma1d_zero(port, VP1902_NPU_BUS_SRAMC, (w0 >> 5) * 3u * 128u,
                       poll_limit, &total_polls) != 0) return -4;
    ++descs;

    /* Configure GVU linear AGU and reload ACT LUT ONCE (GVU CTRL 0x1 then 0xC flips SBANK twice -> preserved!). */
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM0, VP1902_GVU_LINEAR_DIM0);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM1, VP1902_GVU_LINEAR_DIM1);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM2, 0u);
    port->npu_write32(port->user, VP1902_GVU_AGU_DIM3, 0u);
    port->npu_write32(port->user, VP1902_GVU_LUT_REG,  0x1u);

    uint32_t sa_words[29];
    uint32_t prev_w_cur = 0u;
    uint32_t tile_idx = 0u;
    const uint32_t kStageOff = 0x4000u; /* Disjoint from +0x0000..+0x27BF prefetch window inside 96 KiB SRAM_A */

    for (uint32_t p0 = 0u; p0 < plane_bytes; p0 += w_til, ++tile_idx) {
        const uint32_t w_cur = (plane_bytes - p0) < w_til ? (plane_bytes - p0) : w_til;
        const uint32_t n_ctx = w_cur >> 5;

        if (w_cur != prev_w_cur) {
            encode_sauria_hwc_1x3_s3(w_cur, sa_words);
            write_sauria_cfg_words(port, sa_words);
            prev_w_cur = w_cur;
        }

        /* 1. Enable GVU GEMM_FUSED (opcode 2, skip_act=0, zp_out=0) BEFORE SAURIA START (HW ref §5.3). */
        port->npu_write32(port->user, VP1902_GVU_GEMM_FUSED, 0u);
        port->npu_write32(port->user, VP1902_GVU_OPCODE,     VP1902_GVU_OP_GEMM_FUSED);
        if (port->npu_fence) port->npu_fence(port->user);
        vp1902_mem_fence();
        port->npu_write32(port->user, VP1902_GVU_CTRL,       0x1u);

        /* 2. Wait SAURIA READY (bit 3) and launch with final-Cin trigger (bit 20) + KEEP_B (bit 18) for tile > 0. */
        bool sa_ready = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((port->npu_read32(port->user, VP1902_SA_CTRL) & 0x8u) == 0x8u) {
                sa_ready = true;
                break;
            }
        }
        if (!sa_ready) return -5;
        const uint32_t sa_start = 0x00100001u | ((tile_idx > 0u) ? (1u << 18) : 0u);
        port->npu_write32(port->user, VP1902_SA_CTRL, sa_start);
        if (port->npu_fence) port->npu_fence(port->user);
        vp1902_mem_fence();

        /* 3. Overlap next tile's DDR->SRAM_A[+0x0000] prefetch & SRAM_C zero-fill while SAURIA+GVU run! */
        const uint32_t p_next = p0 + w_cur;
        if (p_next < plane_bytes) {
            const uint32_t w_next = (plane_bytes - p_next) < w_til ? (plane_bytes - p_next) : w_til;
            if (run_dma1d_burst(port, rgb_src_bus_addr + p_next * 3u, VP1902_NPU_BUS_SRAMA,
                                w_next * 3u, poll_limit, &total_polls) != 0) return -6;
            ++descs;
            if (run_dma1d_zero(port, VP1902_NPU_BUS_SRAMC, (w_next >> 5) * 3u * 128u,
                               poll_limit, &total_polls) != 0) return -6;
            ++descs;
        }

        /* 4. Wait SAURIA DONE (SA_ISR bit 0) and GVU DONE (GVU_CTRL bit 1), then swap VBANK2 to DMA side (0xC). */
        bool sa_done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((port->npu_read32(port->user, VP1902_SA_ISR) & 0x1u) == 0x1u) {
                sa_done = true;
                break;
            }
        }
        if (!sa_done) return -7;
        port->npu_write32(port->user, VP1902_SA_ISR, 0x1u);

        bool gvu_done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            ++total_polls;
            if ((port->npu_read32(port->user, VP1902_GVU_CTRL) & 0x2u) == 0x2u) {
                gvu_done = true;
                break;
            }
        }
        port->npu_write32(port->user, VP1902_GVU_CTRL, 0xCu);
        if (!gvu_done) return -8;

        /* 5. On-chip 32-B Errata-1-safe 3D COPY: VBANK2 ([R0,G0,B0, R1,G1,B1, ...] 32-B chunks)
         *    -> SRAM_A[+0x4000] (planar [R(w_cur), G(w_cur), B(w_cur)]). Only 300 segments/tile! */
        const Vp1902TdmaCopyDesc gather = {
            VP1902_NPU_BUS_VBANK2,
            VP1902_NPU_BUS_SRAMA + kStageOff,
            n_ctx, 3u, 1u,
            32u,
            96u, 32u,
            32u, w_cur,
            0u, 0u
        };
        if (run_tdma_copy_3d(port, &gather, poll_limit, &total_polls, NULL, NULL) != 0) return -9;
        ++descs;

        /* 6. Single 3-plane 3D COPY: SRAM_A[+0x4000] -> PL DDR4 (3 full AXI bursts of w_cur bytes). */
        const Vp1902TdmaCopyDesc wb = {
            VP1902_NPU_BUS_SRAMA + kStageOff,
            nchw_dst_bus_addr + p0,
            1u, 1u, 3u,
            w_cur,
            0u, 0u,
            0u, 0u,
            w_cur, plane_bytes
        };
        if (run_tdma_copy_3d(port, &wb, poll_limit, &total_polls, service_cb, service_user) != 0) return -10;
        ++descs;
        if (service_cb) service_cb(service_user);
    }

    if (port->npu_fence) port->npu_fence(port->user);
    vp1902_mem_fence();

    if (stats) {
        stats->mode_used = VP1902_PREPROC_NPU_SAURIA_GVU;
        stats->xor_used_gvu = true;
        stats->dma_cycles = port->cycles ? (port->cycles(port->user) - t0) : 0u;
        stats->xor_cycles = 0u;
        stats->descriptors_issued = descs;
        stats->poll_reads = total_polls;
        stats->source_bus_addr = rgb_src_bus_addr;
        stats->destination_bus_addr = nchw_dst_bus_addr;
        stats->source_bytes = plane_bytes * 3u;
        stats->destination_bytes = plane_bytes * 3u;
        stats->segment_bytes = 32u;
        stats->segment_count = (plane_bytes >> 5) * 3u;
    }
    return 0;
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
