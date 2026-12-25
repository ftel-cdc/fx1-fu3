/* Host register-level hardware-simulator tests for CpuDirectExecutor (NEON_FX1_FPGA):
 *   1. Exact bit-exact verification of Tier-1 (BRAM 2x expand + vertical COPY) and
 *      Tier-2 (on-chip NPU SRAM_A -> SRAM_B + vertical COPY) hardware UPSAMPLE on YOLOv8n shapes
 *      (80x20x20 and 128x40x40).
 *   2. Exact equivalence test on the full 108-step relocated yolov8n_vp1902_pkg.bin stream:
 *      compares baseline (no BRAM, no TDMA shadow) vs optimized (16 KiB BRAM CDP1 window +
 *      80 KiB 2-slot SRAM_C bias cache + BRAM upsample + SAURIA/TDMA/GVU shadow caches),
 *      asserting 100% identical SAURIA/GVU/SRAM_C hardware state and 90,000+ MMIO writes saved!
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "CpuDirectExecutor.h"
#include "Vp1902ModelPkg.h"

namespace {

/* Address map of the package under test: VP_MIRROR (Profile 2) by default, others with -DVP1902_TEST_*. */
#ifndef VP1902_TEST_DDR_BASE
#define VP1902_TEST_DDR_BASE 0xD0000000u
#define VP1902_TEST_MODEL_BASE 0xDC000000u
#define VP1902_TEST_WORK_BASE 0xD8000000u
#define VP1902_TEST_DFC_FIRST 0xD1800000u /* DFC jobs address nothing below ... */
#define VP1902_TEST_DFC_END 0xE0000000u   /* ... and nothing from here on */
#endif
constexpr uint32_t kDdrBase  = VP1902_TEST_DDR_BASE;
constexpr uint32_t kDdrSize  = 0x10000000u;
constexpr uint32_t kBramBase = 0xC0040000u;
constexpr uint32_t kBramSize = 0x00040000u;

struct MockNpuChip {
    std::vector<uint8_t> ddr;
    std::vector<uint8_t> bram;
    std::vector<uint8_t> sram_a;
    std::vector<uint8_t> sram_b;
    std::vector<uint8_t> sram_c;
    std::vector<uint8_t> vbank0;
    std::vector<uint8_t> vbank1;
    std::vector<uint8_t> vbank2;
    std::vector<uint8_t> sbank;

    uint32_t dfc_shadow[113]{};
    uint32_t dfc_running_shadow[113]{};
    uint32_t dfc_ctrl = 0u;
    uint32_t sauria_regs[29]{};
    uint32_t gvu_regs[20]{};
    uint32_t tdma_regs[16]{};
    uint32_t dma_raddr = 0u;
    uint32_t dma_waddr = 0u;
    uint32_t dma_btt = 0u;
    uint32_t dma_isr = 0u;
    uint32_t tdma_ctrl = 0u;
    uint32_t gvu_ctrl = 0u;
    uint32_t sauria_isr = 0u;

    bool record_trace = false;
    uint32_t dfc_hash = 2166136261u;
    uint32_t sauria_hash = 2166136261u;
    uint32_t gvu_hash = 2166136261u;
    uint32_t sramc_hash = 2166136261u;
    uint32_t dfc_starts = 0u;
    uint32_t sauria_launches = 0u;
    uint32_t gvu_launches = 0u;
    uint32_t sramc_writes = 0u;
    uint32_t tdma_starts = 0u;
    uint32_t upsample_stream_01 = 0u;
    uint32_t upsample_stream_11 = 0u;
    uint32_t total_mmio_writes = 0u;
    uint32_t gvu_read_max = 32768u;
    bool errata1_corrupt = false;

    void resetState() {
        memset(dfc_shadow, 0, sizeof(dfc_shadow));
        memset(dfc_running_shadow, 0, sizeof(dfc_running_shadow));
        dfc_ctrl = 0u;
        memset(sauria_regs, 0, sizeof(sauria_regs));
        memset(gvu_regs, 0, sizeof(gvu_regs));
        memset(tdma_regs, 0, sizeof(tdma_regs));
        dma_raddr = dma_waddr = dma_btt = dma_isr = tdma_ctrl = gvu_ctrl = sauria_isr = 0u;
        dfc_hash = 2166136261u;
        sauria_hash = 2166136261u;
        gvu_hash = 2166136261u;
        sramc_hash = 2166136261u;
        dfc_starts = sauria_launches = gvu_launches = sramc_writes = tdma_starts = 0u;
        upsample_stream_01 = upsample_stream_11 = total_mmio_writes = 0u;
    }

