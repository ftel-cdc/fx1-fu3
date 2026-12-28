/* Host unit tests for VP1902 bare-metal preprocess (ReDMA + SRAM + GVU LUT_DIRECT XOR + SAURIA + DFC),
 * hybrid NPU+CPU YOLOv8n post-processing (PAD2D + GVU MAXPOOL 4x4 + BRAM coalesced TDMA + integer DFL/NMS),
 * README_Consumer_BBox.md 4-slot BBoxSlot ring, and full 108-step relocated CDG1/MDP2 whole-graph runner. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "PostProcYolov8.h"
#include "Vp1902GraphRunner.h"
#include "Vp1902ModelPkg.h"
#include "Vp1902OutputRing.h"
#include "Vp1902Preprocess.h"
#include "Vp1902YoloPostproc.h"

namespace {

static uint8_t *g_cd_host_base = nullptr;
static uint32_t g_cd_bus_base = 0u;
static uint32_t g_cd_bus_size = 0u;

} // namespace

extern "C" uint8_t *cd_host_ptr(uint32_t addr)
{
    assert(g_cd_host_base != nullptr);
    assert(addr >= g_cd_bus_base && (addr - g_cd_bus_base) < g_cd_bus_size);
    return g_cd_host_base + (addr - g_cd_bus_base);
}

namespace {

static uint32_t g_service_calls = 0u;
void testServiceCb(void *user)
{
    (void)user;
    ++g_service_calls;
}

void testPreprocess(void)
{
    const uint32_t W = 8u, H = 4u, plane = W * H;
    std::vector<uint8_t> rgb(plane * 3u);
    for (uint32_t i = 0u; i < plane; ++i) {
        rgb[3u * i + 0u] = static_cast<uint8_t>((i * 7u + 1u) & 0xFFu);
        rgb[3u * i + 1u] = static_cast<uint8_t>((i * 13u + 5u) & 0xFFu);
        rgb[3u * i + 2u] = static_cast<uint8_t>((i * 29u + 9u) & 0xFFu);
    }

    std::vector<uint8_t> nchw(plane * 3u, 0x55u);
    g_service_calls = 0u;
    assert(vp1902_rgb888_to_nchw(rgb.data(), nchw.data(), W, H,
                                 VP1902_INPUT_ENC_INT8_M128, testServiceCb, nullptr) == 0);
    assert(g_service_calls >= 1u);
    for (uint32_t i = 0u; i < plane; ++i) {
        assert(nchw[0u * plane + i] == static_cast<uint8_t>(rgb[3u * i + 0u] ^ 0x80u));
        assert(nchw[1u * plane + i] == static_cast<uint8_t>(rgb[3u * i + 1u] ^ 0x80u));
        assert(nchw[2u * plane + i] == static_cast<uint8_t>(rgb[3u * i + 2u] ^ 0x80u));
    }

    assert(vp1902_rgb888_to_nchw(rgb.data(), nchw.data(), W, H,
                                 VP1902_INPUT_ENC_UINT8, nullptr, nullptr) == 0);
    for (uint32_t i = 0u; i < plane; ++i) {
        assert(nchw[0u * plane + i] == rgb[3u * i + 0u]);
        assert(nchw[1u * plane + i] == rgb[3u * i + 1u]);
        assert(nchw[2u * plane + i] == rgb[3u * i + 2u]);
    }

    const uint32_t W2 = 5u, H2 = 3u, plane2 = W2 * H2;
    std::vector<uint8_t> rgb2(plane2 * 3u);
    std::vector<uint8_t> nchw2(plane2 * 3u);
    for (uint32_t i = 0u; i < plane2 * 3u; ++i) rgb2[i] = static_cast<uint8_t>(i * 3u);
    assert(vp1902_rgb888_to_nchw(rgb2.data(), nchw2.data(), W2, H2,
                                 VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
    for (uint32_t i = 0u; i < plane2; ++i) {
        assert(nchw2[0u * plane2 + i] == static_cast<uint8_t>(rgb2[3u * i + 0u] ^ 0x80u));
        assert(nchw2[1u * plane2 + i] == static_cast<uint8_t>(rgb2[3u * i + 1u] ^ 0x80u));
        assert(nchw2[2u * plane2 + i] == static_cast<uint8_t>(rgb2[3u * i + 2u] ^ 0x80u));
    }
    printf("PASS testPreprocess (cpu_packed32 + scalar + INT8_M128 + UINT8)\n");
}

struct MockTdmaDescriptor {
    uint32_t raddr;
    uint32_t waddr;
    uint32_t cnt01;
    uint32_t n2;
    uint32_t row_bytes;
    uint32_t rs0;
    uint32_t ws0;
    uint32_t rs1;
    uint32_t ws1;
    uint32_t rs2;
    uint32_t ws2;
};

/* Register-level VP1902 SAURIA (32x32 ping-pong) + ReDMA + GVU (GEMM_FUSED & LUT_DIRECT) simulator. */
struct MockTdmaHw {
    uint8_t *ddr;
    uint32_t bus_base;
    uint32_t bus_size;
    std::vector<uint8_t> bram;
    uint32_t bram_base;
    std::vector<uint8_t> sram_a[2];
    std::vector<uint8_t> sram_b[2];
    std::vector<uint8_t> sram_c[2];
    std::vector<uint8_t> vbank0;
    std::vector<uint8_t> vbank1[2];
    std::vector<uint8_t> vbank2[2];
    std::vector<uint8_t> sbank[2];
    uint32_t sa_a_sel; /* DMA-side bank index (0 or 1); NPU core reads 1 - sel */
    uint32_t sa_b_sel;
    uint32_t sa_c_sel;
    uint32_t gvu_sel;  /* DMA-side bank index for VBANK1/VBANK2/SBANK */
    uint32_t sa_words[29];
    uint32_t dfc_shadow[113];
    uint32_t dfc_ctrl;
    uint32_t dfc_isr;
    uint32_t dfc_runs;
    uint32_t sa_isr;
    uint32_t sauria_runs;
    uint8_t  gvu_lut[256];
    uint32_t gvu_ctrl;
    uint32_t gvu_opcode;
    uint32_t gvu_gemm_fused;
    uint32_t gvu_pooling;
    uint32_t gvu_agu[4];
    uint32_t gvu_lut_beats;
    bool     gvu_lut_reload_pending;
    uint32_t gvu_runs;
    uint32_t gvu_maxpool_runs;
    uint32_t gvu_maxpool_vpr; /* 1 = packed (509ede1 real silicon, default), 3 = tile */
    uint32_t pad2d_runs;
    uint32_t dma_raddr;
    uint32_t dma_waddr;
    uint32_t dma_btt;
    uint32_t dma_ie;
    uint32_t dma_ie_writes;
    uint32_t dma_isr;
    uint32_t regs[0x44 / 4];
    uint32_t tdma_ctrl;
    uint32_t dma_isr_clears;
    uint32_t starts;
    uint32_t dma1d_starts;
    uint32_t done_clears;
    uint32_t bram_accesses;
    uint32_t polls_before_done;
    uint32_t cur_polls;
    uint32_t cycles;
    uint32_t vbank2_clean_max;    /* 0 -> default 64 B; >64 allows on-chip burst; if >clean_max and corrupt=true injects Errata-1 */
    bool     vbank2_errata_corrupt;
    bool     dma1d_in_flight;     /* True between DMA_CTRL=0x3 launch and DMA_ISR=0x3 sync */
    uint32_t async_overlaps;      /* Count of GVU_CTRL=0x4 / SA_ISR=0x1 / SA_READY ops overlapped with async DMA_1D */
    std::vector<MockTdmaDescriptor> tdma_descriptors;
};

uint8_t *mockBusResolve(MockTdmaHw *hw, uint32_t addr, uint32_t bytes)
{
    if (addr < 0x40000u) {
        assert(addr + bytes <= hw->sram_a[hw->sa_a_sel].size());
        return hw->sram_a[hw->sa_a_sel].data() + addr;
    }
    if (addr >= 0x40000u && addr < 0x80000u) {
        const uint32_t off = addr - 0x40000u;
        assert(off + bytes <= hw->sram_b[hw->sa_b_sel].size());
        return hw->sram_b[hw->sa_b_sel].data() + off;
    }
    if (addr >= 0x80000u && addr < 0xC0000u) {
        const uint32_t off = addr - 0x80000u;
        assert(off + bytes <= hw->sram_c[hw->sa_c_sel].size());
        return hw->sram_c[hw->sa_c_sel].data() + off;
    }
    if (addr >= 0x100000u && addr < 0x120000u) {
        const uint32_t off = addr - 0x100000u;
        assert(off + bytes <= hw->vbank0.size());
        return hw->vbank0.data() + off;
    }
    if (addr >= 0x120000u && addr < 0x140000u) {
        const uint32_t off = addr - 0x120000u;
        assert(off + bytes <= hw->vbank1[hw->gvu_sel].size());
        return hw->vbank1[hw->gvu_sel].data() + off;
    }
    if (addr >= 0x140000u && addr < 0x180000u) {
        const uint32_t off = addr - 0x140000u;
        assert(off + bytes <= hw->vbank2[hw->gvu_sel].size());
        return hw->vbank2[hw->gvu_sel].data() + off;
    }
    if (addr >= 0x180000u && addr < 0x1C0000u) {
        const uint32_t off = addr - 0x180000u;
        assert(off + bytes <= hw->sbank[hw->gvu_sel].size());
        return hw->sbank[hw->gvu_sel].data() + off;
    }
    if (!hw->bram.empty() && addr >= hw->bram_base && addr < hw->bram_base + hw->bram.size()) {
        const uint32_t off = addr - hw->bram_base;
        assert(off + bytes <= hw->bram.size());
        ++hw->bram_accesses;
        return hw->bram.data() + off;
    }
    assert(addr >= hw->bus_base && addr + bytes <= hw->bus_base + hw->bus_size);
    return hw->ddr + (addr - hw->bus_base);
}

uint32_t mockTdmaRead(void *u, uint32_t off)
{
    MockTdmaHw *hw = static_cast<MockTdmaHw *>(u);
    /* Must NEVER probe removed TDMA_ID register 0x300C4! */
    assert(off != 0x300C4u);
    if (off == 0x0000u) return hw->dfc_ctrl;
    if (off == 0x000Cu) return hw->dfc_isr;
    if (off >= 0x0010u && off < 0x0010u + 113u * 4u) {
        return hw->dfc_shadow[(off - 0x0010u) / 4u];
    }
    if (off == 0x10000u) return 0xAC00000Cu; /* SA_CTRL: ID=0xAC, IDLE=1, READY=1 */
    if (off == 0x1000Cu) return hw->sa_isr;
    if (off == 0x20000u) return hw->gvu_ctrl;
    if (off == 0x3000Cu) return hw->dma_isr;
    if (off == 0x30080u) {
        if ((hw->tdma_ctrl & 0x2u) != 0u && (hw->tdma_ctrl & 0x4u) == 0u &&
            ++hw->cur_polls >= hw->polls_before_done) {
            hw->tdma_ctrl = 0x4u;
        }
        return hw->tdma_ctrl;
    }
    assert(off >= 0x30080u && off <= 0x300C0u);
    return hw->regs[(off - 0x30080u) / 4u];
}

