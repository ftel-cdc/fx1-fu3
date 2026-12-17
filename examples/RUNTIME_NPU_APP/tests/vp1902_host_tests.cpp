/* Host unit tests for VP1902 bare-metal preprocess (ReDMA + SRAM + GVU LUT_DIRECT XOR),
 * 4-slot FIFO output ring, and full 108-step relocated CDG1/MDP2 whole-graph runner. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "Vp1902GraphRunner.h"
#include "Vp1902ModelPkg.h"
#include "Vp1902OutputRing.h"
#include "Vp1902Preprocess.h"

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
    uint32_t sa_isr;
    uint32_t sauria_runs;
    uint8_t  gvu_lut[256];
    uint32_t gvu_ctrl;
    uint32_t gvu_opcode;
    uint32_t gvu_gemm_fused;
    uint32_t gvu_agu[4];
    uint32_t gvu_lut_beats;
    bool     gvu_lut_reload_pending;
    uint32_t gvu_runs;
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
    /* SAURIA register page (0x10000..0x10810) */
    if (off >= 0x10000u && off < 0x20000u) {
        if (off == 0x10004u || off == 0x10008u) return; /* SA_GIE / SA_IE */
        if (off == 0x1000Cu) { hw->sa_isr &= ~val; return; }
        if (off >= 0x10200u && off < 0x10208u) { hw->sa_words[(off - 0x10200u) / 4u] = val; return; }
        if (off >= 0x10400u && off < 0x10444u) { hw->sa_words[2u + (off - 0x10400u) / 4u] = val; return; }
        if (off >= 0x10600u && off < 0x10614u) { hw->sa_words[19u + (off - 0x10600u) / 4u] = val; return; }
        if (off >= 0x10800u && off < 0x10814u) { hw->sa_words[24u + (off - 0x10800u) / 4u] = val; return; }
        if (off == 0x10000u && (val & 0x1u)) {
            /* Flip ping-pong banks unless KEEP bit set ([17]=A, [18]=B, [19]=C). */
            if (!(val & (1u << 17))) hw->sa_a_sel ^= 1u;
            if (!(val & (1u << 18))) hw->sa_b_sel ^= 1u;
            if (!(val & (1u << 19))) hw->sa_c_sel ^= 1u;
            const uint32_t npu_a = 1u - hw->sa_a_sel;
            const uint32_t npu_b = 1u - hw->sa_b_sel;
            const uint32_t npu_c = 1u - hw->sa_c_sel;
            const uint32_t n_ctx = hw->sa_words[24] & 0x7FFFu;
            const uint32_t w_til = n_ctx * 32u;
            assert((val & (1u << 20)) != 0u);          /* final-Cin stream trigger */
            assert((hw->gvu_ctrl & 0x1u) != 0u);       /* GVU must be enabled before SAURIA START */
            assert(hw->gvu_opcode == 0x2u);            /* GVU_GEMM_FUSED */
            assert(hw->gvu_agu[0] == 0x00FF0001u && hw->gvu_agu[1] == 0x00030100u);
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
            uint32_t pkt = 0u;
            for (uint32_t j = 0u; j < n_ctx; ++j) {
                for (uint32_t k = 0u; k < 3u; ++k, ++pkt) {
                    const int64_t sc = static_cast<int32_t>(scales[pkt]);
                    const uint32_t sh = shifts[pkt];
                    for (uint32_t l = 0u; l < 32u; ++l) {
                        const uint32_t px = j * 32u + l;
                        int32_t acc = preload ? c_ptr[k * w_til + px] : 0;
                        for (uint32_t tap = 0u; tap < 3u; ++tap) {
                            acc += int32_t(a_ptr[px * 3u + tap]) * int32_t(b_ptr[tap * 3u + k]);
                        }
                        int64_t q = (int64_t(acc) * sc) >> sh;
                        q += zp_out;
                        if (q < -128) q = -128;
                        if (q > 127) q = 127;
                        const int8_t q8 = static_cast<int8_t>(q);
                        v2_out[pkt * 32u + l] = skip_act
                            ? static_cast<uint8_t>(q8)
                            : hw->gvu_lut[static_cast<uint32_t>(int32_t(q8) + 128)];
                    }
                }
            }
            hw->sa_isr = 0x1u;
            hw->gvu_ctrl = 0x2u; /* GVU DONE */
            ++hw->sauria_runs;
            ++hw->gvu_runs;
            hw->cycles += n_ctx * 115u + 500u;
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
        if (off >= 0x20034u && off <= 0x20040u) {
            hw->gvu_agu[(off - 0x20034u) / 4u] = val;
            return;
        }
        if (off == 0x20044u) { hw->gvu_lut_beats = val; return; }
        if (off == 0x20000u) {
            if (val == 0x1u) {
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
                } else {
                    /* GEMM_FUSED (opcode 2): waits for SAURIA START stream. */
                    assert(hw->gvu_opcode == 0x2u);
                    hw->gvu_ctrl = 0x1u;
                }
            } else if (val == 0xCu) {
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
                assert(hw->dma_btt <= 64u);
            }
            uint8_t *src = mockBusResolve(hw, hw->dma_raddr, hw->dma_btt);
            uint8_t *dst = mockBusResolve(hw, hw->dma_waddr, hw->dma_btt);
            memcpy(dst, src, hw->dma_btt);
            hw->dma_isr = 0x3u;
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
            const uint32_t op = hw->regs[0x04 / 4] & 0x3u;
            assert(op == 0u);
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
            if (raddr >= 0x100000u && raddr < 0x180000u) {
                assert(row_b <= 64u); /* Errata 1 */
            }
            for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                for (uint32_t i1 = 0u; i1 < n1; ++i1) {
                    for (uint32_t i0 = 0u; i0 < n0; ++i0) {
                        const uint32_t s = raddr + static_cast<uint32_t>(
                            int32_t(i2) * rs2 + int32_t(i1) * rs1 + int32_t(i0) * rs0);
                        const uint32_t d = waddr + static_cast<uint32_t>(
                            int32_t(i2) * ws2 + int32_t(i1) * ws1 + int32_t(i0) * ws0);
                        memcpy(mockBusResolve(hw, d, row_b), mockBusResolve(hw, s, row_b), row_b);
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
    hw.bram.assign(81920u, 0u);
    for (int b = 0; b < 2; ++b) {
        hw.sram_a[b].assign(98304u, 0u);
        hw.sram_b[b].assign(65536u, 0u);
        hw.sram_c[b].assign(40960u, 0xCCu); /* poison SRAM_C to prove DMA write-zero clears it */
        hw.vbank1[b].assign(25600u, 0u);
        hw.vbank2[b].assign(32768u, 0u);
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

    /* 5b. Ultra-fast systolic SAURIA (1x3 stride-3) + GVU GEMM_FUSED (^0x80) + 32-B TDMA (640x640 & 64x64) */
    memset(nchw_dma, 0x22u, kBytes);
    hw.sauria_runs = 0u;
    hw.gvu_runs = 0u;
    hw.dma1d_starts = 0u;
    const size_t sa_tdma_begin = hw.tdma_descriptors.size();
    Vp1902PreprocStats sa_st{};
    assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kW, kH, kW * 3u,
                                                 kLutAddr, lut_scratch, testServiceCb, nullptr, &sa_st) == 0);
    /* Verify all 29 encoded SAURIA words match sauria.py bit-for-bit for w_til=3200, preload_en=1! */
    const uint32_t gold_sa3200[29] = {
        0x00040002u, 0x000000c8u, 0x00800081u, 0x60025800u, 0x00258009u, 0x02580096u, 0x70800018u,
        0x0001c200u, 0x00000000u, 0xfffe0000u, 0x300fffffu, 0xf0c09060u, 0xb1815120u, 0x724211e1u,
        0x3302d2a2u, 0xf3c39363u, 0xb4845423u, 0x754514e4u, 0x0005d5a5u, 0x00060009u, 0x01000084u,
        0x00600030u, 0x00000000u, 0x00000038u, 0x00200064u, 0x04b00008u, 0x806400c8u, 0x804b0000u,
        0x00068ea5u
    };
    for (uint32_t wi = 0u; wi < 29u; ++wi) {
        assert(hw.sa_words[wi] == gold_sa3200[wi]);
    }
    assert(sa_st.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU && sa_st.xor_used_gvu);
    assert(sa_st.xor_cycles == 0u && hw.bram_accesses == 0u);
    assert(sa_st.segment_bytes == 32u && sa_st.segment_count == 38400u);
    assert(hw.sauria_runs == 128u && hw.gvu_runs == 128u);
    assert(hw.tdma_descriptors.size() - sa_tdma_begin == 256u); /* 128 x (32-B VBANK2->SRAM_A + 3-plane SRAM_A->DDR) */
    assert(memcmp(nchw_dma, gold_i8.data(), kBytes) == 0);

    /* Also test 64x64 boot self-test geometry (2 tiles x 2048 px)! */
    {
        constexpr uint32_t kSW = 64u, kSH = 64u, kSBytes = kSW * kSH * 3u;
        std::vector<uint8_t> gold_64(kSBytes);
        assert(vp1902_rgb888_to_nchw(rgb, gold_64.data(), kSW, kSH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr) == 0);
        memset(nchw_dma, 0x11u, kSBytes);
        hw.sauria_runs = 0u;
        Vp1902PreprocStats sa64_st{};
        assert(vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&port, kRgbAddr, kNchwAddr, kSW, kSH, kSW * 3u,
                                                     kLutAddr, lut_scratch, nullptr, nullptr, &sa64_st) == 0);
        assert(hw.sauria_runs == 2u && hw.bram_accesses == 0u);
        assert(memcmp(nchw_dma, gold_64.data(), kSBytes) == 0);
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
                                ring_mem.data(), testOutNotify, nullptr) == 0);
    const uint32_t expected_bases[4] = {0xD2000000u, 0xD2800000u, 0xD3000000u, 0xD3800000u};
    for (uint32_t s = 0u; s < 4u; ++s) {
        Vp1902OutSlotHeader h{};
        assert(vp1902_out_ring_read_header(&ring, s, &h) == 0);
        assert(h.state == VP1902_SLOT_FREE && h.magic == VP1902_OUT_SLOT_MAGIC);
        assert(h.reg_offset == 0x40u && h.reg_bytes == 537600u);
        assert(h.cls_offset == 0x83440u && h.cls_bytes == 16800u);
    }

    for (uint32_t i = 0u; i < 4u; ++i) {
        Vp1902OutSlotHandle h{};
        assert(vp1902_out_ring_reserve(&ring, 100u + i, 1000u + i, &h) == 0);
        assert(h.slot_id == i && h.slot_bus_addr == expected_bases[i]);
        assert(h.reg_bus_addr == expected_bases[i] + 0x40u);
        assert(h.cls_bus_addr == expected_bases[i] + 0x83440u);
        assert(!h.reclaimed_oldest_ready && h.seq == i + 1u);
        assert(vp1902_out_ring_publish(&ring, &h, 0x1111u + i, 0x2222u + i, 0u, 0u) == 0);
    }
    assert(ring.ready_count == 4u && ring.dropped_oldest_count == 0u && g_notify_count == 4u);

    Vp1902OutSlotHandle h5{}, h6{};
    assert(vp1902_out_ring_reserve(&ring, 104u, 1004u, &h5) == 0 && h5.slot_id == 0u && h5.reclaimed_oldest_ready);
    assert(vp1902_out_ring_publish(&ring, &h5, 0x5555u, 0x5556u, 0u, 0u) == 0);
    assert(vp1902_out_ring_reserve(&ring, 105u, 1005u, &h6) == 0 && h6.slot_id == 1u && h6.reclaimed_oldest_ready);
    assert(vp1902_out_ring_publish(&ring, &h6, 0x6665u, 0x6666u, 0u, 0u) == 0);

    Vp1902OutSlotHandle claimed{};
    assert(vp1902_out_ring_claim_latest(&ring, &claimed) == 0 && claimed.slot_id == 1u && claimed.seq == 6u);
    Vp1902OutSlotHandle claimed2{};
    assert(vp1902_out_ring_claim_latest(&ring, &claimed2) == -2);

    for (uint32_t k = 0u; k < 8u; ++k) {
        Vp1902OutSlotHandle hk{};
        assert(vp1902_out_ring_reserve(&ring, 200u + k, 2000u + k, &hk) == 0);
        assert(hk.slot_id != 1u);
        assert(vp1902_out_ring_publish(&ring, &hk, 0xA000u + k, 0xB000u + k, 0u, 0u) == 0);
    }
    assert(vp1902_out_ring_release(&ring, 1u, claimed.generation + 1u) == -2);
    assert(vp1902_out_ring_release(&ring, 1u, claimed.generation) == 0);

    Vp1902OutSlotHandle hab{};
    assert(vp1902_out_ring_reserve(&ring, 300u, 3000u, &hab) == 0 && hab.slot_id == 1u);
    assert(vp1902_out_ring_abort(&ring, &hab) == 0);
    printf("PASS testOutputRingStateMachine (4 x 8 MiB FIFO ring 0xD2000000..0xD3FFFFFF)\n");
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
        memset(p, static_cast<int>((0x30u + ctx->iter_seed + step_idx) & 0xFFu), 537600u);
        ctx->saw_reg_write = true;
    }
    if (sp[5] == ctx->expect_cls_addr) {
        uint8_t *p = ctx->ddr + (sp[5] - ctx->bus_base);
        memset(p, static_cast<int>((0x70u + ctx->iter_seed + step_idx) & 0xFFu), 16800u);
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
                                ddr.data() + (regions.out_base - kBusBase), nullptr, nullptr) == 0);
    const uint32_t expected_slot_order[6] = {0u, 1u, 2u, 3u, 0u, 1u};
    Vp1902RunStats st{};
    g_service_calls = 0u;

    for (uint32_t iter = 0u; iter < 6u; ++iter) {
        Vp1902OutSlotHandle h{};
        assert(vp1902_out_ring_reserve(&out_ring, 50u + iter, 5000u + iter, &h) == 0);
        assert(h.slot_id == expected_slot_order[iter]);
        uint32_t out_bases[VP1902_PKG_MAX_OUTPUTS]{};
        out_bases[pl.reg_output_idx] = h.reg_bus_addr;
        out_bases[pl.cls_output_idx] = h.cls_bus_addr;

        ctx.expect_in_addr = kNchwAddr;
        ctx.expect_reg_addr = h.reg_bus_addr;
        ctx.expect_cls_addr = h.cls_bus_addr;
        ctx.iter_seed = iter;
        ctx.saw_in_step = false;
        ctx.saw_reg_write = false;
        ctx.saw_cls_write = false;

        assert(runner.runToOutputs(kNchwAddr, out_bases, testServiceCb, nullptr, &st) == 0);
        assert(ctx.saw_in_step && ctx.saw_reg_write && ctx.saw_cls_write);
        assert(st.steps_run == 108u);
        assert(vp1902_out_ring_publish(&out_ring, &h,
                                       st.output_fnv1a[pl.reg_output_idx],
                                       st.output_fnv1a[pl.cls_output_idx], 0u, 0u) == 0);
        Vp1902OutSlotHeader dh{};
        assert(vp1902_out_ring_read_header(&out_ring, h.slot_id, &dh) == 0);
        assert(dh.state == VP1902_SLOT_READY && dh.seq == iter + 1u);
        assert(dh.reg_fnv1a == st.output_fnv1a[pl.reg_output_idx]);
        assert(dh.cls_fnv1a == st.output_fnv1a[pl.cls_output_idx]);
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
    testOutputRingStateMachine();
    if (argc > 1) {
        testFullYolov8nMdp2Pkg(argv[1]);
    }
    return 0;
}