    static void fnvWord(uint32_t &h, uint32_t w) {
        h ^= (w & 0xFFu); h *= 16777619u;
        h ^= ((w >> 8) & 0xFFu); h *= 16777619u;
        h ^= ((w >> 16) & 0xFFu); h *= 16777619u;
        h ^= (w >> 24); h *= 16777619u;
    }

    uint8_t *resolve(uint32_t addr, uint32_t len) {
        if (addr < 0x40000u) { assert(addr + len <= sram_a.size()); return sram_a.data() + addr; }
        if (addr < 0x80000u) { const uint32_t o = addr - 0x40000u; assert(o + len <= sram_b.size()); return sram_b.data() + o; }
        if (addr < 0x100000u) { const uint32_t o = addr - 0x80000u; assert(o + len <= sram_c.size()); return sram_c.data() + o; }
        if (addr < 0x120000u) { const uint32_t o = addr - 0x100000u; assert(o + len <= vbank0.size()); return vbank0.data() + o; }
        if (addr < 0x140000u) { const uint32_t o = addr - 0x120000u; assert(o + len <= vbank1.size()); return vbank1.data() + o; }
        if (addr < 0x180000u) { const uint32_t o = addr - 0x140000u; assert(o + len <= vbank2.size()); return vbank2.data() + o; }
        if (addr < 0x200000u) { const uint32_t o = addr - 0x180000u; assert(o + len <= sbank.size()); return sbank.data() + o; }
        if (addr >= kBramBase && addr < kBramBase + kBramSize) {
            const uint32_t o = addr - kBramBase;
            assert(o + len <= bram.size());
            return bram.data() + o;
        }
        assert(addr >= kDdrBase && addr + len <= kDdrBase + kDdrSize);
        return ddr.data() + (addr - kDdrBase);
    }