void mockTdmaWrite(void *u, uint32_t off, uint32_t val)
{
    MockTdmaHw *hw = static_cast<MockTdmaHw *>(u);
    assert(off != 0x300C4u);
    /* DFC register page (0x0000..0x01D0, 113 shadow words on 509ede1) */
    if (off < 0x10000u) {
        if (off == 0x0008u) return; /* DF_IE */
        if (off == 0x000Cu) { hw->dfc_isr &= ~val; return; }
        if (off >= 0x0010u && off < 0x0010u + 113u * 4u) {
            hw->dfc_shadow[(off - 0x0010u) / 4u] = val;
            return;
        }
        if (off == 0x0000u) {
            if (val & 0x2u) { hw->dfc_ctrl &= ~0x2u; return; }
            if (val & 0x1u) {
                /* Authentic 509ede1 DFC GEMM_FUSED playback matching Q3/dfc.py::_play_gemm_fused()
                 * PLUS authentic errata_dfc_send_c_spill (DMA_SEND_C overwrites START_C every tile)! */
                auto gw = [&](uint32_t doff) -> uint32_t { return hw->dfc_shadow[(doff - 0x0010u) / 4u]; };
                assert(gw(0x0B0u) == 0u);          /* OP_GEMM_FUSED */
                assert(gw(0x0ACu) == 0x03810000u); /* loop_order=1, Cw/Ch/Ck_eq=1 */
                const uint32_t xl = gw(0x010u) & 0xFFFFu;
                const uint32_t yl = gw(0x010u) >> 16;
                const uint32_t cl = gw(0x014u) & 0xFFFFu;
                const uint32_t kl = gw(0x014u) >> 16;
                assert(yl == 0u && cl == 0u && kl == 0u);
                assert(gw(0x064u) == xl);          /* TILE_LIM */
                const uint32_t ct = gw(0x050u);
                assert(ct == 32u);
                const uint32_t cw0 = gw(0x0B4u);
                const uint32_t cw23 = gw(0x0B4u + 4u * 23u);
                const uint32_t cw24 = gw(0x0B4u + 4u * 24u);
                const uint32_t cw28 = gw(0x0B4u + 4u * 28u);
                assert((cw23 & 1u) == 1u);         /* WALIGNED = 1 */
                assert(((cw28 >> 15) & 1u) == 0u); /* preload_en = 0 */
                assert(((cw28 >> 17) & 1u) == 1u); /* psum_stream_en = 1 */
                assert(((cw28 >> 18) & 1u) == 0u); /* cin_last = 0 (DFC drives SA_CTRL[20]) */
                const uint32_t c_in = ((cw0 & 0x3FFFFu) + 1u) / 3u;
                const uint32_t wv = cw24 & 0x7FFFu;
                const uint32_t w_sub = wv * 32u;
                const uint32_t a_w = w_sub * 3u;
                const uint32_t tile_bytes = gw(0x054u);
                assert(tile_bytes == c_in * a_w);
                assert(gw(0x034u) == ct * 3u * c_in);
                assert(gw(0x12Cu) == 1u);          /* LUT_REG */
                const uint32_t gfr = gw(0x130u);
                assert((gfr & 0x80u) != 0u);       /* OPGEN COPY writeback */
                const bool skip_act = (gfr & 1u) != 0u;
                const int32_t zp_out = static_cast<int8_t>((gfr >> 8) & 0xFFu);
                assert(gw(0x080u) == 256u);        /* V1_BTT */
                const uint8_t *lut = mockBusResolve(hw, gw(0x0A4u), 256u);
                const uint32_t sb_btt = gw(0x068u);
                assert(sb_btt == 2456u + ct * wv);
                const uint32_t c_dma_bytes = 4u * gw(0x020u);
                assert(c_dma_bytes >= 16u && c_dma_bytes <= 40960u);
                const uint32_t d0_s = gw(0x158u) & 0x3FFu;
                const uint32_t d1_s = gw(0x15Cu) & 0x3FFu;
                const uint32_t n0 = gw(0x17Cu) & 0xFFFFu;
                const uint32_t n1 = gw(0x17Cu) >> 16;
                const uint32_t n2 = gw(0x180u) & 0xFFFFu;
                const uint32_t row_b = gw(0x188u);
                const uint32_t rs0 = gw(0x18Cu), ws0 = gw(0x190u);
                const uint32_t rs1 = gw(0x194u), ws1 = gw(0x198u);
                const uint32_t rs2 = gw(0x19Cu), ws2 = gw(0x1A0u);
                assert(gw(0x174u) == 0x00140000u);
                uint32_t waddr = gw(0x0A8u);
                std::vector<uint8_t> v2(32768u, 0x77u);
                for (uint32_t xi = 0u; xi <= xl; ++xi) {
                    /* Resolve B, SBANK, C from active DMA-side bank on EVERY tile (proves dual-bank SRAM_A preload!) */
                    const int8_t *b_ptr = reinterpret_cast<const int8_t *>(mockBusResolve(hw, gw(0x05Cu), gw(0x034u)));
                    const uint8_t *sb = mockBusResolve(hw, gw(0x09Cu), sb_btt);
                    const uint32_t *scales = reinterpret_cast<const uint32_t *>(sb);
                    const uint8_t *shifts = sb + 2456u;
                    uint8_t *c_ptr = mockBusResolve(hw, gw(0x060u), c_dma_bytes);
                    const uint32_t a_addr = gw(0x058u) + xi * gw(0x024u);
                    const int8_t *a_ptr = reinterpret_cast<const int8_t *>(mockBusResolve(hw, a_addr, tile_bytes));
                    /* Verify START_C never aliases A or on-chip constants! */
                    if (gw(0x060u) < 0x40000u) assert(gw(0x060u) >= tile_bytes);
                    /* Inject errata_dfc_send_c_spill: overwrite START_C with non-zero PSUMs every tile! */
                    memset(c_ptr, static_cast<int>(0x5Au ^ (xi & 0xFFu)), c_dma_bytes);
                    uint32_t pkt = 0u;
                    for (uint32_t jj = 0u; jj < wv; ++jj) {
                        for (uint32_t k = 0u; k < ct; ++k, ++pkt) {
                            const uint32_t v2_vec = k * d0_s + jj * d1_s;
                            const int64_t sc = static_cast<int32_t>(scales[pkt]);
                            const uint32_t sh = shifts[pkt];
                            for (uint32_t l = 0u; l < 32u; ++l) {
                                const uint32_t px = jj * 32u + l;
                                int32_t acc = 0; /* preload_en == 0 */
                                for (uint32_t ci = 0u; ci < c_in; ++ci) {
                                    for (uint32_t tap = 0u; tap < 3u; ++tap) {
                                        acc += int32_t(a_ptr[ci * a_w + px * 3u + tap]) *
                                               int32_t(b_ptr[(ci * 3u + tap) * ct + k]);
                                    }
                                }
                                int64_t q = (int64_t(acc) * sc) >> sh;
                                q += zp_out;
                                if (q < -128) q = -128;
                                if (q > 127) q = 127;
                                const int8_t q8 = static_cast<int8_t>(q);
                                v2[v2_vec * 32u + l] = skip_act
                                    ? static_cast<uint8_t>(q8)
                                    : lut[static_cast<uint32_t>(int32_t(q8) + 128)];
                            }
                        }
                    }
                    for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                        for (uint32_t i1 = 0u; i1 < n1; ++i1) {
                            for (uint32_t i0 = 0u; i0 < n0; ++i0) {
                                const uint32_t so = i0 * rs0 + i1 * rs1 + i2 * rs2;
                                const uint32_t da = waddr + i0 * ws0 + i1 * ws1 + i2 * ws2;
                                assert(so + row_b <= v2.size());
                                uint8_t *dst_p = mockBusResolve(hw, da, row_b);
                                memcpy(dst_p, v2.data() + so, row_b);
                            }
                        }
                    }
                    waddr += gw(0x08Cu); /* V2_SRC */
                    hw->sa_a_sel ^= 1u;  /* Simulate DFC flipping SRAM_A ping-pong every tile! */
                }
                hw->dfc_ctrl = 0x2u;
                hw->dfc_isr = 0x1u;
                hw->dma_isr = 0x3u;
                hw->tdma_ctrl = 0x4u;
                hw->sa_isr = 0x1u;
                hw->gvu_ctrl = 0x2u;
                ++hw->dfc_runs;
                hw->cycles += (xl + 1u) * (1500u + c_dma_bytes / 4u);
            }
            return;
        }
        return;
    }
    /* SAURIA register page (0x10000..0x10810) */
    if (off >= 0x10000u && off < 0x20000u) {
        if (off == 0x10004u || off == 0x10008u) return; /* SA_GIE / SA_IE */
        if (off == 0x1000Cu) { hw->sa_isr &= ~val; return; }
        if (off >= 0x10200u && off < 0x10208u) { hw->sa_words[(off - 0x10200u) / 4u] = val; return; }
        if (off >= 0x10400u && off < 0x10444u) { hw->sa_words[2u + (off - 0x10400u) / 4u] = val; return; }
        if (off >= 0x10600u && off < 0x10614u) { hw->sa_words[19u + (off - 0x10600u) / 4u] = val; return; }
        if (off >= 0x10800u && off < 0x10814u) { hw->sa_words[24u + (off - 0x10800u) / 4u] = val; return; }
        if (off == 0x10000u && (val & (1u << 16)) != 0u && (val & 0x1u) == 0u) {
            /* Manual buffer-switch (SA_CTRL[16]=1): flip ping-pong banks unless KEEP[17..19] set. */
            if (!(val & (1u << 17))) hw->sa_a_sel ^= 1u;
            if (!(val & (1u << 18))) hw->sa_b_sel ^= 1u;
            if (!(val & (1u << 19))) hw->sa_c_sel ^= 1u;
            return;
        }
        if (off == 0x10000u && (val & 0x1u)) {
            assert(!hw->dma1d_in_flight); /* Async DMA_1D prefetch MUST sync before SAURIA START flips SRAM_A! */
            /* Flip ping-pong banks unless KEEP bit set ([17]=A, [18]=B, [19]=C). */
            if (!(val & (1u << 17))) hw->sa_a_sel ^= 1u;
            if (!(val & (1u << 18))) hw->sa_b_sel ^= 1u;
            if (!(val & (1u << 19))) hw->sa_c_sel ^= 1u;
            const uint32_t npu_a = 1u - hw->sa_a_sel;
            const uint32_t npu_b = 1u - hw->sa_b_sel;
            const uint32_t npu_c = 1u - hw->sa_c_sel;
            const uint32_t incntlim = hw->sa_words[0] & 0x3FFFFu;
            const uint32_t c_in = (incntlim + 1u) / 3u;
            const uint32_t k_til = c_in * 3u;
            const uint32_t n_ctx = hw->sa_words[24] & 0x7FFFu;
            const uint32_t w_sub = n_ctx * 32u;
            const uint32_t a_w = w_sub * 3u;
            assert((val & (1u << 20)) != 0u);          /* final-Cin stream trigger */
            assert((hw->gvu_ctrl & 0x1u) != 0u);       /* GVU must be enabled before SAURIA START */
            assert(hw->gvu_opcode == 0x2u);            /* GVU_GEMM_FUSED */
            const uint32_t gvu_bank = 1u - hw->gvu_sel;
            if (hw->gvu_lut_reload_pending) {
                memcpy(hw->gvu_lut, hw->vbank1[gvu_bank].data(), 256u);
                hw->gvu_lut_reload_pending = false;
            }
            const int8_t *a_ptr = reinterpret_cast<const int8_t *>(hw->sram_a[npu_a].data());
            const int8_t *b_ptr = reinterpret_cast<const int8_t *>(hw->sram_b[npu_b].data());
            const int32_t *c_ptr = reinterpret_cast<const int32_t *>(hw->sram_c[npu_c].data());
            const uint32_t *scales = reinterpret_cast<const uint32_t *>(hw->sbank[gvu_bank].data());
            const uint8_t *shifts = hw->sbank[gvu_bank].data() + 2456u;
            uint8_t *v2_out = hw->vbank2[gvu_bank].data();
            const bool preload = ((hw->sa_words[28] >> 15) & 1u) != 0u;
            const bool skip_act = (hw->gvu_gemm_fused & 1u) != 0u;
            const int32_t zp_out = static_cast<int8_t>((hw->gvu_gemm_fused >> 8) & 0xFFu);
            /* Authentic GVU 4D AGU vector-address generator (soc_vp1902.h:57):
             * DIMn: [9:0] stride (32-B vectors), [23:16] inclusive rep_lim. */
            const uint32_t s0 = hw->gvu_agu[0] & 0x3FFu;
            const uint32_t r0 = ((hw->gvu_agu[0] >> 16) & 0xFFu) + 1u;
            const uint32_t s1 = hw->gvu_agu[1] & 0x3FFu;
            const uint32_t r1 = ((hw->gvu_agu[1] >> 16) & 0xFFu) + 1u;
            uint32_t pkt = 0u;
            for (uint32_t j = 0u; j < n_ctx; ++j) {
                for (uint32_t k = 0u; k < k_til; ++k, ++pkt) {
                    const uint32_t i0 = pkt % r0;
                    const uint32_t i1 = (pkt / r0) % r1;
                    const uint32_t v2_vec = i0 * s0 + i1 * s1;
                    assert((v2_vec + 1u) * 32u <= hw->vbank2[gvu_bank].size());
                    const int64_t sc = static_cast<int32_t>(scales[pkt]);
                    const uint32_t sh = shifts[pkt];
                    for (uint32_t l = 0u; l < 32u; ++l) {
                        const uint32_t px = j * 32u + l;
                        int32_t acc = preload ? c_ptr[k * w_sub + px] : 0;
                        for (uint32_t ci = 0u; ci < c_in; ++ci) {
                            for (uint32_t tap = 0u; tap < 3u; ++tap) {
                                acc += int32_t(a_ptr[ci * a_w + px * 3u + tap]) *
                                       int32_t(b_ptr[(ci * 3u + tap) * k_til + k]);
                            }
                        }
                        int64_t q = (int64_t(acc) * sc) >> sh;
                        q += zp_out;
                        if (q < -128) q = -128;
                        if (q > 127) q = 127;
                        const int8_t q8 = static_cast<int8_t>(q);
                        v2_out[v2_vec * 32u + l] = skip_act
                            ? static_cast<uint8_t>(q8)
                            : hw->gvu_lut[static_cast<uint32_t>(int32_t(q8) + 128)];
                    }
                }
            }
            hw->sa_isr = 0x1u;
            hw->gvu_ctrl = 0x2u; /* GVU DONE */
            ++hw->sauria_runs;
            ++hw->gvu_runs;
            hw->cycles += n_ctx * (preload ? 295u : 228u) + 500u;
            return;
        }
        return;
    }
    /* GVU register page (0x20000..0x20044) */
    if (off >= 0x20000u && off <= 0x20044u) {
        if (off == 0x20004u) { hw->gvu_opcode = val; return; }
        if (off == 0x20008u) {
            if (val & 1u) hw->gvu_lut_reload_pending = true;
            return;
        }
        if (off == 0x2000Cu) { hw->gvu_gemm_fused = val; return; }
        if (off == 0x20030u) { hw->gvu_pooling = val; return; }
        if (off >= 0x20034u && off <= 0x20040u) {
            hw->gvu_agu[(off - 0x20034u) / 4u] = val;
            return;
        }
        if (off == 0x20044u) { hw->gvu_lut_beats = val; return; }
        if (off == 0x20000u) {
            if (val == 0x1u) {
                assert(!hw->dma1d_in_flight); /* Never swap GVU banks while DMA is active! */
                /* Rising edge of GVU ENABLE swaps VBANK1/VBANK2/SBANK ping-pong buffers. */
                hw->gvu_sel ^= 1u;
                const uint32_t gvu_bank = 1u - hw->gvu_sel;
                if (hw->gvu_opcode == 0xAu) {
                    /* LUT_DIRECT (opcode 10): out[i] = lut[int8(in[i]) + 128] */
                    if (hw->gvu_lut_reload_pending) {
                        memcpy(hw->gvu_lut, hw->vbank1[gvu_bank].data(), 256u);
                        hw->gvu_lut_reload_pending = false;
                    }
                    assert(hw->gvu_agu[0] == 0x00FF0001u && hw->gvu_agu[1] == 0x00030100u);
                    const uint32_t nbytes = hw->gvu_lut_beats * 32u;
                    assert(nbytes > 0u && nbytes <= hw->vbank0.size());
                    for (uint32_t i = 0u; i < nbytes; ++i) {
                        const uint32_t idx = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(hw->vbank0[i])) + 128);
                        hw->vbank2[gvu_bank][i] = hw->gvu_lut[idx];
                    }
                    hw->gvu_ctrl = 0x2u; /* DONE */
                    ++hw->gvu_runs;
                    hw->cycles += hw->gvu_lut_beats + 32u;
                } else if (hw->gvu_opcode == 0x7u) {
                    /* GVU MAXPOOL 4x4 stride-4 (exact Q3 Step 108 regs -> VBANK2 packed vpr=1,lpt=32 on 509ede1, or tile vpr=3,lpt=8) */
                    assert(hw->gvu_pooling == 0x00000012u);
                    assert(hw->gvu_agu[0] == 0x00030003u);
                    assert(hw->gvu_agu[1] == 0x00020001u);
                    assert(hw->gvu_agu[2] == 0x001A000Cu);
                    assert(hw->gvu_agu[3] == 0x00010144u);
                    const uint32_t vpr = (hw->gvu_maxpool_vpr == 3u) ? 3u : 1u;
                    const uint32_t lpt = (vpr == 3u) ? 8u : 32u;
                    const uint32_t n_u = (vpr == 3u) ? 24u : 20u;
                    /* Leave bytes past written region untouched (simulates stale VBANK2 like real silicon!). */
                    memset(hw->vbank2[gvu_bank].data(), 0x80, 2u * 27u * vpr * 32u);
                    for (uint32_t c = 0u; c < 2u; ++c) {
                        for (uint32_t R = 0u; R < 27u; ++R) {
                            for (uint32_t U = 0u; U < n_u; ++U) {
                                int8_t mx = -128;
                                for (uint32_t dr = 0u; dr < 4u; ++dr) {
                                    for (uint32_t du = 0u; du < 4u; ++du) {
                                        const uint32_t off_in = (c * 108u + 4u * R + dr) * 96u + 4u * U + du;
                                        const int8_t v = static_cast<int8_t>(hw->vbank0[off_in]);
                                        if (v > mx) mx = v;
                                    }
                                }
                                const uint32_t out_off = ((c * 27u + R) * vpr + U / lpt) * 32u + (U % lpt);
                                hw->vbank2[gvu_bank][out_off] = static_cast<uint8_t>(mx);
                            }
                        }
                    }
                    hw->gvu_ctrl = 0x2u;
                    ++hw->gvu_runs;
                    ++hw->gvu_maxpool_runs;
                    hw->cycles += 1000u;
                } else {
                    /* GEMM_FUSED (opcode 2): waits for SAURIA START stream. */
                    assert(hw->gvu_opcode == 0x2u);
                    hw->gvu_ctrl = 0x1u;
                }
            } else if (val == 0x4u) {
                /* Clear DONE only (NO buffer swap — safe while async DMA_1D writes SRAM_A!) */
                hw->gvu_ctrl = 0u;
                if (hw->dma1d_in_flight) ++hw->async_overlaps;
            } else if (val == 0x8u) {
                assert(!hw->dma1d_in_flight);
                /* Force scratchpad buffer swap only (used to populate both SBANK halves at init) */
                hw->gvu_sel ^= 1u;
            } else if (val == 0xCu) {
                assert(!hw->dma1d_in_flight);
                hw->gvu_ctrl = 0u;
                hw->gvu_sel ^= 1u; /* force swap exposes VBANK2 to DMA side & restores SBANK */
            }
            return;
        }
    }
    if (off == 0x30000u) {
        if ((val & 0x102u) == 0x102u) {
            /* Ordinary DMA write-zero (writer only -> ISR bit 1). */
            assert(hw->dma_btt > 0u && hw->dma_btt <= 65536u);
            uint8_t *dst = mockBusResolve(hw, hw->dma_waddr, hw->dma_btt);
            memset(dst, 0, hw->dma_btt);
            hw->dma_isr |= 0x2u;
            ++hw->dma1d_starts;
            hw->cycles += hw->dma_btt / 16u + 16u;
        } else if ((val & 0x3u) == 0x3u) {
            /* Enforce 64 KiB Ordinary DMA cap and Errata-1 (VBANK read <= 64 B). */
            assert(hw->dma_btt > 0u && hw->dma_btt <= 65536u);
            if (hw->dma_raddr >= 0x100000u && hw->dma_raddr < 0x180000u) {
                const uint32_t vcap = hw->vbank2_clean_max ? hw->vbank2_clean_max : 64u;
                assert(hw->dma_btt <= vcap);
            }
            uint8_t *src = mockBusResolve(hw, hw->dma_raddr, hw->dma_btt);
            uint8_t *dst = mockBusResolve(hw, hw->dma_waddr, hw->dma_btt);
            memcpy(dst, src, hw->dma_btt);
            hw->dma_isr = 0x3u;
            hw->dma1d_in_flight = true;
            ++hw->dma1d_starts;
            hw->cycles += hw->dma_btt / 8u + 32u;
        }
        return;
    }
    if (off == 0x30004u) {
        hw->dma_ie = val;
        ++hw->dma_ie_writes;
        return;
    }
    if (off == 0x3000Cu) {
        if ((val & 0x3u) != 0u) {
            hw->dma_isr &= ~(val & 0x3u);
            if ((val & 0x3u) == 0x3u) hw->dma1d_in_flight = false;
            ++hw->dma_isr_clears;
        }
        return;
    }
    if (off == 0x30010u) { hw->dma_raddr = val; return; }
    if (off == 0x30020u) { hw->dma_waddr = val; return; }
    if (off == 0x30030u) { hw->dma_btt = val; return; }
    assert(off >= 0x30080u && off <= 0x300C0u);
    if (off == 0x30080u) {
        if (val & 0x2u) {
            hw->tdma_ctrl &= ~0x4u;
            hw->cur_polls = 0u;
            ++hw->done_clears;
            return;
        }
        if (val & 0x1u) {
            assert(!hw->dma1d_in_flight); /* ReDMA is single-channel: never overlap TDMA & DMA_1D! */
            const uint32_t op_word = hw->regs[0x04 / 4];
            const uint32_t op = op_word & 0x3u;
            assert(op == 0u || op == 2u);
            const uint32_t raddr = hw->regs[0x08 / 4];
            const uint32_t waddr = hw->regs[0x0C / 4];
            const uint32_t cnt01 = hw->regs[0x10 / 4];
            const uint32_t n0 = cnt01 & 0xFFFFu;
            const uint32_t n1 = (cnt01 >> 16) & 0xFFFFu;
            const uint32_t n2 = hw->regs[0x14 / 4] & 0xFFFFu;
            const uint32_t row_b = hw->regs[0x1C / 4];
            const int32_t rs0 = static_cast<int32_t>(hw->regs[0x20 / 4]);
            const int32_t ws0 = static_cast<int32_t>(hw->regs[0x24 / 4]);
            const int32_t rs1 = static_cast<int32_t>(hw->regs[0x28 / 4]);
            const int32_t ws1 = static_cast<int32_t>(hw->regs[0x2C / 4]);
            const int32_t rs2 = static_cast<int32_t>(hw->regs[0x30 / 4]);
            const int32_t ws2 = static_cast<int32_t>(hw->regs[0x34 / 4]);
            hw->tdma_descriptors.push_back({
                raddr, waddr, cnt01, n2, row_b,
                static_cast<uint32_t>(rs0), static_cast<uint32_t>(ws0),
                static_cast<uint32_t>(rs1), static_cast<uint32_t>(ws1),
                static_cast<uint32_t>(rs2), static_cast<uint32_t>(ws2)});
            if (op == 2u) {
                /* Authentic TDMA_OP=2 PAD2D hardware sequencer */
                const uint32_t pad_t = (op_word >> 2) & 0xFFu;
                const uint32_t pad_b = (op_word >> 10) & 0xFFu;
                const uint8_t  fill  = static_cast<uint8_t>((op_word >> 24) & 0xFFu);
                const uint32_t pad_l = hw->regs[0x38 / 4];
                const uint32_t pad_r = hw->regs[0x3C / 4];
                const uint32_t full_row = hw->regs[0x40 / 4];
                assert(n0 == 1u);
                assert(pad_l + row_b + pad_r == full_row);
                for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                    const uint32_t s_pl = raddr + static_cast<uint32_t>(int32_t(i2) * rs2);
                    const uint32_t d_pl = waddr + static_cast<uint32_t>(int32_t(i2) * ws2);
                    for (uint32_t r = 0u; r < pad_t; ++r) {
                        uint8_t *dp = mockBusResolve(hw, d_pl + static_cast<uint32_t>(int32_t(r) * ws1), full_row);
                        memset(dp, fill, full_row);
                    }
                    for (uint32_t i1 = 0u; i1 < n1; ++i1) {
                        const uint32_t sr = s_pl + static_cast<uint32_t>(int32_t(i1) * rs1);
                        const uint32_t dr = d_pl + static_cast<uint32_t>(int32_t(pad_t + i1) * ws1);
                        uint8_t *dp = mockBusResolve(hw, dr, full_row);
                        const uint8_t *sp = mockBusResolve(hw, sr, row_b);
                        if (pad_l) memset(dp, fill, pad_l);
                        memcpy(dp + pad_l, sp, row_b);
                        if (pad_r) memset(dp + pad_l + row_b, fill, pad_r);
                    }
                    for (uint32_t r = 0u; r < pad_b; ++r) {
                        const uint32_t dr = d_pl + static_cast<uint32_t>(int32_t(pad_t + n1 + r) * ws1);
                        uint8_t *dp = mockBusResolve(hw, dr, full_row);
                        memset(dp, fill, full_row);
                    }
                }
                ++hw->pad2d_runs;
                ++hw->starts;
                hw->cur_polls = 0u;
                hw->tdma_ctrl = 0x2u;
                hw->cycles += n2 * (pad_t + n1 + pad_b) * 12u;
                return;
            }
            const uint32_t v2_cap = hw->vbank2_clean_max ? hw->vbank2_clean_max : 64u;
            const bool is_v2_read = (raddr >= 0x100000u && raddr < 0x180000u);
            if (is_v2_read && !hw->vbank2_errata_corrupt) {
                assert(row_b <= v2_cap); /* Errata 1 */
            }
            for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                for (uint32_t i1 = 0u; i1 < n1; ++i1) {
                    for (uint32_t i0 = 0u; i0 < n0; ++i0) {
                        const uint32_t s = raddr + static_cast<uint32_t>(
                            int32_t(i2) * rs2 + int32_t(i1) * rs1 + int32_t(i0) * rs0);
                        const uint32_t d = waddr + static_cast<uint32_t>(
                            int32_t(i2) * ws2 + int32_t(i1) * ws1 + int32_t(i0) * ws0);
                        uint8_t *dst_p = mockBusResolve(hw, d, row_b);
                        const uint8_t *src_p = mockBusResolve(hw, s, row_b);
                        memcpy(dst_p, src_p, row_b);
                        /* Realistic Errata-1 16-B chunk duplication when reading > v2_cap from VBANK2. */
                        if (is_v2_read && hw->vbank2_errata_corrupt && row_b > v2_cap && row_b >= 80u) {
                            memcpy(dst_p + 64u, dst_p + 48u, 16u);
                        }
                    }
                }
            }
            ++hw->starts;
            hw->cur_polls = 0u;
            hw->tdma_ctrl = 0x2u;
            hw->cycles += n0 * n1 * n2 * 27u;
        }
        return;
    }
    hw->regs[(off - 0x30080u) / 4u] = val;
}