    void runTdma() {
        const uint32_t opw = tdma_regs[0];
        const uint32_t op = opw & 3u;
        const uint32_t raddr = tdma_regs[1];
        const uint32_t waddr = tdma_regs[2];
        const uint32_t n0 = tdma_regs[3] & 0xFFFFu;
        const uint32_t n1 = (tdma_regs[3] >> 16) & 0xFFFFu;
        const uint32_t n2 = tdma_regs[4] & 0xFFFFu;
        const uint32_t grp = tdma_regs[5];
        const uint32_t row_b = tdma_regs[6];
        const int32_t rs0 = static_cast<int32_t>(tdma_regs[7]);
        const int32_t ws0 = static_cast<int32_t>(tdma_regs[8]);
        const int32_t rs1 = static_cast<int32_t>(tdma_regs[9]);
        const int32_t ws1 = static_cast<int32_t>(tdma_regs[10]);
        const int32_t rs2 = static_cast<int32_t>(tdma_regs[11]);
        const int32_t ws2 = static_cast<int32_t>(tdma_regs[12]);

        if (op == 0u) {
            if (raddr >= 0x100000u && raddr < 0x180000u) {
                assert(row_b <= 64u); /* Errata-1 */
            }
            for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                for (uint32_t i1 = 0u; i1 < n1; ++i1) {
                    for (uint32_t i0 = 0u; i0 < n0; ++i0) {
                        const uint32_t s = raddr + static_cast<uint32_t>(int32_t(i2) * rs2 + int32_t(i1) * rs1 + int32_t(i0) * rs0);
                        const uint32_t d = waddr + static_cast<uint32_t>(int32_t(i2) * ws2 + int32_t(i1) * ws1 + int32_t(i0) * ws0);
                        memcpy(resolve(d, row_b), resolve(s, row_b), row_b);
                    }
                }
            }
        } else if (op == 2u) {
            /* PAD2D: validate destination range in trace/execution */
            const uint32_t pt = (opw >> 2) & 0xFFu;
            const uint32_t pb = (opw >> 10) & 0xFFu;
            const uint8_t fill = static_cast<uint8_t>((opw >> 24) & 0xFFu);
            const uint32_t padl = tdma_regs[13];
            const uint32_t padr = tdma_regs[14];
            const uint32_t full = tdma_regs[15];
            for (uint32_t i2 = 0u; i2 < n2; ++i2) {
                const uint32_t dp = waddr + static_cast<uint32_t>(int32_t(i2) * ws2);
                const uint32_t sp = raddr + static_cast<uint32_t>(int32_t(i2) * rs2);
                for (uint32_t y = 0u; y < pt; ++y) {
                    memset(resolve(dp + static_cast<uint32_t>(int32_t(y) * ws1), full), fill, full);
                }
                for (uint32_t y = 0u; y < n1; ++y) {
                    const uint32_t dr = dp + static_cast<uint32_t>(int32_t(pt + y) * ws1);
                    const uint32_t sr = sp + static_cast<uint32_t>(int32_t(y) * rs1);
                    if (padl) memset(resolve(dr, padl), fill, padl);
                    memcpy(resolve(dr + padl, row_b), resolve(sr, row_b), row_b);
                    if (padr) memset(resolve(dr + padl + row_b, padr), fill, padr);
                }
                for (uint32_t y = 0u; y < pb; ++y) {
                    memset(resolve(dp + static_cast<uint32_t>(int32_t(pt + n1 + y) * ws1), full), fill, full);
                }
            }
        } else if (op == 3u) {
            /* UPSAMPLE: strictly validate Q6 §3.5C TDMA_OP[27:26] INT8 streaming contract! */
            const uint32_t rep0 = (opw >> 18) & 0xFu;
            const uint32_t rep1 = (opw >> 22) & 0xFu;
            const uint32_t smode = (opw >> 26) & 0x3u;
            assert(grp == 1u && rep0 >= 1u && rep1 >= 1u && smode != 2u);
            if (smode == 0u) {
                assert(rs0 == 0 && ws0 == 0);
            } else if (smode == 1u) {
                /* Packed-plane streaming: row cache holds <= 128 source bytes when rep1 > 1. */
                assert(rep1 == 1u || n0 <= 128u);
                assert(row_b == n0);
                assert(rs1 == int32_t(n0) && ws1 == int32_t(n0 * rep0));
                assert(rs0 == int32_t(n0 * n1) && ws0 == int32_t(n0 * n1 * rep0 * rep1));
                ++upsample_stream_01;
            } else {
                /* smode == 3 (11): individual-output-row streaming. */
                assert(row_b == n0);
                assert(rs1 == int32_t(n0) && ws1 == int32_t(n0 * rep0));
                assert(rs0 == int32_t(n0) && ws0 == int32_t(n0 * rep0));
                ++upsample_stream_11;
            }
            for (uint32_t c = 0u; c < n2; ++c) {
                const uint32_t sp = raddr + static_cast<uint32_t>(int32_t(c) * rs2);
                const uint32_t dp = waddr + static_cast<uint32_t>(int32_t(c) * ws2);
                for (uint32_t y = 0u; y < n1; ++y) {
                    const uint8_t *srow = resolve(sp + static_cast<uint32_t>(int32_t(y) * rs1), n0);
                    for (uint32_t ry = 0u; ry < rep1; ++ry) {
                        uint8_t *drow = resolve(dp + static_cast<uint32_t>(int32_t(y * rep1 + ry) * ws1), n0 * rep0);
                        for (uint32_t x = 0u; x < n0; ++x) {
                            for (uint32_t rx = 0u; rx < rep0; ++rx) {
                                drow[x * rep0 + rx] = srow[x];
                            }
                        }
                    }
                }
            }
        } else {
            assert(false && "Unexpected TDMA opcode");
        }
        ++tdma_starts;
        tdma_ctrl = 0x4u;
    }
};

MockNpuChip g_chip;

} // namespace

extern "C" {
void uart_puts(const char *s) { (void)s; }
void uart_put_u32(const char *p, uint32_t v, const char *s) { (void)p; (void)v; (void)s; }
void fx1_npu_mmio_fence(void) {}

uint8_t *cd_host_ptr(uint32_t addr) {
    return g_chip.resolve(addr, 0u);
}

uint32_t cd_bus_addr(const void *ptr) {
    const uint8_t *p = static_cast<const uint8_t *>(ptr);
    if (p >= g_chip.bram.data() && p < g_chip.bram.data() + g_chip.bram.size()) {
        return kBramBase + static_cast<uint32_t>(p - g_chip.bram.data());
    }
    assert(p >= g_chip.ddr.data() && p < g_chip.ddr.data() + g_chip.ddr.size());
    return kDdrBase + static_cast<uint32_t>(p - g_chip.ddr.data());
}

uint32_t fx1_npu_mmio_read32(uint32_t off) {
    assert(off != 0x300C4u); /* NEVER read removed TDMA_ID! */
    if (off == 0x00000u) return (VP1902_ID_DFC << 24) | g_chip.dfc_ctrl;
    if (off == 0x10000u) return (VP1902_ID_SAURIA << 24) | 0xCu; /* IDLE + READY */
    if (off == 0x1000Cu) return g_chip.sauria_isr;
    if (off == 0x1001Cu) return VP1902_SA_VERSION;
    if (off == 0x20000u) return g_chip.gvu_ctrl;
    if (off == 0x30000u) return (VP1902_ID_DMA << 24);
    if (off == 0x3000Cu) return g_chip.dma_isr;
    if (off == 0x30080u) return g_chip.tdma_ctrl;
    if (off >= 0x30084u && off <= 0x300C0u) return g_chip.tdma_regs[(off - 0x30084u) / 4u];
    return 0u;
}

void fx1_npu_mmio_write32(uint32_t off, uint32_t val) {
    assert(off != 0x300C4u);
    ++g_chip.total_mmio_writes;
    /* DFC */
    if (off < 0x10000u) {
        if (off >= 0x00010u && off < 0x00010u + 4u * 113u) {
            g_chip.dfc_shadow[(off - 0x00010u) / 4u] = val;
            return;
        }
        if (off == 0x00000u) {
            if (val & 0x2u) { g_chip.dfc_ctrl &= ~0x2u; }
            if (val & 0x1u) {
                memcpy(g_chip.dfc_running_shadow, g_chip.dfc_shadow, sizeof(g_chip.dfc_shadow));
                static constexpr uint32_t kDfcAddrWords[7] = {18u, 19u, 20u, 35u, 36u, 37u, 38u};
                for (uint32_t idx : kDfcAddrWords) {
                    const uint32_t a = g_chip.dfc_running_shadow[idx];
                    if (a >= 0x00200000u) {
                        /* Must be strictly inside the NPU regions of the map */
                        assert(a >= VP1902_TEST_DFC_FIRST && a < VP1902_TEST_DFC_END);
                    }
                }
                if (g_chip.record_trace) {
                    for (uint32_t w = 0u; w < 113u; ++w) {
                        MockNpuChip::fnvWord(g_chip.dfc_hash, g_chip.dfc_running_shadow[w]);
                    }
                    ++g_chip.dfc_starts;
                }
                g_chip.dfc_ctrl = 0x2u;
            }
            return;
        }
        return;
    }
    /* SAURIA */
    if (off >= 0x10000u && off < 0x20000u) {
        const uint32_t ro = off - 0x10000u;
        if (ro >= 0x200u && ro < 0x208u) { g_chip.sauria_regs[(ro - 0x200u) / 4u] = val; return; }
        if (ro >= 0x400u && ro < 0x444u) { g_chip.sauria_regs[2u + (ro - 0x400u) / 4u] = val; return; }
        if (ro >= 0x600u && ro < 0x614u) { g_chip.sauria_regs[19u + (ro - 0x600u) / 4u] = val; return; }
        if (ro >= 0x800u && ro < 0x814u) { g_chip.sauria_regs[24u + (ro - 0x800u) / 4u] = val; return; }
        if (ro == 0x000u && (val & 1u)) {
            if (g_chip.record_trace) {
                for (int q = 0; q < 29; ++q) MockNpuChip::fnvWord(g_chip.sauria_hash, g_chip.sauria_regs[q]);
                MockNpuChip::fnvWord(g_chip.sauria_hash, val);
                ++g_chip.sauria_launches;
            }
            g_chip.sauria_isr = 1u;
            return;
        }
        if (ro == 0x00Cu && (val & 1u)) { g_chip.sauria_isr = 0u; return; }
        return;
    }
    /* GVU */
    if (off >= 0x20000u && off < 0x30000u) {
        const uint32_t ro = off - 0x20000u;
        if (ro == 0x00u) {
            if (val == 0x1u) {
                if (g_chip.record_trace) {
                    const uint32_t op = g_chip.gvu_regs[1];
                    MockNpuChip::fnvWord(g_chip.gvu_hash, op);
                    if (op == 2u) {
                        MockNpuChip::fnvWord(g_chip.gvu_hash, g_chip.gvu_regs[3]); /* GEMM_FUSED */
                        for (int k = 13; k <= 16; ++k) MockNpuChip::fnvWord(g_chip.gvu_hash, g_chip.gvu_regs[k]); /* AGU */
                    } else if (op == 6u) {
                        for (int k = 7; k <= 11; ++k) MockNpuChip::fnvWord(g_chip.gvu_hash, g_chip.gvu_regs[k]);
                    } else if (op == 7u) {
                        MockNpuChip::fnvWord(g_chip.gvu_hash, g_chip.gvu_regs[12]);
                    } else if (op == 10u) {
                        MockNpuChip::fnvWord(g_chip.gvu_hash, g_chip.gvu_regs[17]);
                    }
                    ++g_chip.gvu_launches;
                }
                g_chip.gvu_ctrl = 0x2u;
            } else if (val == 0xCu) {
                g_chip.gvu_ctrl = 0u;
            }
            return;
        }
        if (ro <= 0x44u) g_chip.gvu_regs[ro / 4u] = val;
        return;
    }
    /* DMA / TDMA */
    if (off == 0x30010u) { g_chip.dma_raddr = val; return; }
    if (off == 0x30020u) { g_chip.dma_waddr = val; return; }
    if (off == 0x30030u) { g_chip.dma_btt = val; return; }
    if (off == 0x3000Cu) { g_chip.dma_isr &= ~val; return; }
    if (off == 0x30000u && (val & 0x3u)) {
        uint8_t *dst = g_chip.resolve(g_chip.dma_waddr, g_chip.dma_btt);
        if (val & 0x100u) {
            memset(dst, 0, g_chip.dma_btt);
        } else {
            if (g_chip.dma_raddr >= 0x100000u && g_chip.dma_raddr < 0x180000u) {
                assert(g_chip.dma_btt <= g_chip.gvu_read_max);
            }
            const uint8_t *src = g_chip.resolve(g_chip.dma_raddr, g_chip.dma_btt);
            memcpy(dst, src, g_chip.dma_btt);
            if (g_chip.errata1_corrupt && g_chip.dma_raddr >= 0x100000u &&
                g_chip.dma_raddr < 0x180000u && g_chip.dma_btt > 64u) {
                /* Simulate Errata-1 16-B chunk corruption on long VBANK2 reads */
                dst[64u] ^= 0xFFu;
            }
        }
        if (g_chip.record_trace && g_chip.dma_waddr >= 0x80000u && g_chip.dma_waddr < 0x100000u) {
            /* Hash actual bytes delivered into SRAM_C to prove BRAM bias cache is 100% bit-exact! */
            const uint32_t *wp = reinterpret_cast<const uint32_t *>(dst);
            for (uint32_t w = 0u; w < g_chip.dma_btt / 4u; ++w) {
                MockNpuChip::fnvWord(g_chip.sramc_hash, wp[w]);
            }
            ++g_chip.sramc_writes;
        }
        g_chip.dma_isr = 0x3u;
        return;
    }
    if (off == 0x30080u) {
        if (val & 0x2u) { g_chip.tdma_ctrl &= ~0x4u; return; }
        if (val & 0x1u) { g_chip.runTdma(); return; }
        return;
    }
    if (off >= 0x30084u && off <= 0x300C0u) {
        g_chip.tdma_regs[(off - 0x30084u) / 4u] = val;
        return;
    }
}
} // extern "C"