void mockTdmaFence(void *u) { (void)u; }
uint32_t mockTdmaCycles(void *u) { return static_cast<MockTdmaHw *>(u)->cycles; }
uint8_t *mockBusToPtr(void *u, uint32_t bus_addr)
{
    return mockBusResolve(static_cast<MockTdmaHw *>(u), bus_addr, 1u);
}

void buildQ3Ppb(uint8_t *ppb, const Vp1902YoloPostprocConfig &cfg)
{
    memset(ppb, 0, 640u);
    auto wr32 = [&](uint32_t off, uint32_t v) { memcpy(ppb + off, &v, 4u); };
    wr32(0u, 0x38595050u);  /* "PPY8" */
    wr32(4u, 1u);           /* version = 1 */
    wr32(8u, static_cast<uint32_t>(cfg.q_min));
    wr32(12u, cfg.k_cap | (cfg.max_det << 16));
    wr32(16u, cfg.nms_n | (cfg.nms_d << 16));
    wr32(20u, 8400u);       /* stride_c */
    wr32(24u, 1u);          /* stride_a */
    wr32(28u, static_cast<uint32_t>(cfg.m_x_q16));
    wr32(32u, static_cast<uint32_t>(cfg.m_y_q16));
    wr32(36u, static_cast<uint32_t>(cfg.p_x_q4));
    wr32(40u, static_cast<uint32_t>(cfg.p_y_q4));
    wr32(44u, static_cast<uint32_t>(cfg.w_lim_q4));
    wr32(48u, static_cast<uint32_t>(cfg.h_lim_q4));
    wr32(52u, cfg.vpr | (cfg.lpt << 16));
    wr32(56u, 80u | (105u << 16));
    static const uint16_t kExp16[32] = {
        65535u, 42435u, 27477u, 17792u, 11520u, 7460u, 4830u, 3128u,
        2025u, 1311u, 849u, 550u, 356u, 231u, 149u, 97u,
        63u, 41u, 26u, 17u, 11u, 7u, 5u, 3u,
        2u, 1u, 1u, 1u, 0u, 0u, 0u, 0u
    };
    for (uint32_t i = 0u; i < 16u; ++i) {
        wr32(64u + 4u * i, uint32_t(kExp16[2u * i]) | (uint32_t(kExp16[2u * i + 1u]) << 16));
    }
    for (uint32_t qi = 0u; qi < 256u; ++qi) {
        const double z = 0.3511441648 * (static_cast<double>(qi) - 128.0 - 119.0);
        const double s = 1.0 / (1.0 + exp(-z));
        const uint16_t s16 = static_cast<uint16_t>(floor(s * 65535.0 + 0.5));
        memcpy(ppb + 128u + 2u * qi, &s16, 2u);
    }
}