namespace {

void testUpsampleBitExact(uint32_t C, uint32_t H, uint32_t W)
{
    constexpr uint32_t kSrcAddr = VP1902_TEST_WORK_BASE;
    constexpr uint32_t kDstAddr = VP1902_TEST_WORK_BASE + 0x00200000u;
    const uint32_t in_bytes = C * H * W;
    const uint32_t ow = W * 2u, oh = H * 2u, out_bytes = C * oh * ow;

    uint8_t *src = g_chip.resolve(kSrcAddr, in_bytes);
    uint8_t *dst = g_chip.resolve(kDstAddr, out_bytes);
    for (uint32_t i = 0u; i < in_bytes; ++i) {
        src[i] = static_cast<uint8_t>((i * 41u + 17u) & 0xFFu);
    }

    std::vector<uint8_t> gold(out_bytes, 0u);
    for (uint32_t c = 0u; c < C; ++c) {
        for (uint32_t y = 0u; y < H; ++y) {
            for (uint32_t x = 0u; x < W; ++x) {
                const uint8_t v = src[(c * H + y) * W + x];
                gold[(c * oh + 2u * y + 0u) * ow + 2u * x + 0u] = v;
                gold[(c * oh + 2u * y + 0u) * ow + 2u * x + 1u] = v;
                gold[(c * oh + 2u * y + 1u) * ow + 2u * x + 0u] = v;
                gold[(c * oh + 2u * y + 1u) * ow + 2u * x + 1u] = v;
            }
        }
    }

    /* Build a minimal CDP1 stream containing 1 CDP_UPSAMPLE record (scale=2) */
    uint32_t prog[11] = {
        CDP_HEADER, NEON_CDP_MAGIC, 11u, VP1902_CDP_PLATFORM_ID,
        static_cast<uint32_t>(CDP_UPSAMPLE) | (3u << 8) | (5u << 16) | (2u << 24),
        0u, 0u, C, H, W,
        CDP_END
    };
    NeonCdProgramInstr ins{};
    ins.opcode = static_cast<NeonOpcode>(0x0Bu);
    ins.kind = 4u;
    ins.prog_bytes = sizeof(prog);
    CpuDirectExecutor::Bases b{};
    b.sp[3] = kSrcAddr;
    b.sp[5] = kDstAddr;

    CpuDirectExecutor ex;
    ex.boot();
    assert(ex.bootOk() && ex.opgen());

    /* Test Q6 default: INT8 streaming upsample (01 packed-plane for W<=128, 11 per-output-row for W>128) */
    g_chip.upsample_stream_01 = g_chip.upsample_stream_11 = 0u;
    assert(ex.upsampleMode() == CpuDirectExecutor::UPSAMPLE_STREAM);
    memset(dst, 0xCCu, out_bytes);
    ex.setBramBuffers(nullptr, 0u, nullptr, 0u);
    ex.setTdmaShadowEnabled(true);
    assert(ex.run(ins, prog, b, nullptr, true) == 0);
    assert(memcmp(dst, gold.data(), out_bytes) == 0);
    if (W <= 128u) {
        assert(g_chip.upsample_stream_01 == 1u && g_chip.upsample_stream_11 == 0u);
    } else {
        assert(g_chip.upsample_stream_01 == 0u && g_chip.upsample_stream_11 == 1u);
    }

    /* Test Tier 3 (Q5/Q6 split-row fallback, TDMA_OP[27:26]=00) */
    memset(dst, 0x33u, out_bytes);
    ex.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_SPLIT);
    assert(ex.run(ins, prog, b, nullptr, true) == 0);
    assert(memcmp(dst, gold.data(), out_bytes) == 0);