void testYoloPostprocBitExact(void)
{
    /* 1. Exhaustive 0-ULP verification of integer Q4->FP32 and 256-entry Sigmoid FP32 LUT! */
    for (uint32_t q4 = 0u; q4 <= 32768u; ++q4) {
        const float f = static_cast<float>(q4) / 16.0f;
        uint32_t want_bits = 0u;
        memcpy(&want_bits, &f, 4u);
        assert(vp1902_yolo_postproc_q4_to_f32_bits(q4) == want_bits);
    }
    for (int32_t q = -128; q <= 127; ++q) {
        const float s = static_cast<float>(1.0 / (1.0 + exp(-0.3511441648 * (static_cast<double>(q) - 119.0))));
        uint32_t want_bits = 0u;
        memcpy(&want_bits, &s, 4u);
        assert(vp1902_yolo_postproc_sig_f32_bits(static_cast<int8_t>(q)) == want_bits);
    }
    /* Exact README_Consumer_BBox.md §6.1 example check: q=124 -> 0x3F5A48C6 */
    assert(vp1902_yolo_postproc_sig_f32_bits(124) == 0x3F5A48C6u);
    assert(vp1902_yolo_postproc_qmin_from_conf_pct(25u) == 116);
    assert(vp1902_yolo_postproc_qmin_from_conf_pct(50u) == 119);
    for (uint32_t pct = 1u; pct <= 99u; ++pct) {
        int32_t expected_q = 128;
        for (int32_t q = -128; q <= 127; ++q) {
            const float s = static_cast<float>(1.0 / (1.0 + exp(-0.3511441648 * (static_cast<double>(q) - 119.0))));
            if (static_cast<double>(s) >= static_cast<double>(pct) / 100.0) {
                expected_q = q;
                break;
            }
        }
        assert(vp1902_yolo_postproc_qmin_from_conf_pct(pct) == expected_q);
    }

    /* 2. Build simulated VP1902 DDR + DATA BRAM + NPU (ReDMA PAD2D + GVU MAXPOOL 4x4 + TDMA) */
    constexpr uint32_t kBusBase = 0xD8000000u;
    constexpr uint32_t kBusSize = 0x00400000u;
    constexpr uint32_t kRegAddr = 0xD8200000u;
    constexpr uint32_t kClsAddr = 0xD8290000u;
    constexpr uint32_t kScrAddr = 0xD82A0000u;
    constexpr uint32_t kOutBase = 0xD82C0000u;
    constexpr uint32_t kQ3Ppb   = 0xD8300000u;
    constexpr uint32_t kQ3Out   = 0xD8310000u;

    std::vector<uint8_t> ddr(kBusSize, 0u);
    MockTdmaHw hw{};
    hw.ddr = ddr.data();
    hw.bus_base = kBusBase;
    hw.bus_size = kBusSize;
    hw.bram_base = 0xC0050000u;
    hw.bram.assign(131072u, 0u);
    for (int b = 0; b < 2; ++b) {
        hw.sram_a[b].assign(98304u, 0u);
        hw.sram_b[b].assign(65536u, 0u);
        hw.sram_c[b].assign(40960u, 0u);
        hw.vbank1[b].assign(25600u, 0u);
        hw.vbank2[b].assign(32768u, 0x7Fu); /* Poison VBANK2 (+127) to prove packed 1,728 B ignores stale tail! */
        hw.sbank[b].assign(3072u, 0u);
    }
    hw.vbank0.assign(25600u, 0u);
    hw.polls_before_done = 1u;

    Vp1902YoloPostprocPort port{};
    port.npu_read32 = mockTdmaRead;
    port.npu_write32 = mockTdmaWrite;
    port.npu_fence = mockTdmaFence;
    port.cycles = mockTdmaCycles;
    port.bus_to_ptr = mockBusToPtr;
    port.user = &hw;
    port.poll_limit = 100000u;

    uint8_t *cls_p = ddr.data() + (kClsAddr - kBusBase);
    uint8_t *reg_p = ddr.data() + (kRegAddr - kBusBase);

    auto clearScene = [&]() {
        memset(cls_p, 0x80, VP1902_YOLO_CLS_BYTES);
        memset(reg_p, 0x00, VP1902_YOLO_REG_BYTES);
    };
    auto setAnchor = [&](uint32_t a, int8_t c0, int8_t c1, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3) {
        cls_p[a] = static_cast<uint8_t>(c0);
        cls_p[VP1902_YOLO_ANCHORS + a] = static_cast<uint8_t>(c1);
        const uint32_t peaks[4] = {p0, p1, p2, p3};
        for (uint32_t s = 0u; s < 4u; ++s) {
            for (uint32_t b = 0u; b < 16u; ++b) {
                const uint32_t dist = (b > peaks[s]) ? (b - peaks[s]) : (peaks[s] - b);
                const int32_t v = 68 - static_cast<int32_t>(dist) * 15;
                reg_p[(s * 16u + b) * VP1902_YOLO_ANCHORS + a] = static_cast<uint8_t>(v < -120 ? -120 : v);
            }
        }
    };

    /* Case A: Empty frame (K=0) -> NPU_HYBRID must exit with 0 cls DMA and 0 reg TDMA! */
    clearScene();
    {
        Vp1902YoloPostprocConfig cfg{};
        vp1902_yolo_postproc_default_config(&cfg, VP1902_COORD_MODEL_640X640);
        cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
        Vp1902YoloPostprocBuffers bufs{};
        bufs.cls_bus_addr = kClsAddr;
        bufs.reg_bus_addr = kRegAddr;
        bufs.boxes_dst_bus_addr = kOutBase;
        bufs.ddr_scratch_bus_addr = kScrAddr;
        bufs.bram_work_bus_addr = hw.bram_base;
        bufs.bram_work_bytes = static_cast<uint32_t>(hw.bram.size());
        hw.pad2d_runs = 0u;
        hw.gvu_maxpool_runs = 0u;
        hw.dma1d_starts = 0u;
        Vp1902YoloPostprocStats st{};
        assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, testServiceCb, nullptr, &st) == 0);
        assert(st.bbox_count == 0u && st.candidates == 0u && st.n1_hits == 0u);
        assert(st.cls_dma_cycles == 0u && st.reg_dma_descs == 0u);
        assert(hw.pad2d_runs == 1u && hw.gvu_maxpool_runs == 1u);
        assert(hw.dma1d_starts == 1u); /* Only SRAM_A -> VBANK0! Zero cls BRAM DMA! */

        /* Case A2: Empty frame with Q7 gvu_read_cap=32768 + split-phase begin/finish */
        Vp1902YoloPostprocPort q7_port = port;
        q7_port.gvu_read_cap = 32768u;
        hw.vbank2_clean_max = 32768u;
        hw.dma1d_starts = 0u;
        hw.starts = 0u;
        Vp1902YoloPostprocJob job0{};
        assert(vp1902_yolo_postproc_begin(&q7_port, &cfg, &bufs, true, testServiceCb, nullptr, &job0) == 0);
        assert(job0.active && job0.K == 0u);
        assert(hw.dma1d_starts == 2u); /* SRAM_A->VBANK0 + 1-shot VBANK2->BRAM summary! */
        assert(hw.starts == 1u);       /* Only PAD2D; ZERO 64-B TDMA readback! */
        const uint32_t d1_pre = hw.dma1d_starts, st_pre = hw.starts;
        Vp1902YoloPostprocStats st0{};
        assert(vp1902_yolo_postproc_finish(&job0, false, &st0) == 0);
        assert(!job0.active && st0.bbox_count == 0u && st0.n1_hits == 0u);
        assert(hw.dma1d_starts == d1_pre && hw.starts == st_pre); /* 0 NPU MMIO in finish()! */
        hw.vbank2_clean_max = 0u;
    }

    /* Case B: Sparse frame (2 candidates in 1 window -> hits=1 < 3, skips cls BRAM DMA, bit-exact) */
    clearScene();
    setAnchor(120u, 124, 110, 3u, 4u, 5u, 6u);
    setAnchor(121u, 120, 120, 3u, 4u, 5u, 6u); /* c0 == c1 tie-break -> class 0! */
    {
        Vp1902YoloPostprocConfig cfg{};
        vp1902_yolo_postproc_default_config(&cfg, VP1902_COORD_MODEL_640X640);
        Vp1902YoloPostprocBuffers bufs{};
        bufs.cls_bus_addr = kClsAddr;
        bufs.reg_bus_addr = kRegAddr;
        bufs.ddr_scratch_bus_addr = kScrAddr;
        bufs.bram_work_bus_addr = hw.bram_base;
        bufs.bram_work_bytes = static_cast<uint32_t>(hw.bram.size());

        bufs.boxes_dst_bus_addr = kOutBase;
        cfg.mode = VP1902_POSTPROC_CPU_ONLY;
        Vp1902YoloPostprocStats st_cpu{};
        assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, nullptr, nullptr, &st_cpu) == 0);
        assert(st_cpu.candidates == 2u && st_cpu.bbox_count >= 1u);

        bufs.boxes_dst_bus_addr = kOutBase + 0x4000u;
        cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
        Vp1902YoloPostprocStats st_hyb{};
        assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, nullptr, nullptr, &st_hyb) == 0);
        assert(st_hyb.n1_hits == 1u && st_hyb.cls_dma_cycles == 0u);
        assert(st_hyb.bbox_count == st_cpu.bbox_count);
        assert(memcmp(ddr.data() + (kOutBase - kBusBase),
                      ddr.data() + (kOutBase + 0x4000u - kBusBase),
                      st_cpu.bbox_count * sizeof(Vp1902BBoxRecord)) == 0);
    }

    /* Case C: Rich multi-scale scene (stride 8, 16, 32, both classes, overlapping NMS clusters,
     * border clamps, coalesced reg spans). Cross-check ALL 4 modes AND Q3 PostProcYolov8.cpp! */
    clearScene();
    const uint32_t seeds[12] = {15u, 412u, 1137u, 2260u, 3385u, 5638u, 6412u, 6820u, 7560u, 8012u, 8180u, 8375u};
    for (uint32_t ci = 0u; ci < 12u; ++ci) {
        for (uint32_t dx = 0u; dx < 8u; ++dx) {
            const uint32_t a = seeds[ci] + dx * 3u;
            if (a >= VP1902_YOLO_ANCHORS) continue;
            const int8_t q_hi = static_cast<int8_t>(116 + ((ci * 5u + dx * 3u) % 12u));
            const int8_t q_lo = static_cast<int8_t>(q_hi - 4);
            const bool is_person = ((ci + dx) & 1u) != 0u;
            setAnchor(a, is_person ? q_lo : q_hi, is_person ? q_hi : q_lo,
                      2u + (ci % 5u), 3u + (dx % 4u), 4u + (ci % 4u), 2u + ((ci + dx) % 5u));
        }
    }

    const Vp1902YoloCoordMode coord_modes[3] = {
        VP1902_COORD_MODEL_640X640,
        VP1902_COORD_DIRECT_1920X1080,
        VP1902_COORD_ISP_CROP_1920X1080
    };
    for (uint32_t cmi = 0u; cmi < 3u; ++cmi) {
        Vp1902YoloPostprocConfig base_cfg{};
        vp1902_yolo_postproc_default_config(&base_cfg, coord_modes[cmi]);

        Vp1902YoloPostprocBuffers bufs{};
        bufs.cls_bus_addr = kClsAddr;
        bufs.reg_bus_addr = kRegAddr;
        bufs.ddr_scratch_bus_addr = kScrAddr;

        /* Golden: CPU_ONLY */
        bufs.boxes_dst_bus_addr = kOutBase;
        Vp1902YoloPostprocConfig cfg = base_cfg;
        cfg.mode = VP1902_POSTPROC_CPU_ONLY;
        Vp1902YoloPostprocStats st_gold{};
        assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, nullptr, nullptr, &st_gold) == 0);
        assert(st_gold.candidates == 96u && st_gold.bbox_count >= 12u);

        /* Verify ISP crop bounds explicitly */
        const Vp1902BBoxRecord *gold_boxes = reinterpret_cast<const Vp1902BBoxRecord *>(
            ddr.data() + (kOutBase - kBusBase));
        for (uint32_t bi = 0u; bi < st_gold.bbox_count; ++bi) {
            assert(gold_boxes[bi].class_id <= 1u);
            assert(gold_boxes[bi].confidence >= 0.25f && gold_boxes[bi].confidence <= 1.0f);
            assert(gold_boxes[bi].x2 > gold_boxes[bi].x1 && gold_boxes[bi].y2 > gold_boxes[bi].y1);
            if (coord_modes[cmi] == VP1902_COORD_ISP_CROP_1920X1080) {
                assert(gold_boxes[bi].x1 >= 0.0f && gold_boxes[bi].x2 <= 1920.0f);
                assert(gold_boxes[bi].y1 >= 0.0f && gold_boxes[bi].y2 <= 1080.0f);
                /* Verify interior anchors stay within ISP crop FoV [420, 1500] around center 960 */
            } else if (coord_modes[cmi] == VP1902_COORD_DIRECT_1920X1080) {
                assert(gold_boxes[bi].x1 >= 0.0f && gold_boxes[bi].x2 <= 1920.0f);
                assert(gold_boxes[bi].y1 >= 0.0f && gold_boxes[bi].y2 <= 1080.0f);
            } else {
                assert(gold_boxes[bi].x1 >= 0.0f && gold_boxes[bi].x2 <= 640.0f);
                assert(gold_boxes[bi].y1 >= 0.0f && gold_boxes[bi].y2 <= 640.0f);
            }
            if (bi > 0u) {
                assert(gold_boxes[bi - 1u].confidence >= gold_boxes[bi].confidence);
            }
        }

        /* Verify ALL 3 accelerated modes match CPU_ONLY bit-for-bit! */
        const Vp1902YoloPostprocMode accel_modes[3] = {
            VP1902_POSTPROC_NPU_HYBRID,
            VP1902_POSTPROC_NPU_N1_DDR,
            VP1902_POSTPROC_CPU_BRAM
        };
        for (uint32_t mi = 0u; mi < 3u; ++mi) {
            const uint32_t dst_addr = kOutBase + (mi + 1u) * 0x4000u;
            memset(ddr.data() + (dst_addr - kBusBase), 0x5Au, VP1902_BBOX_PAYLOAD_MAX_SIZE);
            bufs.boxes_dst_bus_addr = dst_addr;
            const bool pass_bram = (accel_modes[mi] != VP1902_POSTPROC_NPU_N1_DDR);
            bufs.bram_work_bus_addr = pass_bram ? hw.bram_base : 0u;
            bufs.bram_work_bytes = pass_bram ? static_cast<uint32_t>(hw.bram.size()) : 0u;
            cfg = base_cfg;
            cfg.mode = accel_modes[mi];
            hw.bram_accesses = 0u;
            hw.pad2d_runs = 0u;
            hw.gvu_maxpool_runs = 0u;
            Vp1902YoloPostprocStats st{};
            assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, testServiceCb, nullptr, &st) == 0);
            assert(st.mode_used == accel_modes[mi]);
            assert(st.bbox_count == st_gold.bbox_count && st.truncated == st_gold.truncated);
            assert(st.candidates == st_gold.candidates && st.kept_nms == st_gold.kept_nms);
            assert(memcmp(ddr.data() + (kOutBase - kBusBase),
                          ddr.data() + (dst_addr - kBusBase),
                          st_gold.bbox_count * sizeof(Vp1902BBoxRecord)) == 0);
            if (accel_modes[mi] == VP1902_POSTPROC_NPU_HYBRID) {
                assert(hw.pad2d_runs == 1u && hw.gvu_maxpool_runs == 1u);
                assert(hw.bram_accesses > 0u && st.reg_dma_descs >= 1u);
            } else if (accel_modes[mi] == VP1902_POSTPROC_NPU_N1_DDR) {
                assert(hw.pad2d_runs == 1u && hw.gvu_maxpool_runs == 1u && hw.bram_accesses == 0u);
            } else {
                assert(hw.pad2d_runs == 0u && hw.gvu_maxpool_runs == 0u && hw.bram_accesses > 0u);
            }
        }

        /* Verify split-phase CPU||NPU pipelined postproc (pack_for_async=true, allow_dma_writeback=false,
         * Q7 gvu_read_cap=32768 1-shot N1 DMA1D) touches ZERO NPU MMIO in finish() and is 0-ULP bit-exact! */
        {
            Vp1902YoloPostprocPort q7_port = port;
            q7_port.gvu_read_cap = 32768u;
            hw.vbank2_clean_max = 32768u;
            const uint32_t pipe_dst = kOutBase + 0x10000u;
            memset(ddr.data() + (pipe_dst - kBusBase), 0x5Au, VP1902_BBOX_PAYLOAD_MAX_SIZE);
            bufs.boxes_dst_bus_addr = pipe_dst;
            bufs.bram_work_bus_addr = hw.bram_base;
            bufs.bram_work_bytes = static_cast<uint32_t>(hw.bram.size());
            cfg = base_cfg;
            cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
            hw.dma1d_starts = 0u;
            hw.starts = 0u;
            hw.pad2d_runs = 0u;
            hw.gvu_maxpool_runs = 0u;
            Vp1902YoloPostprocJob job{};
            assert(vp1902_yolo_postproc_begin(&q7_port, &cfg, &bufs, true, testServiceCb, nullptr, &job) == 0);
            assert(job.active && job.reg_packed_in_bram && job.K == st_gold.candidates);
            assert(hw.pad2d_runs == 1u && hw.gvu_maxpool_runs == 1u);
            /* Snapshot ALL NPU counters before finish() — finish() MUST NOT touch any NPU MMIO! */
            const uint32_t s_before = hw.starts;
            const uint32_t d_before = hw.dma1d_starts;
            const uint32_t g_before = hw.gvu_maxpool_runs;
            const uint32_t p_before = hw.pad2d_runs;
            Vp1902YoloPostprocStats st_pipe{};
            assert(vp1902_yolo_postproc_finish(&job, false, &st_pipe) == 0);
            assert(!job.active);
            assert(hw.starts == s_before && hw.dma1d_starts == d_before &&
                   hw.gvu_maxpool_runs == g_before && hw.pad2d_runs == p_before);
            assert(st_pipe.bbox_count == st_gold.bbox_count && st_pipe.truncated == st_gold.truncated);
            assert(st_pipe.candidates == st_gold.candidates && st_pipe.kept_nms == st_gold.kept_nms);
            assert(memcmp(ddr.data() + (kOutBase - kBusBase),
                          ddr.data() + (pipe_dst - kBusBase),
                          st_gold.bbox_count * sizeof(Vp1902BBoxRecord)) == 0);

            /* Also verify resumable vp1902_yolo_postproc_step() yielding mid-DFL and before NMS (Step-0 overlap)! */
            const uint32_t step_dst = kOutBase + 0x14000u;
            memset(ddr.data() + (step_dst - kBusBase), 0xA5u, VP1902_BBOX_PAYLOAD_MAX_SIZE);
            bufs.boxes_dst_bus_addr = step_dst;
            Vp1902YoloPostprocJob sjob{};
            assert(vp1902_yolo_postproc_begin(&q7_port, &cfg, &bufs, true, testServiceCb, nullptr, &sjob) == 0);
            const uint32_t s2 = hw.starts, d2 = hw.dma1d_starts;
            struct YieldCtx { uint32_t left; };
            auto yieldAfterN = [](void *u) -> bool {
                YieldCtx *yc = static_cast<YieldCtx *>(u);
                if (yc->left == 0u) return true;
                --yc->left;
                return false;
            };
            YieldCtx yc{17u}; /* Yield after 17 candidates inside DFL (simulating DFC completion mid-postproc!) */
            Vp1902YoloPostprocStats st_step{};
            assert(vp1902_yolo_postproc_step(&sjob, false, yieldAfterN, &yc, &st_step) == 1);
            assert(sjob.active && sjob.dfl_done == 17u);
            /* Yield again mid-NMS class 0, mid-NMS class 1, and before C4 emit (10 FPS multi-step yield)! */
            YieldCtx yc2{sjob.K - 17u}; /* finishes DFL, yields at phase 1 */
            assert(vp1902_yolo_postproc_step(&sjob, false, yieldAfterN, &yc2, &st_step) == 1);
            assert(sjob.active && sjob.dfl_done == sjob.K && sjob.phase == 1u);
            /* Repeatedly yield every 3 work units across SORT -> NMS_CLS0 -> NMS_CLS1 -> C4_EMIT! */
            uint32_t multi_yields = 0u;
            int step_rc = 1;
            while (step_rc == 1) {
                YieldCtx ycm{3u};
                step_rc = vp1902_yolo_postproc_step(&sjob, false, yieldAfterN, &ycm, &st_step);
                if (step_rc == 1) ++multi_yields;
            }
            assert(step_rc == 0 && multi_yields >= 4u); /* Proves repeated yields inside NMS! */
            assert(!sjob.active && hw.starts == s2 && hw.dma1d_starts == d2);
            assert(st_step.bbox_count == st_gold.bbox_count && st_step.truncated == st_gold.truncated);
            assert(memcmp(ddr.data() + (kOutBase - kBusBase),
                          ddr.data() + (step_dst - kBusBase),
                          st_gold.bbox_count * sizeof(Vp1902BBoxRecord)) == 0);
            hw.vbank2_clean_max = 0u;
        }

        /* Cross-check directly against Q3's PostProcYolov8.cpp on 640x640 and direct 1920x1080! */
        if (coord_modes[cmi] != VP1902_COORD_ISP_CROP_1920X1080) {
            g_cd_host_base = ddr.data();
            g_cd_bus_base = kBusBase;
            g_cd_bus_size = kBusSize;
            buildQ3Ppb(ddr.data() + (kQ3Ppb - kBusBase), base_cfg);
            /* Summary was already produced by NPU_N1_DDR at kScrAddr + VP1902_YOLO_N1_SUM_OFF! */
            PpYoloArgs q3a{kClsAddr, kRegAddr, kQ3Out, kQ3Ppb, kScrAddr + VP1902_YOLO_N1_SUM_OFF};
            assert(pp_yolov8_run(q3a) == 0);
            const uint8_t *q3o = ddr.data() + (kQ3Out - kBusBase);
            uint32_t q3_magic = 0u, q3_count = 0u;
            memcpy(&q3_magic, q3o, 4u);
            memcpy(&q3_count, q3o + 4u, 4u);
            assert(q3_magic == 0x31445050u && q3_count == st_gold.bbox_count);
            for (uint32_t bi = 0u; bi < q3_count; ++bi) {
                const uint8_t *rec = q3o + 32u + bi * 20u;
                const uint8_t q3_cls = rec[0];
                const int8_t  q3_q   = static_cast<int8_t>(rec[1]);
                int32_t qx1, qy1, qx2, qy2;
                memcpy(&qx1, rec + 4u, 4u);
                memcpy(&qy1, rec + 8u, 4u);
                memcpy(&qx2, rec + 12u, 4u);
                memcpy(&qy2, rec + 16u, 4u);
                assert(gold_boxes[bi].class_id == q3_cls);
                uint32_t got_conf_bits = 0u;
                memcpy(&got_conf_bits, &gold_boxes[bi].confidence, 4u);
                assert(got_conf_bits == vp1902_yolo_postproc_sig_f32_bits(q3_q));
                assert(gold_boxes[bi].x1 == static_cast<float>(qx1) / 16.0f);
                assert(gold_boxes[bi].y1 == static_cast<float>(qy1) / 16.0f);
                assert(gold_boxes[bi].x2 == static_cast<float>(qx2) / 16.0f);
                assert(gold_boxes[bi].y2 == static_cast<float>(qy2) / 16.0f);
            }
        }
    }

    /* Case D: Truncation flag when surviving detections exceed max_det (cap at 512 / custom max_det) */
    clearScene();
    /* Place 600 non-overlapping 16x16 px stride-8 detections (step 3 = 24 px spacing -> zero IoU overlap) */
    uint32_t placed = 0u;
    for (uint32_t r = 1u; r < 79u && placed < 600u; r += 3u) {
        for (uint32_t u = 1u; u < 79u && placed < 600u; u += 3u) {
            setAnchor(r * 80u + u, 122, 110, 1u, 1u, 1u, 1u);
            ++placed;
        }
    }
    assert(placed == 600u);
    {
        Vp1902YoloPostprocConfig cfg{};
        vp1902_yolo_postproc_default_config(&cfg, VP1902_COORD_MODEL_640X640);
        cfg.max_det = 512u;
        cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
        Vp1902YoloPostprocBuffers bufs{};
        bufs.cls_bus_addr = kClsAddr;
        bufs.reg_bus_addr = kRegAddr;
        bufs.boxes_dst_bus_addr = kOutBase;
        bufs.ddr_scratch_bus_addr = kScrAddr;
        bufs.bram_work_bus_addr = hw.bram_base;
        bufs.bram_work_bytes = static_cast<uint32_t>(hw.bram.size());
        Vp1902YoloPostprocStats st{};
        assert(vp1902_yolo_postproc_run(&port, &cfg, &bufs, nullptr, nullptr, &st) == 0);
        assert(st.bbox_count == 512u && st.truncated);
    }

    printf("PASS testYoloPostprocBitExact (0-ULP Q4->FP32 + 256-entry Sigmoid LUT + qmin[1..99] + "
           "NPU PAD2D + GVU MAXPOOL 4x4 + BRAM coalesced TDMA + 4 modes bit-exact == Q3 PostProcYolov8.cpp + "
           "ISP crop/1920/640 + 512-box truncation)\n");
}

void testNpuDmaHwcToNchw640x640(void)
{
    constexpr uint32_t kW = 640u, kH = 640u, kBytes = kW * kH * 3u;
    constexpr uint32_t kBusBase = 0xD1000000u;
    constexpr uint32_t kRgbAddr = 0xD1000000u;
    constexpr uint32_t kNchwAddr = 0xD1800000u;
    constexpr uint32_t kLutAddr = 0xD1980000u;
    constexpr uint32_t kBusSize = 0x00A00000u;

    std::vector<uint8_t> ddr(kBusSize, 0xCCu);
    uint8_t *rgb = ddr.data() + (kRgbAddr - kBusBase);
    uint8_t *nchw_dma = ddr.data() + (kNchwAddr - kBusBase);
    uint8_t *lut_scratch = ddr.data() + (kLutAddr - kBusBase);
    for (uint32_t i = 0u; i < kBytes; ++i) {
        rgb[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xFFu);
    }

    MockTdmaHw hw{};
    hw.ddr = ddr.data();
    hw.bus_base = kBusBase;
    hw.bus_size = kBusSize;
    hw.bram_base = 0xC0050000u;
    hw.bram.assign(131072u, 0u);
    for (int b = 0; b < 2; ++b) {
        hw.sram_a[b].assign(98304u, 0u);
        hw.sram_b[b].assign(65536u, 0u);
        hw.sram_c[b].assign(40960u, 0xCCu); /* poison SRAM_C to prove DMA write-zero clears it */
        hw.vbank1[b].assign(25600u, 0u);
        hw.vbank2[b].assign(32768u, 0x7Fu); /* Poison VBANK2 (+127) to prove packed 1,728 B ignores stale tail! */
        hw.sbank[b].assign(3072u, 0u);
    }
    hw.vbank0.assign(25600u, 0u);
    hw.polls_before_done = 3u;

    Vp1902NpuDmaPort port{};
    port.npu_read32 = mockTdmaRead;
    port.npu_write32 = mockTdmaWrite;
    port.npu_fence = mockTdmaFence;
    port.cycles = mockTdmaCycles;
    port.user = &hw;
    port.strip_rows = 0u; /* Single full-frame 3D-stride descriptor */
    port.poll_limit = 100000u;

    std::vector<uint8_t> gold_u8(kBytes), gold_i8(kBytes);
    assert(vp1902_rgb888_to_nchw(rgb, gold_u8.data(), kW, kH, VP1902_INPUT_ENC_UINT8, nullptr, nullptr) == 0);
    assert(vp1902_rgb888_to_nchw(rgb, gold_i8.data(), kW, kH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);

    /* 1. Direct PL DDR4 single-descriptor 3D-stride TDMA_OP=0 COPY (neo_dma_tensor_copy.md) */
    g_service_calls = 0u;
    Vp1902PreprocStats st{};
    assert(vp1902_npu_dma_hwc_to_nchw(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                      testServiceCb, nullptr, &st) == 0);
    assert(st.mode_used == VP1902_PREPROC_NPU_DMA && st.descriptors_issued == 1u);
    assert(st.source_bus_addr == kRgbAddr && st.destination_bus_addr == kNchwAddr);
    assert(st.source_bytes == kBytes && st.destination_bytes == kBytes);
    assert(st.segment_bytes == 1u && st.segment_count == kBytes);
    assert(hw.dma_ie_writes >= 1u && hw.dma_ie == 0u && hw.bram_accesses == 0u);
    assert(hw.tdma_descriptors.size() == 1u);
    {
        const MockTdmaDescriptor &d = hw.tdma_descriptors[0];
        assert(d.raddr == kRgbAddr && d.waddr == kNchwAddr);
        assert(d.cnt01 == ((kH << 16) | kW) && d.n2 == 3u && d.row_bytes == 1u);
        assert(d.rs0 == 3u && d.ws0 == 1u && d.rs1 == kW * 3u && d.ws1 == kW);
        assert(d.rs2 == 1u && d.ws2 == kW * kH);
    }
    assert(memcmp(nchw_dma, gold_u8.data(), kBytes) == 0);

    /* 2. Direct PL DDR4 10-strip 3D-stride mode */
    memset(nchw_dma, 0xCCu, kBytes);
    port.strip_rows = 64u;
    assert(vp1902_npu_dma_hwc_to_nchw(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                      testServiceCb, nullptr, &st) == 0);
    assert(st.mode_used == VP1902_PREPROC_NPU_DMA && st.descriptors_issued == 10u);
    assert(hw.bram_accesses == 0u && memcmp(nchw_dma, gold_u8.data(), kBytes) == 0);

    /* 3. Hardware NPU GVU LUT_DIRECT XOR (48 x 25,600 B chunks; VBANK2->SRAM_A on-chip + SRAM_A->DDR burst) */
    uint32_t gvu_cyc = 0u;
    hw.polls_before_done = 1u;
    const size_t gvu_tdma_begin = hw.tdma_descriptors.size();
    assert(vp1902_npu_gvu_xor_msb(&port, kNchwAddr, kBytes, kLutAddr, lut_scratch,
                                  testServiceCb, nullptr, &gvu_cyc) == 0);
    assert(hw.gvu_runs == 48u && gvu_cyc > 0u && hw.bram_accesses == 0u);
    assert(hw.tdma_descriptors.size() - gvu_tdma_begin == 48u);
    for (size_t i = gvu_tdma_begin; i < hw.tdma_descriptors.size(); ++i) {
        assert(hw.tdma_descriptors[i].raddr == 0x00140000u);
        assert(hw.tdma_descriptors[i].waddr == 0x00000000u); /* On-chip SRAM_A, zero 64-B PL DDR4 stalls! */
        assert(hw.tdma_descriptors[i].row_bytes == 64u);
    }
    assert(memcmp(nchw_dma, gold_i8.data(), kBytes) == 0);

    /* 4. SRAM-staged 3D-stride ReDMA (34-row x 19 strips = 18*34+28; single 3-plane 3D COPY SRAM_B->DDR) */
    memset(nchw_dma, 0x77u, kBytes);
    hw.dma1d_starts = 0u;
    const size_t sram_tdma_begin = hw.tdma_descriptors.size();
    Vp1902PreprocStats sram_st{};
    assert(vp1902_npu_dma_sram_hwc_to_nchw(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                           testServiceCb, nullptr, &sram_st) == 0);
    assert(sram_st.mode_used == VP1902_PREPROC_NPU_SRAM && hw.bram_accesses == 0u);
    assert(hw.dma1d_starts == 19u && sram_st.descriptors_issued == 57u);
    assert(hw.tdma_descriptors.size() - sram_tdma_begin == 38u);
    for (uint32_t s = 0u; s < 19u; ++s) {
        const uint32_t y0 = s * 34u;
        const uint32_t h_cur = (kH - y0 < 34u) ? (kH - y0) : 34u;
        const uint32_t strip_plane = h_cur * kW;
        const MockTdmaDescriptor &xpose = hw.tdma_descriptors[sram_tdma_begin + 2u * s];
        const MockTdmaDescriptor &wb = hw.tdma_descriptors[sram_tdma_begin + 2u * s + 1u];
        assert(xpose.raddr == 0x00000000u && xpose.waddr == 0x00040000u);
        assert(xpose.cnt01 == ((h_cur << 16) | kW) && xpose.n2 == 3u && xpose.row_bytes == 1u);
        assert(xpose.rs0 == 3u && xpose.ws0 == 1u && xpose.rs1 == kW * 3u && xpose.ws1 == kW);
        assert(xpose.rs2 == 1u && xpose.ws2 == strip_plane);
        assert(wb.raddr == 0x00040000u && wb.waddr == kNchwAddr + y0 * kW);
        assert(wb.cnt01 == 0x00010001u && wb.n2 == 3u && wb.row_bytes == strip_plane);
        assert(wb.rs0 == 0u && wb.ws0 == 0u && wb.rs1 == 0u && wb.ws1 == 0u);
        assert(wb.rs2 == strip_plane && wb.ws2 == kW * kH);
    }
    assert(memcmp(nchw_dma, gold_u8.data(), kBytes) == 0);
    assert(vp1902_nchw_xor_msb_inplace(nchw_dma, kBytes, testServiceCb, nullptr) == 0);
    assert(memcmp(nchw_dma, gold_i8.data(), kBytes) == 0);

    /* 5. Fused 100% on-chip NPU-DMA + GVU (34-row x 19 strips, zero BRAM DMA, zero 1-B/64-B DDR stalls!) */
    memset(nchw_dma, 0x33u, kBytes);
    hw.gvu_runs = 0u;
    hw.dma1d_starts = 0u;
    const size_t sgvu_tdma_begin = hw.tdma_descriptors.size();
    Vp1902PreprocStats sgvu_st{};
    assert(vp1902_npu_sram_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                               kLutAddr, lut_scratch, testServiceCb, nullptr, &sgvu_st) == 0);
    assert(sgvu_st.mode_used == VP1902_PREPROC_NPU_SRAM_GVU && sgvu_st.xor_used_gvu);
    assert(sgvu_st.xor_cycles == 0u && hw.bram_accesses == 0u);
    assert(sgvu_st.source_bus_addr == kRgbAddr && sgvu_st.destination_bus_addr == kNchwAddr);
    assert(sgvu_st.source_bytes == kBytes && sgvu_st.destination_bytes == kBytes);
    assert(sgvu_st.segment_bytes == 1u && sgvu_st.segment_count == kBytes);
    assert(hw.gvu_runs == 57u);        /* 19 strips x 3 channels */
    assert(hw.dma1d_starts == 77u);    /* 1 LUT + 19 x (1 DDR->SRAM_A + 3 SRAM_B->VBANK0) */
    assert(sgvu_st.descriptors_issued == 172u); /* 77 DMA_1D + 95 TDMA */
    assert(hw.tdma_descriptors.size() - sgvu_tdma_begin == 95u); /* 19 x (1 xpose + 3 v2s + 1 3-plane wb) */
    for (uint32_t s = 0u; s < 19u; ++s) {
        const uint32_t y0 = s * 34u;
        const uint32_t h_cur = (kH - y0 < 34u) ? (kH - y0) : 34u;
        const uint32_t strip_plane = h_cur * kW;
        const size_t base = sgvu_tdma_begin + 5u * s;
        const MockTdmaDescriptor &xpose = hw.tdma_descriptors[base + 0u];
        assert(xpose.raddr == 0x00000000u && xpose.waddr == 0x00040000u && xpose.row_bytes == 1u);
        for (uint32_t c = 0u; c < 3u; ++c) {
            const MockTdmaDescriptor &v2s = hw.tdma_descriptors[base + 1u + c];
            assert(v2s.raddr == 0x00140000u && v2s.waddr == c * strip_plane);
            assert(v2s.row_bytes == 64u && (v2s.cnt01 & 0xFFFFu) == strip_plane / 64u);
        }
        const MockTdmaDescriptor &wb = hw.tdma_descriptors[base + 4u];
        assert(wb.raddr == 0x00000000u && wb.waddr == kNchwAddr + y0 * kW);
        assert(wb.cnt01 == 0x00010001u && wb.n2 == 3u && wb.row_bytes == strip_plane);
        assert(wb.rs2 == strip_plane && wb.ws2 == kW * kH);
    }
    assert(memcmp(nchw_dma, gold_i8.data(), kBytes) == 0);

    /* 5b. Ultra-fast systolic SAURIA v3 (C_in=10 K_til=30 + NO_PRELOAD + AGU_SCATTER + VBANK2 PINGPONG +
     *     on-chip VBANK2->SRAM_B burst ladder 3200B..64B + 6-tile SRAM_B batch = only 22 DDR flushes!) */
    const uint32_t gold_c10_p0[29] = {
        0x0004001du, 0x00000014u, 0x00800081u, 0xf0003c00u, 0x00258000u, 0x003c000fu, 0x0b400018u,
        0x00002d00u, 0x00000000u, 0xfffe0000u, 0x300fffffu, 0xf0c09060u, 0xb1815120u, 0x724211e1u,
        0x3302d2a2u, 0xf3c39363u, 0xb4845423u, 0x754514e4u, 0x0005d5a5u, 0x003c0384u, 0x01000084u,
        0x03c001e0u, 0xffffff00u, 0x0000003fu, 0x0020000au, 0x04b00008u, 0x800a0014u, 0x804b0000u,
        0x00060125u
    };
    constexpr uint32_t kV2Base = VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER;
    constexpr uint32_t kV3PP   = kV2Base | VP1902_SAURIA_FLAG_PINGPONG;
    constexpr uint32_t kV4Dir  = kV3PP | VP1902_SAURIA_FLAG_VBANK2_DIRECT;
    struct V3Case { uint32_t flags; uint32_t expect_seg; uint32_t expect_segs; uint32_t expect_tdma; };
    const V3Case v3_cases[12] = {
        {kV4Dir  | VP1902_SAURIA_VBANK2_FULL,  3200u,   384u, 128u},
        {kV4Dir  | VP1902_SAURIA_VBANK2_64B,     64u, 19200u, 128u},
        {kV3PP   | VP1902_SAURIA_VBANK2_FULL,  3200u,   384u, 150u},
        {kV3PP   | VP1902_SAURIA_VBANK2_1600B, 1600u,   768u, 150u},
        {kV3PP   | VP1902_SAURIA_VBANK2_640B,   640u,  1920u, 150u},
        {kV3PP   | VP1902_SAURIA_VBANK2_320B,   320u,  3840u, 150u},
        {kV3PP   | VP1902_SAURIA_VBANK2_128B,   128u,  9600u, 150u},
        {kV3PP   | VP1902_SAURIA_VBANK2_64B,     64u, 19200u, 150u},
        {kV2Base | VP1902_SAURIA_FLAG_VBANK2_DIRECT | VP1902_SAURIA_VBANK2_FULL, 3200u, 384u, 128u},
        {kV2Base | VP1902_SAURIA_VBANK2_FULL,  3200u,   384u, 150u},
        {VP1902_SAURIA_FLAG_NO_PRELOAD,          32u, 38400u, 150u},
        {0u,                                     32u, 38400u, 150u},
    };
    hw.vbank2_clean_max = 3200u;
    hw.vbank2_errata_corrupt = false;
    for (uint32_t fi = 0u; fi < 12u; ++fi) {
        const uint32_t fl = v3_cases[fi].flags;
        memset(nchw_dma, 0x22u, kBytes);
        hw.sauria_runs = 0u;
        hw.gvu_runs = 0u;
        hw.dma1d_starts = 0u;
        hw.async_overlaps = 0u;
        const size_t sa_tdma_begin = hw.tdma_descriptors.size();
        Vp1902PreprocStats sa_st{};
        assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                                        kLutAddr, lut_scratch, fl,
                                                        testServiceCb, nullptr, &sa_st) == 0);
        if (fl == (kV4Dir | VP1902_SAURIA_VBANK2_FULL)) {
            for (uint32_t wi = 0u; wi < 29u; ++wi) assert(hw.sa_words[wi] == gold_c10_p0[wi]);
            /* 8 setup + 127 async prefetch + 128 direct VBANK2->DDR (0 SRAM_B flushes!) = 263! */
            assert(sa_st.descriptors_issued == 263u);
            assert(hw.dma1d_starts == 135u);
            assert(hw.async_overlaps == 127u); /* Proves 127/127 tile prefetches overlapped asynchronously! */
            assert(sa_st.setup_cycles > 0u && sa_st.vbank2_cycles > 0u && sa_st.ddr_io_cycles > 0u);
        }
        if (fl == (kV3PP | VP1902_SAURIA_VBANK2_FULL)) {
            assert(sa_st.descriptors_issued == 285u);
        }
        assert(sa_st.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU && sa_st.xor_used_gvu);
        assert(sa_st.xor_cycles == 0u && hw.bram_accesses == 0u);
        assert(sa_st.segment_bytes == v3_cases[fi].expect_seg);
        assert(sa_st.segment_count == v3_cases[fi].expect_segs);
        assert(hw.sauria_runs == 128u && hw.gvu_runs == 128u);
        assert(hw.tdma_descriptors.size() - sa_tdma_begin == v3_cases[fi].expect_tdma);
        assert(memcmp(nchw_dma, gold_i8.data(), kBytes) == 0);
    }

    /* 5c. Prove 160x40 LCG boot probe detects simulated Errata-1 16-B duplication > cap and steps down! */
    {
        constexpr uint32_t kPW = 160u, kPH = 40u, kPB = kPW * kPH * 3u;
        uint32_t lcg = 0x13579BDFu;
        for (uint32_t i = 0u; i < kPB; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            rgb[i] = static_cast<uint8_t>((lcg >> 24) ^ (i & 0xFFu));
        }
        std::vector<uint8_t> pgold(kPB);
        assert(vp1902_rgb888_to_nchw(rgb, pgold.data(), kPW, kPH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
        const uint32_t ladder[6] = {
            kV3PP | VP1902_SAURIA_VBANK2_FULL,
            kV3PP | VP1902_SAURIA_VBANK2_1600B,
            kV3PP | VP1902_SAURIA_VBANK2_640B,
            kV3PP | VP1902_SAURIA_VBANK2_320B,
            kV3PP | VP1902_SAURIA_VBANK2_128B,
            kV3PP | VP1902_SAURIA_VBANK2_64B
        };
        const uint32_t caps[2] = {64u, 320u};
        for (uint32_t ci = 0u; ci < 2u; ++ci) {
            hw.vbank2_clean_max = caps[ci];
            hw.vbank2_errata_corrupt = true;
            uint32_t selected_seg = 0u;
            for (uint32_t li = 0u; li < 6u; ++li) {
                memset(nchw_dma, 0x5Au, kPB);
                Vp1902PreprocStats pst{};
                assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(&port, kRgbAddr, kNchwAddr, kPW, kPH, kPW * 3u,
                                                                kLutAddr, lut_scratch, ladder[li],
                                                                nullptr, nullptr, &pst) == 0);
                if (memcmp(nchw_dma, pgold.data(), kPB) == 0) {
                    selected_seg = pst.segment_bytes;
                    break;
                }
            }
            assert(selected_seg == caps[ci]);
        }
        hw.vbank2_clean_max = 64u;
        hw.vbank2_errata_corrupt = false;
    }

    /* Also test 64x64 boot self-test geometry (c_in=8, k_til=24, w_sub=256 -> 2 tiles, ping-pong flush)! */
    {
        constexpr uint32_t kSW = 64u, kSH = 64u, kSBytes = kSW * kSH * 3u;
        const uint32_t gold_c8_p0[29] = {
            0x00040017u, 0x00000010u, 0x00800081u, 0xc0003000u, 0x00180000u, 0x0030000cu, 0x09000018u,
            0x00002400u, 0x00000000u, 0xfffe0000u, 0x300fffffu, 0xf0c09060u, 0xb1815120u, 0x724211e1u,
            0x3302d2a2u, 0xf3c39363u, 0xb4845423u, 0x754514e4u, 0x0005d5a5u, 0x00300240u, 0x01000084u,
            0x03000180u, 0xffffc000u, 0x0000003fu, 0x00200008u, 0x03000008u, 0x80080010u, 0x00300000u,
            0x00060418u
        };
        std::vector<uint8_t> gold_64(kSBytes);
        assert(vp1902_rgb888_to_nchw(rgb, gold_64.data(), kSW, kSH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
        memset(nchw_dma, 0x11u, kSBytes);
        hw.sauria_runs = 0u;
        Vp1902PreprocStats sa64_st{};
        assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kSW, kSH, kSW * 3u,
                                                     kLutAddr, lut_scratch, nullptr, nullptr, &sa64_st) == 0);
        for (uint32_t wi = 0u; wi < 29u; ++wi) assert(hw.sa_words[wi] == gold_c8_p0[wi]);
        assert(hw.sauria_runs == 2u && hw.bram_accesses == 0u);
        assert(memcmp(nchw_dma, gold_64.data(), kSBytes) == 0);
    }

    /* 5b. 1-shot autonomous 113-word DFC GEMM_FUSED (ddr / mini_c / onchip_c, 640x640 & 320x40 & 64x64,
     *     proves preload_en=0 defeats errata_dfc_send_c_spill, 0 BRAM accesses, all sticky bits cleared!) */
    {
        const uint32_t kDfcScratchBus = kLutAddr + 0x10000u;
        uint8_t *dfc_scratch = ddr.data() + (kDfcScratchBus - kBusBase);
        std::vector<uint8_t> gold_dfc(kBytes);
        assert(vp1902_rgb888_to_nchw(rgb, gold_dfc.data(), kW, kH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
        const uint32_t dfc_modes[5] = {
            VP1902_SAURIA_VBANK2_FULL,
            VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_MINI_C,
            VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_MINI_C4,
            VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C,
            VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C4
        };
        for (uint32_t mi = 0u; mi < 5u; ++mi) {
            memset(nchw_dma, 0x33u, kBytes);
            /* Poison both SRAM_A banks before each run to prove ONCHIP_CONST populates BOTH banks! */
            memset(hw.sram_a[0].data() + 0x8000u, 0xEE, 0x2200u);
            memset(hw.sram_a[1].data() + 0x8000u, 0xDD, 0x2200u);
            hw.dfc_runs = 0u;
            hw.bram_accesses = 0u;
            Vp1902PreprocStats dfc_st{};
            assert(vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                                          kDfcScratchBus, dfc_scratch, dfc_modes[mi],
                                                          testServiceCb, nullptr, &dfc_st) == 0);
            assert(dfc_st.mode_used == VP1902_PREPROC_NPU_DFC_SAURIA);
            assert(dfc_st.xor_used_gvu);
            const uint32_t exp_desc = (dfc_modes[mi] & VP1902_DFC_FLAG_ONCHIP_CONST) ? 3u : 1u;
            assert(dfc_st.descriptors_issued == exp_desc);
            assert(dfc_st.segment_bytes == 3200u && dfc_st.segment_count == 384u);
            assert(hw.dfc_runs == 1u && hw.bram_accesses == 0u);
            /* Verify all sticky completion registers cleared after DFC completion */
            assert((hw.dfc_ctrl & 0x2u) == 0u && hw.dfc_isr == 0u && hw.dma_isr == 0u);
            assert((hw.tdma_ctrl & 0x4u) == 0u && hw.sa_isr == 0u && hw.gvu_ctrl == 0u);
            assert(memcmp(nchw_dma, gold_dfc.data(), kBytes) == 0);
        }
        /* Also test Q7 512-beat DFC tile (80 tiles, 5120-B segments) via async start/poll/wait! */
        {
            memset(nchw_dma, 0x44u, kBytes);
            hw.dfc_runs = 0u;
            hw.bram_accesses = 0u;
            Vp1902DfcAsyncJob ajob{};
            const uint32_t f512 = VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_TILE512 | VP1902_DFC_FLAG_MINI_C4;
            assert(vp1902_npu_dfc_sauria_start(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                               kDfcScratchBus, dfc_scratch, f512, &ajob) == 0);
            assert(ajob.active && ajob.n_tiles == 80u && ajob.seg_bytes == 5120u);
            assert(vp1902_npu_dfc_sauria_poll_done(&ajob));
            Vp1902PreprocStats dfc512_st{};
            assert(vp1902_npu_dfc_sauria_wait(&ajob, testServiceCb, nullptr, &dfc512_st) == 0);
            assert(!ajob.active && dfc512_st.segment_bytes == 5120u && dfc512_st.segment_count == 240u);
            assert(hw.dfc_runs == 1u && hw.bram_accesses == 0u);
            assert((hw.dfc_ctrl & 0x2u) == 0u && hw.dfc_isr == 0u && hw.dma_isr == 0u);
            assert(memcmp(nchw_dma, gold_dfc.data(), kBytes) == 0);
            /* Verify 512x40 boot probe geometry (4 tiles = 20,480 px) */
            constexpr uint32_t kPW512 = 512u, kPH512 = 40u, kPB512 = kPW512 * kPH512 * 3u;
            std::vector<uint8_t> gold_512(kPB512);
            assert(vp1902_rgb888_to_nchw(rgb, gold_512.data(), kPW512, kPH512, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
            memset(nchw_dma, 0x55u, kPB512);
            Vp1902PreprocStats p512_st{};
            assert(vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kPW512, kPH512, kPW512 * 3u,
                                                          kDfcScratchBus, dfc_scratch, f512,
                                                          nullptr, nullptr, &p512_st) == 0);
            assert(p512_st.segment_bytes == 5120u && p512_st.segment_count == 12u);
            assert(memcmp(nchw_dma, gold_512.data(), kPB512) == 0);
        }
        /* Also test 64x64 (c_in=8, w_sub=256, ct=32 WALIGNED=1, 2 tiles) */
        constexpr uint32_t kSW = 64u, kSH = 64u, kSBytes = kSW * kSH * 3u;
        std::vector<uint8_t> gold_64(kSBytes);
        assert(vp1902_rgb888_to_nchw(rgb, gold_64.data(), kSW, kSH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
        memset(nchw_dma, 0x22u, kSBytes);
        Vp1902PreprocStats dfc64_st{};
        assert(vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kSW, kSH, kSW * 3u,
                                                      kDfcScratchBus, dfc_scratch,
                                                      VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_MINI_C,
                                                      nullptr, nullptr, &dfc64_st) == 0);
        assert(memcmp(nchw_dma, gold_64.data(), kSBytes) == 0);
        /* Disjoint check */
        assert(vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&port, kRgbAddr, kRgbAddr + 4u, kW, kH, kW * 3u,
                                                      kDfcScratchBus, dfc_scratch, VP1902_SAURIA_VBANK2_FULL,
                                                      nullptr, nullptr, nullptr) == -2);
    }

    /* 6. BRAM DMA probe (strictly for CpuDirectExecutor graph acceleration, NOT preprocess) */
    assert(vp1902_probe_bram_dma(&port, kLutAddr, lut_scratch, hw.bram_base, hw.bram.data()) == 0);
    assert(hw.bram_accesses > 0u);

    /* 7. Word-accelerated FNV-1a32 bit-exactness */
    auto ref_fnv = [](const uint8_t *p, uint32_t n) -> uint32_t {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0u; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
        return h;
    };
    assert(vp1902_fnv1a32(nchw_dma, 1024u) == ref_fnv(nchw_dma, 1024u));
    assert(vp1902_fnv1a32(nchw_dma + 1u, 1023u) == ref_fnv(nchw_dma + 1u, 1023u));

    /* 8. Disjoint-range enforcement & TDMA polling timeout checks per neo_dma_tensor_copy.md */
    const uint32_t starts_before_bad = hw.starts;
    const uint32_t dma1d_before_bad = hw.dma1d_starts;
    assert(vp1902_npu_dma_hwc_to_nchw(&port, kRgbAddr, kRgbAddr + 4u, kW, kH, kW * 3u,
                                      nullptr, nullptr, nullptr) == -2);
    assert(vp1902_npu_dma_sram_hwc_to_nchw(&port, kRgbAddr, kRgbAddr + 4u, kW, kH, kW * 3u,
                                           nullptr, nullptr, nullptr) == -2);
    assert(vp1902_npu_sram_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kRgbAddr + 4u, kW, kH, kW * 3u,
                                               kLutAddr, lut_scratch, nullptr, nullptr, nullptr) == -2);
    assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kRgbAddr + 4u, kW, kH, kW * 3u,
                                                 kLutAddr, lut_scratch, nullptr, nullptr, nullptr) == -2);
    assert(hw.starts == starts_before_bad && hw.dma1d_starts == dma1d_before_bad);

    port.poll_limit = 1u;
    hw.polls_before_done = 2u;
    const uint32_t starts_before_timeout = hw.starts;
    assert(vp1902_npu_dma_hwc_to_nchw(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                      nullptr, nullptr, nullptr) == -3);
    assert(hw.starts == starts_before_timeout + 1u);
    assert((hw.tdma_ctrl & 0x2u) != 0u);

    printf("PASS testNpuDmaHwcToNchw640x640 (100%% NPU-HW zero-BRAM 1228800 B bit-exact: "
           "systolic SAURIA+GVU 32-B TDMA + 3D COPY npu_dma + 19-strip npu_sram + fused 19-strip npu_sram_gvu + "
           "on-chip VBANK2->SRAM_A + 48-chunk GVU XOR + disjoint/timeout checks + word-FNV)\n");
}