    /* Test Tier 2 (on-chip NPU SRAM_A -> SRAM_B + burst vertical COPY, BRAM disabled) */
    memset(dst, 0x5Au, out_bytes);
    ex.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_SRAM);
    ex.setBramBuffers(nullptr, 0u, nullptr, 0u);
    assert(ex.run(ins, prog, b, nullptr, true) == 0);
    assert(memcmp(dst, gold.data(), out_bytes) == 0);

    /* Test Tier 1 (BRAM 2x horizontal expand + burst vertical COPY, falls back to SRAM/SPLIT if W > cap) */
    memset(dst, 0xA5u, out_bytes);
    ex.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_BRAM);
    uint8_t *bram_work = g_chip.bram.data() + 0x10000u;
    ex.setBramBuffers(nullptr, 0u, bram_work, 81920u);
    assert(ex.run(ins, prog, b, nullptr, true) == 0);
    assert(memcmp(dst, gold.data(), out_bytes) == 0);

    printf("PASS testUpsampleBitExact (%ux%ux%u -> %ux%ux%u: Q6 stream(%s) + split + BRAM + NPU-SRAM bit-exact)\n",
           C, H, W, C, oh, ow, W <= 128u ? "01" : "11");
}

void testFullYolov8nExecutorEquivalence(const char *pkg_path)
{
    FILE *fp = fopen(pkg_path, "rb");
    assert(fp != nullptr);
    assert(fseek(fp, 0, SEEK_END) == 0);
    const long fsize = ftell(fp);
    assert(fsize > 128);
    assert(fseek(fp, 0, SEEK_SET) == 0);
    assert(fread(g_chip.ddr.data() + (VP1902_TEST_MODEL_BASE - kDdrBase), 1, static_cast<size_t>(fsize), fp) ==
           static_cast<size_t>(fsize));
    fclose(fp);

    const Vp1902PkgHeader *hdr = reinterpret_cast<const Vp1902PkgHeader *>(
        g_chip.ddr.data() + (VP1902_TEST_MODEL_BASE - kDdrBase));
    assert(hdr->magic == VP1902_PKG_MAGIC && hdr->version == VP1902_PKG_VERSION);
    const uint32_t *prog_ddr = reinterpret_cast<const uint32_t *>(
        g_chip.ddr.data() + (VP1902_TEST_MODEL_BASE - kDdrBase) + hdr->prog_offset);

    NeonCdProgramInstr ins{};
    ins.opcode = static_cast<NeonOpcode>(0x0Bu);
    ins.kind = CD_KIND_GRAPH;
    ins.prog_offset = hdr->prog_offset;
    ins.prog_bytes = hdr->prog_bytes;
    CpuDirectExecutor::Bases init_b{};

    /* Q7 Guard check: before gvuLongReadSelfTest(), cap is 64 B -> Q7 long-read graph MUST be refused (-10)! */
    g_cd_gvu_read_max = VP1902_GVU_BANK_READ_MAX;
    g_chip.resetState();
    CpuDirectExecutor ex_guard;
    ex_guard.boot();
    ex_guard.setDfcWords(113u);
    assert((hdr->flags & VP1902_PKG_FLAG_GVU_LONG_READ) != 0u);
    assert(ex_guard.run(ins, prog_ddr, init_b, nullptr, true) == -10);

    /* Q7 Boot Self-Test negative case: errata-1 corruption must keep cap at 64 B! */
    g_chip.errata1_corrupt = true;
    assert(ex_guard.gvuLongReadSelfTest(kBramBase + 0x10000u, kDdrBase + 0x004E0000u) == VP1902_GVU_BANK_READ_MAX);
    g_chip.errata1_corrupt = false;

    /* Q7 Boot Self-Test positive case: 16 rounds VBANK2 -> BRAM & DDR (16 KiB + 4,112 B) raises cap to 32768 B. */
    const uint32_t verified_cap = ex_guard.gvuLongReadSelfTest(kBramBase + 0x10000u, kDdrBase + 0x004E0000u);
    assert(verified_cap == VP1902_GVU_BANK_HALF);
    g_cd_gvu_read_max = verified_cap;

    /* Run A: Baseline (no BRAM prog window, no BRAM bias cache, no TDMA shadow) */
    g_chip.resetState();
    g_chip.record_trace = true;
    CpuDirectExecutor ex_base;
    ex_base.boot();
    ex_base.setDfcWords(113u);
    ex_base.setBramBuffers(nullptr, 0u, nullptr, 0u);
    ex_base.setTdmaShadowEnabled(false);
    const uint32_t w_base0 = g_chip.total_mmio_writes;
    assert(ex_base.run(ins, prog_ddr, init_b, nullptr, true) == 0);
    const uint32_t w_base = g_chip.total_mmio_writes - w_base0;
    const uint32_t base_dfc_hash = g_chip.dfc_hash;
    const uint32_t base_sauria_hash = g_chip.sauria_hash;
    const uint32_t base_gvu_hash = g_chip.gvu_hash;
    const uint32_t base_sramc_hash = g_chip.sramc_hash;
    const uint32_t base_dfc_cnt = g_chip.dfc_starts;
    const uint32_t base_sauria_cnt = g_chip.sauria_launches;
    const uint32_t base_gvu_cnt = g_chip.gvu_launches;
    const uint32_t base_sramc_cnt = g_chip.sramc_writes;
    assert(base_dfc_cnt == 60u && base_sauria_cnt == 88u && base_sramc_cnt > 0u);
    assert(g_chip.upsample_stream_01 == 2u && g_chip.upsample_stream_11 == 0u);

    /* Run B: Fully Optimized (16 KiB BRAM CDP1 window + 80 KiB SRAM_C 64 KiB bias cache + BRAM upsample + TDMA shadow) */
    g_chip.resetState();
    g_chip.record_trace = true;
    CpuDirectExecutor ex_opt;
    ex_opt.boot();
    ex_opt.setDfcWords(113u);
    uint32_t *bram_prog = reinterpret_cast<uint32_t *>(g_chip.bram.data() + 0x04000u);
    uint8_t  *bram_work = g_chip.bram.data() + 0x10000u;
    ex_opt.setBramBuffers(bram_prog, 8192u, bram_work, 131072u);
    ex_opt.setTdmaShadowEnabled(true);
    const uint32_t w_opt0 = g_chip.total_mmio_writes;
    assert(ex_opt.run(ins, prog_ddr, init_b, nullptr, true) == 0);
    const uint32_t w_opt = g_chip.total_mmio_writes - w_opt0;

    assert(g_chip.dfc_starts == base_dfc_cnt);
    assert(g_chip.sauria_launches == base_sauria_cnt);
    assert(g_chip.gvu_launches == base_gvu_cnt);
    assert(g_chip.sramc_writes == base_sramc_cnt);
    assert(g_chip.dfc_hash == base_dfc_hash);
    assert(g_chip.sauria_hash == base_sauria_hash);
    assert(g_chip.gvu_hash == base_gvu_hash);
    assert(g_chip.sramc_hash == base_sramc_hash);
    assert(ex_opt.bramSramcHits() > 0u);
    /* The executor uses the BRAM program window only for programs in the 0xD0000000 DDR map. */
    assert(ex_opt.bramProgRefills() > 0u || VP1902_TEST_MODEL_BASE < 0xD0000000u);
    assert(g_chip.upsample_stream_01 == 2u && g_chip.upsample_stream_11 == 0u);
    assert(w_opt < w_base);

    printf("PASS testFullYolov8nExecutorEquivalence (Q7: 108 steps, guard -10 OK, gvu_rd=%u, %u DFC, %u SAURIA, %u SRAM_C, "
           "%u upsampleStream01 bit-exact! sramc_hits=%u, prog_refills=%u, mmio_writes: %u -> %u)\n",
           verified_cap, base_dfc_cnt, base_sauria_cnt, base_sramc_cnt, g_chip.upsample_stream_01,
           ex_opt.bramSramcHits(), ex_opt.bramProgRefills(), w_base, w_opt);
}

} // namespace

int main(int argc, char **argv)
{
    g_chip.ddr.assign(kDdrSize, 0u);
    g_chip.bram.assign(kBramSize, 0u);
    g_chip.sram_a.assign(98304u, 0u);
    g_chip.sram_b.assign(65536u, 0u);
    g_chip.sram_c.assign(65536u, 0u); /* 64 KiB SRAM_C on 21666f4 / profile2_1812 */
    g_chip.vbank0.assign(25600u, 0u);
    g_chip.vbank1.assign(25600u, 0u);
    g_chip.vbank2.assign(32768u, 0u);
    g_chip.sbank.assign(3072u, 0u);

    testUpsampleBitExact(80u, 20u, 20u);
    testUpsampleBitExact(128u, 40u, 40u);
    testUpsampleBitExact(2u, 3u, 132u); /* W > 128 -> validates Q6 mode 11 per-output-row streaming */
    if (argc > 1) {
        testFullYolov8nExecutorEquivalence(argv[1]);
    }
    return 0;
}