static uint32_t g_notify_count = 0u;
static uint32_t g_last_notify_seq = 0u;
void testOutNotify(void *user, const Vp1902OutSlotHandle *published)
{
    (void)user;
    ++g_notify_count;
    g_last_notify_seq = published->seq;
}

void testOutputRingStateMachine(void)
{
    std::vector<uint8_t> ring_mem(VP1902_OUT_RING_TOTAL_BYTES, 0xAAu);
    Vp1902OutputRing ring{};
    g_notify_count = 0u;
    g_last_notify_seq = 0u;

    assert(vp1902_out_ring_init(&ring, 0xD2000000u, VP1902_OUT_RING_SLOT_STRIDE,
                                ring_mem.data(), 7u, testOutNotify, nullptr) == 0);
    const uint32_t expected_bases[4] = {0xD2000000u, 0xD2800000u, 0xD3000000u, 0xD3800000u};
    for (uint32_t s = 0u; s < 4u; ++s) {
        Vp1902OutSlotHeader h{};
        assert(vp1902_out_ring_read_header(&ring, s, &h) == 0);
        assert(h.state == VP1902_SLOT_FREE && h.bbox_count == 0u && h.frame_id == 0u);
        assert(h.reserved0 == 0u && h.seq == 0u && h.flags == 0u);
        for (uint32_t r = 0u; r < 36u; ++r) assert(h.reserved[r] == 0u);
    }

    /* Empty ring -> CLAIM_NO_NEW_DATA */
    {
        Vp1902OutSlotHandle ch{};
        assert(vp1902_out_ring_claim_latest(&ring, 0u, &ch) == VP1902_CLAIM_NO_NEW_DATA);
    }

    /* Fill 4 slots with BBoxRecord payloads and verify README_Consumer_BBox.md exact byte layout */
    for (uint32_t i = 0u; i < 4u; ++i) {
        Vp1902OutSlotHandle h{};
        assert(vp1902_out_ring_reserve(&ring, 100u + i, &h) == 0);
        assert(h.epoch == 7u && h.slot_id == i && h.slot_bus_addr == expected_bases[i]);
        assert(h.boxes_bus_addr == expected_bases[i] + 0x40u);
        assert(!h.reclaimed_oldest_ready && h.seq == i + 1u);

        Vp1902BBoxRecord rec{};
        rec.class_id = i & 1u;
        const uint32_t conf_bits = vp1902_yolo_postproc_sig_f32_bits(124);
        memcpy(&rec.confidence, &conf_bits, 4u);
        rec.x1 = 100.0f + static_cast<float>(i);
        rec.y1 = 50.0f;
        rec.x2 = 200.0f + static_cast<float>(i);
        rec.y2 = 300.0f;
        memcpy(ring_mem.data() + i * VP1902_OUT_RING_SLOT_STRIDE + 0x40u, &rec, sizeof(rec));
        assert(vp1902_out_ring_publish(&ring, &h, 1u, (i == 3u)) == 0);

        Vp1902OutSlotHeader dh{};
        assert(vp1902_out_ring_read_header(&ring, i, &dh) == 0);
        assert(dh.state == VP1902_SLOT_READY && dh.bbox_count == 1u && dh.frame_id == 100u + i);
        assert(dh.reserved0 == 0u && dh.seq == i + 1u);
        assert(dh.flags == (i == 3u ? VP1902_BBOX_FLAG_TRUNCATED : 0u));
        for (uint32_t r = 0u; r < 36u; ++r) assert(dh.reserved[r] == 0u);
    }
    assert(ring.ready_count == 4u && ring.dropped_oldest_count == 0u && g_notify_count == 4u);

    /* Overwrite oldest READY in FIFO order (slot 0, then slot 1) */
    Vp1902OutSlotHandle h5{}, h6{};
    assert(vp1902_out_ring_reserve(&ring, 104u, &h5) == 0 && h5.slot_id == 0u && h5.reclaimed_oldest_ready);
    assert(vp1902_out_ring_publish(&ring, &h5, 2u, false) == 0);
    assert(vp1902_out_ring_reserve(&ring, 105u, &h6) == 0 && h6.slot_id == 1u && h6.reclaimed_oldest_ready);
    assert(vp1902_out_ring_publish(&ring, &h6, 3u, false) == 0);

    /* CLAIM with last_isp_frame == 105 -> NO_NEW_DATA; with last_isp_frame == 104 -> claims slot 1 (fid=105) */
    Vp1902OutSlotHandle claimed{};
    assert(vp1902_out_ring_claim_latest(&ring, 105u, &claimed) == VP1902_CLAIM_NO_NEW_DATA);
    assert(vp1902_out_ring_claim_latest(&ring, 104u, &claimed) == VP1902_CLAIM_OK);
    assert(claimed.epoch == 7u && claimed.slot_id == 1u && claimed.seq == 6u &&
           claimed.frame_id == 105u && claimed.bbox_count == 3u);

    /* Second CLAIM while holding slot 1 -> BUSY_HELD with held slot metadata (idempotency per §5.1) */
    Vp1902OutSlotHandle held{};
    assert(vp1902_out_ring_claim_latest(&ring, 0u, &held) == VP1902_CLAIM_BUSY_HELD);
    assert(held.epoch == 7u && held.slot_id == 1u && held.seq == 6u && held.frame_id == 105u);

    /* Producer MUST NEVER overwrite HOST_READING slot 1 across 8 publishes */
    for (uint32_t k = 0u; k < 8u; ++k) {
        Vp1902OutSlotHandle hk{};
        assert(vp1902_out_ring_reserve(&ring, 200u + k, &hk) == 0);
        assert(hk.slot_id != 1u);
        assert(vp1902_out_ring_publish(&ring, &hk, 0u, false) == 0);
    }

    /* Stale RELEASE (wrong epoch / wrong seq / wrong slot) must return STALE without mutating state */
    assert(vp1902_out_ring_release(&ring, 8u, 1u, claimed.seq) == VP1902_RELEASE_STALE);
    assert(vp1902_out_ring_release(&ring, 7u, 1u, claimed.seq + 1u) == VP1902_RELEASE_STALE);
    assert(vp1902_out_ring_release(&ring, 7u, 2u, claimed.seq) == VP1902_RELEASE_STALE);
    assert(ring.host_reading_slot == 1);
    assert(vp1902_out_ring_release(&ring, 7u, 1u, claimed.seq) == VP1902_RELEASE_OK);
    assert(ring.host_reading_slot == -1);
    /* Duplicate RELEASE after release -> STALE (idempotent) */
    assert(vp1902_out_ring_release(&ring, 7u, 1u, claimed.seq) == VP1902_RELEASE_STALE);

    /* Abort returns slot to FREE without publishing */
    Vp1902OutSlotHandle hab{};
    assert(vp1902_out_ring_reserve(&ring, 300u, &hab) == 0 && hab.slot_id == 1u);
    assert(vp1902_out_ring_abort(&ring, &hab) == 0);

    /* 32-bit frame_id wraparound test per README_Consumer_BBox.md §7.3 (0xFFFFFFFE -> 0x00000001) */
    Vp1902OutputRing wring{};
    assert(vp1902_out_ring_init(&wring, 0xD2000000u, VP1902_OUT_RING_SLOT_STRIDE,
                                ring_mem.data(), 1u, nullptr, nullptr) == 0);
    const uint32_t wrap_fids[3] = {0xFFFFFFFEu, 0xFFFFFFFFu, 0x00000001u};
    for (uint32_t i = 0u; i < 3u; ++i) {
        Vp1902OutSlotHandle wh{};
        assert(vp1902_out_ring_reserve(&wring, wrap_fids[i], &wh) == 0);
        assert(vp1902_out_ring_publish(&wring, &wh, i + 1u, false) == 0);
    }
    Vp1902OutSlotHandle wclaim{};
    assert(vp1902_out_ring_claim_latest(&wring, 0xFFFFFFFFu, &wclaim) == VP1902_CLAIM_OK);
    assert(wclaim.frame_id == 0x00000001u && wclaim.bbox_count == 3u);
    assert(vp1902_out_ring_release(&wring, 1u, wclaim.slot_id, wclaim.seq) == VP1902_RELEASE_OK);
    assert(vp1902_out_ring_claim_latest(&wring, 0x00000001u, &wclaim) == VP1902_CLAIM_NO_NEW_DATA);

    printf("PASS testOutputRingStateMachine (README_Consumer_BBox.md exact 64B header + BBoxRecord[] + "
           "4x8MiB FIFO ring + BUSY_HELD/STALE/32-bit frame_id wraparound)\n");
}

struct MockGraphCtx {
    uint8_t *ddr;
    uint32_t bus_base;
    uint32_t expect_in_addr;
    uint32_t expect_reg_addr;
    uint32_t expect_cls_addr;
    uint32_t iter_seed;
    uint32_t steps_seen;
    uint32_t kind_counts[8];
    bool saw_in_step;
    bool saw_reg_write;
    bool saw_cls_write;
};

static bool inVpMirrorAllowed(uint32_t addr)
{
    if (addr == 0u) return true;
    /* Must NEVER touch Q1 BRAM (0xC0xxxxxx), Resident/CH2/WORK/Archive (0xD0000000..0xD17FFFFF), or VP DDR */
    if (addr >= 0xC0000000u && addr < 0xD0000000u) return false;
    if (addr >= 0xD0000000u && addr < 0xD1800000u) return false;
    if (addr >= 0x80000000u && addr < 0x90000000u) return false;
    return (addr >= 0xD1800000u && addr < 0xD2000000u) ||
           (addr >= 0xD2000000u && addr < 0xD4000000u) ||
           (addr >= 0xD8000000u && addr < 0xDC000000u) ||
           (addr >= 0xDC000000u && addr < 0xDF000000u) ||
           (addr >= 0xDF000000u && addr < 0xE0000000u);
}

int mockGraphStep(void *user, uint32_t step_idx, uint8_t kind, const uint32_t sp[7])
{
    MockGraphCtx *ctx = static_cast<MockGraphCtx *>(user);
    assert(kind < 8u);
    assert(sp[0] == 0u);
    for (uint32_t s = 1u; s < 7u; ++s) {
        assert(inVpMirrorAllowed(sp[s]));
    }
    if (step_idx == 0u) {
        assert(sp[3] == ctx->expect_in_addr);
        ctx->saw_in_step = true;
    }
    if (sp[5] == ctx->expect_reg_addr) {
        uint8_t *p = ctx->ddr + (sp[5] - ctx->bus_base);
        memset(p, 0, 537600u);
        const uint32_t a = 412u + ctx->iter_seed * 80u;
        for (uint32_t s = 0u; s < 4u; ++s) {
            p[(s * 16u + 4u) * 8400u + a] = 64u;
        }
        ctx->saw_reg_write = true;
    }
    if (sp[5] == ctx->expect_cls_addr) {
        uint8_t *p = ctx->ddr + (sp[5] - ctx->bus_base);
        memset(p, 0x80, 16800u);
        const uint32_t a = 412u + ctx->iter_seed * 80u;
        p[0u * 8400u + a] = static_cast<uint8_t>(120 + (ctx->iter_seed & 3u));
        ctx->saw_cls_write = true;
    }
    ++ctx->steps_seen;
    ++ctx->kind_counts[kind];
    return 0;
}

void testFullYolov8nMdp2Pkg(const char *pkg_path)
{
    FILE *fp = fopen(pkg_path, "rb");
    assert(fp != nullptr);
    assert(fseek(fp, 0, SEEK_END) == 0);
    const long fsize = ftell(fp);
    assert(fsize > 128);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    std::vector<uint8_t> pkg_data(static_cast<size_t>(fsize));
    assert(fread(pkg_data.data(), 1, pkg_data.size(), fp) == pkg_data.size());
    fclose(fp);

    const uint32_t kBusBase  = 0xD0000000u;
    const uint32_t kBusSize  = 0x10000000u;
    const uint32_t kNchwAddr = 0xD1800000u;

    Vp1902MemoryRegions regions{};
    vp1902_default_memory_regions(&regions);
    assert(regions.out_base == 0xD2000000u && regions.out_size == 0x02000000u);
    assert(regions.npu_work_base == 0xD8000000u && regions.npu_work_size == 0x04000000u);
    assert(regions.model_base == 0xDC000000u && regions.model_size == 0x03000000u);
    assert(regions.arena_base == 0xDF000000u && regions.arena_size == 0x01000000u);

    std::vector<uint8_t> ddr(kBusSize, 0u);
    memcpy(ddr.data() + (regions.model_base - kBusBase), pkg_data.data(), pkg_data.size());

    MockGraphCtx ctx{};
    ctx.ddr = ddr.data();
    ctx.bus_base = kBusBase;

    Vp1902GraphRunner runner;
    runner.reset();
    assert(!runner.computeFnv()); /* Default fnv off for lowest per-frame latency (-405 ms) */
    runner.setComputeFnv(true);   /* Enable for output hash verification in host test */
    runner.setHostMemory(ddr.data(), kBusBase, kBusSize, mockGraphStep, &ctx, 113u);
    assert(runner.validateAndPlan(regions) == 0);

    const Vp1902WorkspacePlan &pl = runner.plan();
    assert(pl.valid);
    assert(pl.pkg_base == 0xDC000000u);
    assert(pl.arena_base == 0xDF000000u && pl.arena_bytes == 3276800u);
    assert(pl.stage_base == 0xD8000000u && pl.rowstk_base == 0xD8040000u);
    assert(pl.output_bases[pl.reg_output_idx] == 0xD2000040u);
    assert(pl.output_bases[pl.cls_output_idx] == 0xD2083440u);
    assert(pl.num_steps == 108u && pl.num_frags == 86u);
    assert(pl.num_outputs == 2u);
    assert(pl.output_bytes[pl.reg_output_idx] == 537600u);
    assert(pl.output_bytes[pl.cls_output_idx] == 16800u);
    assert(pl.input_bytes == 1228800u && pl.input_encoding == VP1902_INPUT_ENC_INT8_M128);

    Vp1902OutputRing out_ring{};
    assert(vp1902_out_ring_init(&out_ring, regions.out_base, VP1902_OUT_RING_SLOT_STRIDE,
                                ddr.data() + (regions.out_base - kBusBase), 1u, nullptr, nullptr) == 0);
    const uint32_t expected_slot_order[6] = {0u, 1u, 2u, 3u, 0u, 1u};
    constexpr uint32_t kRawRegAddr = 0xD8400000u;
    constexpr uint32_t kRawClsAddr = 0xD8490000u;
    constexpr uint32_t kPpScrAddr  = 0xD84A0000u;
    assert(pl.rowstk_bytes == 1648704u && pl.gvu_lut_scratch_base < kRawRegAddr);
    Vp1902YoloPostprocPort pp_port{};
    MockTdmaHw pp_hw{};
    pp_hw.ddr = ddr.data();
    pp_hw.bus_base = kBusBase;
    pp_hw.bus_size = kBusSize;
    pp_port.bus_to_ptr = mockBusToPtr;
    pp_port.user = &pp_hw;
    Vp1902YoloPostprocConfig pp_cfg{};
    vp1902_yolo_postproc_default_config(&pp_cfg, VP1902_COORD_ISP_CROP_1920X1080);
    pp_cfg.mode = VP1902_POSTPROC_CPU_ONLY;

    Vp1902RunStats st{};
    g_service_calls = 0u;

    for (uint32_t iter = 0u; iter < 6u; ++iter) {
        Vp1902OutSlotHandle h{};
        assert(vp1902_out_ring_reserve(&out_ring, 50u + iter, &h) == 0);
        assert(h.slot_id == expected_slot_order[iter]);
        uint32_t out_bases[VP1902_PKG_MAX_OUTPUTS]{};
        out_bases[pl.reg_output_idx] = kRawRegAddr;
        out_bases[pl.cls_output_idx] = kRawClsAddr;

        ctx.expect_in_addr = kNchwAddr;
        ctx.expect_reg_addr = kRawRegAddr;
        ctx.expect_cls_addr = kRawClsAddr;
        ctx.iter_seed = iter;
        ctx.saw_in_step = false;
        ctx.saw_reg_write = false;
        ctx.saw_cls_write = false;

        assert(runner.runToOutputs(kNchwAddr, out_bases, testServiceCb, nullptr, &st) == 0);
        assert(ctx.saw_in_step && ctx.saw_reg_write && ctx.saw_cls_write);
        assert(st.steps_run == 108u);

        Vp1902YoloPostprocBuffers pp_bufs{};
        pp_bufs.cls_bus_addr = kRawClsAddr;
        pp_bufs.reg_bus_addr = kRawRegAddr;
        pp_bufs.boxes_dst_bus_addr = h.boxes_bus_addr;
        pp_bufs.ddr_scratch_bus_addr = kPpScrAddr;
        Vp1902YoloPostprocStats pp_st{};
        assert(vp1902_yolo_postproc_run(&pp_port, &pp_cfg, &pp_bufs, nullptr, nullptr, &pp_st) == 0);
        assert(pp_st.bbox_count == 1u);

        assert(vp1902_out_ring_publish(&out_ring, &h, pp_st.bbox_count, pp_st.truncated) == 0);
        Vp1902OutSlotHeader dh{};
        assert(vp1902_out_ring_read_header(&out_ring, h.slot_id, &dh) == 0);
        assert(dh.state == VP1902_SLOT_READY && dh.seq == iter + 1u);
        assert(dh.frame_id == 50u + iter && dh.bbox_count == 1u && dh.reserved0 == 0u);
        Vp1902BBoxRecord got_box{};
        uint32_t got_cnt = 0u;
        assert(vp1902_out_ring_read_boxes(&out_ring, h.slot_id, &got_box, 1u, &got_cnt) == 0);
        assert(got_cnt == 1u && got_box.class_id == 0u && got_box.x1 >= 420.0f && got_box.x2 <= 1500.0f);
    }
    assert(out_ring.total_published == 6u && out_ring.dropped_oldest_count == 2u && out_ring.ready_count == 4u);
    assert(ctx.steps_seen == 108u * 6u);
    assert(ctx.kind_counts[0] == 63u * 6u); /* Conv2D */
    assert(ctx.kind_counts[1] == 6u * 6u);  /* ADD */
    assert(ctx.kind_counts[2] == 3u * 6u);  /* MAXPOOL */
    assert(ctx.kind_counts[3] == 32u * 6u); /* COPY/CONCAT/SLICE */
    assert(ctx.kind_counts[4] == 2u * 6u);  /* UPSAMPLE */
    assert(ctx.kind_counts[7] == 2u * 6u);  /* GVU LUT_DIRECT */
    assert(g_service_calls == 108u * 6u);

    /* Verify MODEL PL DDR4 remained 100% read-only immutable across all 6 ring-slot runs! */
    assert(runner.validateAndPlan(regions) == 0);

    /* Verify fnv off mode skips FNV cleanly */
    runner.setComputeFnv(false);
    Vp1902RunStats st_nofnv{};
    assert(runner.runToOutputs(kNchwAddr, nullptr, nullptr, nullptr, &st_nofnv) == 0);
    assert(st_nofnv.output_fnv1a[0] == 0u && st_nofnv.output_fnv1a[1] == 0u);
    runner.setComputeFnv(true);

    /* Tamper 1 bit of package payload -> validateAndPlan MUST reject with CRC32 error (-7) */
    ddr[(regions.model_base - kBusBase) + 160u] ^= 0x01u;
    assert(runner.validateAndPlan(regions) == -7);

    printf("PASS testFullYolov8nMdp2Pkg (6 continuous 108-step whole-graph CDG1/MDP2 runs -> "
           "4-slot FIFO ring 0xD2000000..0xD3FFFFFF; 63 conv, 6 add, 3 pool, 32 copy, 2 up, 2 gvu_lut; "
           "0 CPU ops; immutable MODEL CRC32 re-verified; tamper rejected)\n");
}

} // namespace

int main(int argc, char **argv)
{
    testPreprocess();
    testNpuDmaHwcToNchw640x640();
    testYoloPostprocBitExact();
    testOutputRingStateMachine();
    if (argc > 1) {
        testFullYolov8nMdp2Pkg(argv[1]);
    }
    return 0;
}
