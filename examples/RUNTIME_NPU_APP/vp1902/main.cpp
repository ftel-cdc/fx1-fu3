#include "fx1_vp1902_memory_map.h"
#include "uart.h"

#if defined(FX1_VP1902_PROFILE_UNIFIED)
#include <stdint.h>
#include <string.h>
#include "Vp1902GraphRunner.h"
#include "Vp1902IspBridge.h"
#include "Vp1902ModelPkg.h"
#include "Vp1902OutputRing.h"
#include "Vp1902Preprocess.h"
#include "fx1_isp/fx1_isp_csr.h"

namespace {

/* Large ISP state lives in PL DDR4 .workspace (0xD1500000, 1 MiB) to keep BRAM DATA small. */
Vp1902IspBridge g_isp __attribute__((section(".workspace")));
/* Fast zero-wait-state DATA BRAM DMA buffers (0xC004xxxx; 16 KiB + 80 KiB = 96 KiB / 256 KiB).
 * Used strictly by CpuDirectExecutor (CDP1 window, Conv2D SRAM_C bias cache, BRAM upsample);
 * HWC->NCHW preprocess is 100% NPU DMA (zero BRAM DMA). */
alignas(64) uint32_t g_bram_prog_win[4096];
alignas(64) uint8_t  g_bram_work_buf[81920];
Vp1902GraphRunner g_runner;
Vp1902MemoryRegions g_regions{};
Vp1902NpuDmaPort g_npu_dma_port{};
Vp1902OutputRing g_out_ring{};
Vp1902PreprocMode g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
bool g_isp_ok = false;
bool g_npu_ok = false;
bool g_bram_dma_ok = false;
bool g_bram_accel_on = false;
bool g_tdma_shadow_ok = false;
bool g_step_log = true; /* per-step timing CSV over UART every inference */
bool g_sauria_gvu_ok = false;
bool g_sram_gvu_ok = false;
bool g_sram_ok = false;
bool g_gvu_xor_ok = false;
bool g_use_gvu_xor = false;
bool g_rgb_archive_valid = false;
bool g_last_infer_valid = false;
uint32_t g_last_pump_cycles = 0u;
uint32_t g_rgb_archive_frame = 0u;
uint32_t g_infer_count = 0u;
Vp1902IspFrame g_last_frame{};
Vp1902RunStats g_last_stats{};
Vp1902PreprocStats g_last_pre_stats{};
Vp1902OutSlotHandle g_last_published{};

/* Safe scratch inside 64 MiB NPU_WORK (above STAGE 256 KiB + ROWSTK ~1.5 MiB + PP 6 KiB). */
constexpr uint32_t kGvuLutScratchAddr  = FX1_VP1902_NPU_WORK_BASE + 0x001D0000u; /* 8 KiB scratch (LUT+WEI+SBANK) */
constexpr uint32_t kGvuTestScratchAddr = FX1_VP1902_NPU_WORK_BASE + 0x001D2000u; /* 128 B */
constexpr uint32_t kUploadChunk = 1024u;
constexpr uint32_t kRxTimeoutCycles = 5u * FX1_VP1902_CLOCK_HZ;
constexpr uint32_t kAcquireTimeoutCycles = 2u * FX1_VP1902_CLOCK_HZ;
constexpr uint32_t kPumpIntervalCycles = FX1_VP1902_CLOCK_HZ / 50u; /* 20 ms throttle */

void ispPumpTrampoline(void)
{
    if (g_isp_ok) {
        g_last_pump_cycles = fx1_cycles();
        vp1902_isp_pump(&g_isp);
    }
}

void ispPumpCb(void *user)
{
    (void)user;
    if (!g_isp_ok) return;
    const uint32_t now = fx1_cycles();
    if ((now - g_last_pump_cycles) >= kPumpIntervalCycles) {
        g_last_pump_cycles = now;
        vp1902_isp_pump(&g_isp);
    }
}

void logHex(const char *label, uint32_t v)
{
    uart_puts(label);
    uart_puts("=0x");
    uart_put_hex(v);
    uart_puts("\r\n");
}

void copyWordsWithPump(uint32_t dst_addr, uint32_t src_addr, uint32_t bytes)
{
    volatile uint32_t *dst = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(dst_addr));
    const volatile uint32_t *src = reinterpret_cast<const volatile uint32_t *>(static_cast<uintptr_t>(src_addr));
    const uint32_t words = bytes >> 2;
    for (uint32_t i = 0u; i < words; ++i) {
        dst[i] = src[i];
        if ((i & 4095u) == 0u) ispPumpTrampoline();
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

bool parseU32Dec(const char *s, uint32_t *out)
{
    if (!s || !*s || !out) return false;
    uint32_t v = 0u;
    while (*s) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    *out = v;
    return true;
}

bool parseU32Hex(const char *s, uint32_t *out)
{
    if (!s || !*s || !out) return false;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    if (!*s) return false;
    uint32_t v = 0u;
    unsigned digits = 0u;
    while (*s) {
        uint32_t d = 0u;
        if (*s >= '0' && *s <= '9') d = static_cast<uint32_t>(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = static_cast<uint32_t>(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = static_cast<uint32_t>(*s - 'A' + 10);
        else return false;
        if (++digits > 8u) return false;
        v = (v << 4) | d;
        ++s;
    }
    *out = v;
    return true;
}

const char *preprocModeName(Vp1902PreprocMode m)
{
    if (m == VP1902_PREPROC_NPU_SAURIA_GVU) return "npu_sauria_gvu";
    if (m == VP1902_PREPROC_NPU_SRAM_GVU) return "npu_sram_gvu";
    if (m == VP1902_PREPROC_NPU_SRAM) return "npu_sram";
    if (m == VP1902_PREPROC_NPU_DMA) return "npu_dma";
    return "cpu_packed32";
}

void printHelp(void)
{
    uart_puts("VP1902 ISP+NPU READY (CDG1/MDP2): help | probe | status | prof | ring | claim | "
              "release <slot> <gen> | verify | upload <addr> <len> <crc> | baud <div> | "
              "preproc <npu_sauria_gvu|npu_sram_gvu|npu_sram|npu_dma|cpu> | bram <on|off> | "
              "xor <gvu|cpu> | fnv <on|off> | steplog <on|off> | test dma | snap | infer [N] | stream | "
              "dump rgb | dump out <0|1> | exit\r\n");
}

bool probeBramDmaSelfTest(void)
{
    if (!g_npu_ok || !g_runner.opgenReady()) return false;
    const uint32_t bram_bus = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bram_work_buf));
    return vp1902_probe_bram_dma(&g_npu_dma_port, kGvuTestScratchAddr, nullptr,
                                 bram_bus, g_bram_work_buf) == 0;
}

bool probeTdmaShadowSelfTest(void)
{
    if (!g_npu_ok || !g_runner.opgenReady()) return false;
    constexpr uint32_t kSrc = kGvuTestScratchAddr;
    constexpr uint32_t kDst = kGvuTestScratchAddr + 64u;
    uint8_t *src = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kSrc));
    uint8_t *dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kDst));
    for (uint32_t i = 0u; i < 16u; ++i) {
        src[i] = static_cast<uint8_t>((i * 11u + 3u) & 0xFFu);
        dst[i] = 0x55u;
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    const uint32_t regs[16] = {
        0u, kSrc, kDst, (1u | (1u << 16)), 1u, 0u, 16u,
        16u, 16u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    for (uint32_t k = 0u; k < 16u; ++k) {
        g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30084u + 4u * k, regs[k]);
    }
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30080u, 0x1u);
    bool done = false;
    for (uint32_t p = 0u; p < 500000u; ++p) {
        if ((g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x30080u) & 0x4u) == 0x4u) {
            done = true;
            break;
        }
    }
    if (!done) return false;
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30080u, 0x2u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3000Cu, 0x3u);
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    for (uint32_t i = 0u; i < 16u; ++i) {
        if (dst[i] != src[i]) return false;
    }
    /* Confirm all 16 RW descriptor registers (0x30084..0x300C0; NEVER 0x300C4!) persist unmodified. */
    for (uint32_t k = 0u; k < 16u; ++k) {
        if (g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x30084u + 4u * k) != regs[k]) {
            return false;
        }
    }
    return true;
}

bool probeGvuXorSelfTest(void)
{
    if (!g_npu_ok || !g_runner.opgenReady()) return false;
    uint8_t *buf = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kGvuTestScratchAddr));
    for (uint32_t i = 0u; i < 64u; ++i) {
        buf[i] = static_cast<uint8_t>((i * 5u + 17u) & 0xFFu);
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    const int rc = vp1902_npu_gvu_xor_msb(&g_npu_dma_port, kGvuTestScratchAddr, 64u,
                                          kGvuLutScratchAddr, nullptr, nullptr, nullptr, nullptr);
    g_runner.resetLutCache();
    g_runner.resetHwShadow();
    if (rc != 0) return false;
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint8_t want = static_cast<uint8_t>(((i * 5u + 17u) & 0xFFu) ^ 0x80u);
        if (buf[i] != want) return false;
    }
    return true;
}

void probeFastPreprocSelfTests(void)
{
    g_sauria_gvu_ok = false;
    g_sram_gvu_ok = false;
    g_sram_ok = false;
    if (!g_npu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_DMA;
        uart_puts("[PREPROC] NPU probe unavailable; selected=npu_dma\r\n");
        return;
    }

    constexpr uint32_t kW = 64u, kH = 64u, kBytes = kW * kH * 3u;
    constexpr uint32_t kSrcAddr  = FX1_VP1902_NCHW_BASE + 0x00200000u;
    constexpr uint32_t kDstAddr  = FX1_VP1902_NCHW_BASE + 0x00220000u;
    constexpr uint32_t kGoldAddr = FX1_VP1902_NCHW_BASE + 0x00240000u;
    uint8_t *src = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kSrcAddr));
    uint8_t *dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kDstAddr));
    uint8_t *gold = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kGoldAddr));

    for (uint32_t i = 0u; i < kBytes; ++i) {
        src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    (void)vp1902_rgb888_to_nchw(src, gold, kW, kH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr);
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    Vp1902NpuDmaPort probe_port = g_npu_dma_port;
    probe_port.poll_limit = 2000000u;

    /* 0. Ultra-fast systolic SAURIA 1x3 stride-3 + GVU GEMM_FUSED (^0x80) + 32-B TDMA path. */
    if (g_runner.opgenReady() && g_gvu_xor_ok) {
        memset(dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        Vp1902PreprocStats st{};
        if (vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                                   kGvuLutScratchAddr, nullptr, nullptr, nullptr, &st) == 0) {
            bool ok = true;
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (dst[i] != gold[i]) { ok = false; break; }
            }
            g_sauria_gvu_ok = ok;
        }
    }

    /* 1. Fused 100% NPU-DMA+GVU path: DDR->SRAM_A->(3D COPY)->SRAM_B->VBANK0->GVU->SRAM_A->(3D COPY)->DDR. */
    if (g_runner.opgenReady() && g_gvu_xor_ok) {
        memset(dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        Vp1902PreprocStats st{};
        if (vp1902_npu_sram_gvu_hwc_to_nchw_int8(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                                 kGvuLutScratchAddr, nullptr, nullptr, nullptr, &st) == 0) {
            bool ok = true;
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (dst[i] != gold[i]) { ok = false; break; }
            }
            g_sram_gvu_ok = ok;
        }
    }

    /* 2. On-chip SRAM-staged 3D-stride NPU-DMA path (uint8 -> separate GVU/CPU XOR). */
    if (g_runner.opgenReady()) {
        memset(dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        Vp1902PreprocStats st{};
        if (vp1902_npu_dma_sram_hwc_to_nchw(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                            nullptr, nullptr, &st) == 0) {
            bool ok = true;
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (static_cast<uint8_t>(dst[i] ^ 0x80u) != gold[i]) { ok = false; break; }
            }
            g_sram_ok = ok;
        }
    }

    /* 3. Direct PL DDR4 3D-stride NPU-DMA path (always verified as fallback). */
    bool npu_dma_ok = false;
    {
        memset(dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        Vp1902PreprocStats st{};
        if (vp1902_npu_dma_hwc_to_nchw(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                       nullptr, nullptr, &st) == 0) {
            bool ok = true;
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (static_cast<uint8_t>(dst[i] ^ 0x80u) != gold[i]) { ok = false; break; }
            }
            npu_dma_ok = ok;
        }
    }

    if (g_sauria_gvu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
    } else if (g_sram_gvu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SRAM_GVU;
    } else if (g_sram_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SRAM;
    } else {
        g_preproc_mode = VP1902_PREPROC_NPU_DMA;
    }

    g_runner.resetLutCache();
    g_runner.resetHwShadow();
    uart_put_u32("[PREPROC] sauria_gvu=", g_sauria_gvu_ok ? 1u : 0u, " sram_gvu=");
    uart_put_u32("", g_sram_gvu_ok ? 1u : 0u, " sram=");
    uart_put_u32("", g_sram_ok ? 1u : 0u, " npu_dma=");
    uart_put_u32("", npu_dma_ok ? 1u : 0u, " selected=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts("\r\n");
}

void cmdProf(void)
{
    if (!g_last_infer_valid) {
        uart_puts("PROF no inference completed yet\r\n");
        return;
    }
    constexpr uint32_t kCycPerMs = FX1_VP1902_CLOCK_HZ / 1000u;
    const uint32_t pre_dma_ms = g_last_pre_stats.dma_cycles / kCycPerMs;
    const uint32_t pre_xor_ms = g_last_pre_stats.xor_cycles / kCycPerMs;
    const uint32_t conv_ms = g_last_stats.conv_cycles / kCycPerMs;
    const uint32_t add_ms = g_last_stats.add_cycles / kCycPerMs;
    const uint32_t pool_ms = g_last_stats.pool_cycles / kCycPerMs;
    const uint32_t copy_ms = g_last_stats.copy_cycles / kCycPerMs;
    const uint32_t up_ms = g_last_stats.upsample_cycles / kCycPerMs;
    const uint32_t lut_ms = g_last_stats.lut_direct_cycles / kCycPerMs;
    const uint32_t npu_ms = g_last_stats.total_cycles / kCycPerMs;
    const uint32_t fnv_ms = g_last_stats.fnv_cycles / kCycPerMs;
    const uint32_t slow_ms = g_last_stats.slowest_step_cycles / kCycPerMs;
    const uint32_t total_ms = pre_dma_ms + pre_xor_ms + npu_ms + fnv_ms;

    uart_puts("PROF pre_mode=");
    uart_puts(preprocModeName(g_last_pre_stats.mode_used));
    if (g_last_pre_stats.mode_used == VP1902_PREPROC_CPU_PACKED32) {
        uart_puts(" xor=fused");
    } else if (g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU ||
               g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_SRAM_GVU ||
               g_last_pre_stats.xor_used_gvu) {
        uart_puts(" xor=gvu");
    } else {
        uart_puts(" xor=cpu");
    }
    uart_puts(g_runner.bramAccelEnabled() ? " bram=on" : " bram=off");
    uart_puts(g_runner.tdmaShadowEnabled() ? " tdma_sh=on" : " tdma_sh=off");
    uart_put_u32(" pre_dma_ms=", pre_dma_ms, " pre_xor_ms=");
    uart_put_u32("", pre_xor_ms, " npu_ms=");
    uart_put_u32("", npu_ms, " fnv_ms=");
    uart_put_u32("", fnv_ms, " total_ms=");
    uart_put_u32("", total_ms, "\r\n");

    uart_put_u32("  BREAKDOWN conv_ms=", conv_ms, " add_ms=");
    uart_put_u32("", add_ms, " pool_ms=");
    uart_put_u32("", pool_ms, " copy_ms=");
    uart_put_u32("", copy_ms, " up_ms=");
    uart_put_u32("", up_ms, " lut_ms=");
    uart_put_u32("", lut_ms, "\r\n");

    uart_put_u32("  NPU steps=", g_last_stats.steps_run, " starts=");
    uart_put_u32("", g_last_stats.npu_starts, " dma=");
    uart_put_u32("", g_last_stats.dma_cmds, " opgen=");
    uart_put_u32("", g_last_stats.opgen_cmds, " sramc_hits=");
    uart_put_u32("", g_last_stats.bram_sramc_hits, " prog_refills=");
    uart_put_u32("", g_last_stats.bram_prog_refills, " slowest_step=");
    uart_put_u32("", g_last_stats.slowest_step_idx, " slowest_ms=");
    uart_put_u32("", slow_ms, "\r\n");
}

void cmdRingStatus(void)
{
    uart_puts("OUT_RING base=0x");
    uart_put_hex(g_out_ring.ring_bus_base);
    uart_puts(" stride=0x");
    uart_put_hex(g_out_ring.slot_stride);
    uart_put_u32(" ready=", g_out_ring.ready_count, " published=");
    uart_put_u32("", g_out_ring.total_published, " drop_oldest=");
    uart_put_u32("", g_out_ring.dropped_oldest_count, " host_slot=");
    if (g_out_ring.host_reading_slot < 0) uart_puts("none\r\n");
    else uart_put_u32("", static_cast<uint32_t>(g_out_ring.host_reading_slot), "\r\n");

    for (uint32_t s = 0u; s < VP1902_OUT_RING_SLOT_COUNT; ++s) {
        Vp1902OutSlotHeader h{};
        (void)vp1902_out_ring_read_header(&g_out_ring, s, &h);
        const uint32_t base = g_out_ring.ring_bus_base + s * g_out_ring.slot_stride;
        uart_put_u32("  slot=", s, " addr=0x");
        uart_put_hex(base);
        uart_puts(" state=");
        uart_puts(vp1902_slot_state_name(h.state));
        uart_put_u32(" seq=", h.seq, " gen=");
        uart_put_u32("", g_out_ring.generation[s], " isp_fid=0x");
        uart_put_hex(h.isp_frame_id);
        uart_puts(" reg@0x");
        uart_put_hex(base + h.reg_offset);
        uart_puts(" cls@0x");
        uart_put_hex(base + h.cls_offset);
        uart_puts("\r\n");
    }
}

void cmdClaim(void)
{
    Vp1902OutSlotHandle h{};
    const int rc = vp1902_out_ring_claim_latest(&g_out_ring, &h);
    if (rc != 0) {
        uart_put_u32("CLAIM_FAIL rc=-", static_cast<uint32_t>(-rc), "\r\n");
        return;
    }
    uart_put_u32("CLAIM_OK slot=", h.slot_id, " gen=");
    uart_put_u32("", h.generation, " seq=");
    uart_put_u32("", h.seq, " addr=0x");
    uart_put_hex(h.slot_bus_addr);
    uart_puts(" reg=0x");
    uart_put_hex(h.reg_bus_addr);
    uart_puts(" cls=0x");
    uart_put_hex(h.cls_bus_addr);
    uart_puts("\r\n");
}

void cmdRelease(const char *args)
{
    char tok[2][16];
    unsigned ti = 0u;
    const char *p = args;
    while (*p && ti < 2u) {
        while (*p == ' ') ++p;
        if (!*p) break;
        unsigned len = 0u;
        while (*p && *p != ' ') {
            if (len < sizeof(tok[0]) - 1u) tok[ti][len++] = *p;
            ++p;
        }
        tok[ti][len] = '\0';
        ++ti;
    }
    uint32_t sid = 0u, gen = 0u;
    if (ti != 2u || !parseU32Dec(tok[0], &sid) || !parseU32Dec(tok[1], &gen)) {
        uart_puts("RELEASE_FAIL usage: release <slot_dec> <gen_dec>\r\n");
        return;
    }
    const int rc = vp1902_out_ring_release(&g_out_ring, sid, gen);
    if (rc != 0) {
        uart_put_u32("RELEASE_FAIL rc=-", static_cast<uint32_t>(-rc), "\r\n");
        return;
    }
    uart_put_u32("RELEASE_OK slot=", sid, " state=FREE\r\n");
}

void printModelPlan(void)
{
    const Vp1902WorkspacePlan &p = g_runner.plan();
    if (!p.valid) {
        uart_puts("MODEL_STATUS=NOT_LOADED (upload yolov8n_vp1902_pkg.bin to 0x");
        uart_put_hex(FX1_VP1902_MODEL_DDR_BASE);
        uart_puts(" then run verify)\r\n");
        return;
    }
    uart_puts("MODEL_STATUS=READY (MDP2 Whole-Graph CDG1)\r\n");
    logHex("MODEL_PKG_BASE", p.pkg_base);
    logHex("MODEL_PKG_BYTES", p.pkg_bytes);
    logHex("MODEL_PKG_CRC32", p.payload_crc32);
    logHex("MODEL_SRC_CRC32", p.source_model_crc32);
    uart_put_u32("MODEL_STEPS=", p.num_steps, " ");
    uart_put_u32("FRAGS=", p.num_frags, " ");
    uart_put_u32("OVERRIDES=", p.num_overrides, " ");
    uart_put_u32("DFC_WORDS=", p.dfc_words, " ");
    uart_put_u32("INPUT_ENC=", p.input_encoding, "\r\n");
    logHex("MODEL_ARENA_BASE", p.arena_base);
    logHex("MODEL_STAGE_BASE", p.stage_base);
    logHex("MODEL_ROWSTK_BASE", p.rowstk_base);
    for (uint32_t k = 0u; k < p.num_outputs; ++k) {
        uart_put_u32("MODEL_OUT", k, "_BASE=0x");
        uart_put_hex(p.output_bases[k]);
        uart_put_u32(" BYTES=", p.output_bytes[k], "\r\n");
    }
    logHex("MODEL_BBOX_RING_BASE", p.bbox_ring_base);
    logHex("MODEL_WORKSPACE_END", p.workspace_end);
}

void cmdVerify(void)
{
    const int rc = g_runner.validateAndPlan(g_regions);
    if (rc == 0) {
        uart_puts("VERIFY_OK\r\n");
        printModelPlan();
    } else {
        uart_puts("VERIFY_FAIL rc=-");
        uart_put_u32("", static_cast<uint32_t>(-rc), "\r\n");
    }
}

void cmdProbe(void)
{
    const uint32_t isp_ver = *(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_ISP_BASE + FX1_ISP_COMMON_VER_ID_OFFSET);
    const uint32_t tune_id = *(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_ISP_BASE + FX1_ISP_TUNE_ID_OFFSET);
    logHex("PROBE_ISP_VER_ID", isp_ver);
    logHex("PROBE_ISP_TUNE_ID", tune_id);
    uart_put_u32("PROBE_ISP_OK=", g_isp_ok ? 1u : 0u, " ");
    uart_put_u32("PROBE_NPU_OK=", g_npu_ok ? 1u : 0u, " ");
    uart_put_u32("PROBE_OPGEN=", g_runner.opgenReady() ? 1u : 0u, " ");
    uart_put_u32("PROBE_BS=", g_runner.bitstreamId(), " ");
    uart_put_u32("PROBE_DFC_WORDS=", g_runner.dfcWords(), "\r\n");
    printModelPlan();
}

void cmdStatus(void)
{
    Vp1902IspStatus st{};
    vp1902_isp_get_status(&g_isp, &st);

    logHex("ISP_COMMON_VER_ID", st.common_ver_id);
    logHex("ISP_OUTPUT_ENABLE", st.output_enable);
    logHex("ISP_DMA_CTRL", st.dma_ctrl);
    logHex("ISP_DMA_STAT", st.dma_stat);
    logHex("ISP_INPUT_FRAMES", st.input_stream_frames);
    logHex("ISP_CH2_FRAMES", st.ch2_frame_count);
    logHex("ISP_CH2_ODMA_BUF_DONE", st.ch2_buf_done);
    logHex("ISP_CH2_ODMA_BUF_FREE", st.ch2_buf_free);
    for (unsigned i = 0u; i < 4u; ++i) {
        uart_put_u32("ISP_TUNE_CH2_BUF", i, "_FRAME=0x");
        uart_put_hex(st.ch2_slot_frame[i]);
        uart_puts("\r\n");
    }
    logHex("ISP_CH2_GEOM_STATUS", st.ch2_geom_status);
    uart_put_u32("ISP_CH2_OUT_W=", st.ch2_out_w, " ");
    uart_put_u32("ISP_CH2_OUT_H=", st.ch2_out_h, "\r\n");
    logHex("ISP_TUNE_ERROR", st.tune_error);
    logHex("ISP_DMA_ERR", st.dma_err);
    logHex("ISP_LSC_ERROR", st.lsc_error);
    logHex("ISP_APP_FRAMES", st.total_frames);
    logHex("ISP_LAST_FRAME_ID", st.last_frame_id);
    logHex("ISP_STALE_RECYCLED", st.stale_recycled_total);
    logHex("ISP_FAULT", st.fault);

    logHex("MAP_CH2_RGB_BASE", FX1_VP1902_CH2_RGB_BASE);
    logHex("MAP_CH2_RGB_STRIDE", FX1_VP1902_CH2_RGB_STRIDE);
    logHex("MAP_CH2_RGB_END", FX1_VP1902_CH2_RGB_END);
    logHex("MAP_WORK_BASE", FX1_VP1902_WORK_BASE);
    logHex("MAP_RGB_ARCHIVE_BASE", FX1_VP1902_RGB_ARCHIVE_BASE);
    logHex("MAP_NCHW_BASE", FX1_VP1902_NCHW_BASE);
    logHex("MAP_OUT_BASE", FX1_VP1902_OUT_BASE);
    logHex("MAP_NPU_WORK_BASE", FX1_VP1902_NPU_WORK_BASE);
    logHex("MAP_MODEL_BLOB_BASE", FX1_VP1902_MODEL_DDR_BASE);
    logHex("MAP_ARENA_BASE", FX1_VP1902_ARENA_BASE);

    uart_put_u32("NPU_READY=", g_npu_ok ? 1u : 0u, " ");
    uart_put_u32("NPU_DFC_WORDS=", g_runner.dfcWords(), " ");
    uart_puts("PREPROC_MODE=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts(g_runner.bramAccelEnabled() ? " BRAM=on" : " BRAM=off");
    uart_puts(g_runner.tdmaShadowEnabled() ? " TDMA_SH=on" : " TDMA_SH=off");
    uart_puts(g_use_gvu_xor ? " XOR=gvu " : " XOR=cpu ");
    uart_puts(g_runner.computeFnv() ? "FNV=on " : "FNV=off ");
    uart_put_u32("INFER_COUNT=", g_infer_count, "\r\n");
    printModelPlan();
}

void cmdTestDma(void)
{
    if (!g_npu_ok || !g_runner.opgenReady()) {
        uart_puts("DMA_TEST_FAIL npu opgen not ready\r\n");
        return;
    }
    /* Safe scratch inside 8 MiB NCHW window [0xD1800000..0xD1FFFFFF] above the 1.2 MiB NCHW tensor. */
    constexpr uint32_t kW = 64u, kH = 64u, kBytes = kW * kH * 3u;
    constexpr uint32_t kSrcAddr = FX1_VP1902_NCHW_BASE + 0x00200000u;
    constexpr uint32_t kDmaDst  = FX1_VP1902_NCHW_BASE + 0x00220000u;
    constexpr uint32_t kCpuDst  = FX1_VP1902_NCHW_BASE + 0x00240000u;
    uint8_t *src = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kSrcAddr));
    uint8_t *dma_dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kDmaDst));
    uint8_t *cpu_dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kCpuDst));

    for (uint32_t i = 0u; i < kBytes; ++i) {
        src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }
    memset(dma_dst, 0x5Au, kBytes);
    memset(cpu_dst, 0xA5u, kBytes);
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    Vp1902PreprocStats dst_st{};
    const int drc = vp1902_npu_dma_hwc_to_nchw(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                               kW, kH, kW * 3u, ispPumpCb, nullptr, &dst_st);
    const uint32_t t_cx0 = fx1_cycles();
    const int xrc = (drc == 0) ? vp1902_nchw_xor_msb_inplace(dma_dst, kBytes, ispPumpCb, nullptr) : drc;
    const uint32_t cpu_xor_cyc = fx1_cycles() - t_cx0;

    const uint32_t t_cpu0 = fx1_cycles();
    const int crc = vp1902_rgb888_to_nchw(src, cpu_dst, kW, kH, VP1902_INPUT_ENC_INT8_M128, ispPumpCb, nullptr);
    const uint32_t cpu_cyc = fx1_cycles() - t_cpu0;

    uint32_t mism = 0u;
    if (drc == 0 && xrc == 0 && crc == 0) {
        for (uint32_t i = 0u; i < kBytes; ++i) {
            if (dma_dst[i] != cpu_dst[i]) ++mism;
        }
    }
    /* Benchmark SRAM-staged ReDMA HWC->NCHW + hardware GVU LUT_DIRECT XOR. */
    memset(dma_dst, 0x5Au, kBytes);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    Vp1902PreprocStats sram_st{};
    uint32_t gvu_xor_cyc = 0u;
    const int src_rc = vp1902_npu_dma_sram_hwc_to_nchw(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                                       kW, kH, kW * 3u, ispPumpCb, nullptr, &sram_st);
    const int gxrc = (src_rc == 0)
        ? vp1902_npu_gvu_xor_msb(&g_npu_dma_port, kDmaDst, kBytes, kGvuLutScratchAddr, nullptr,
                                 ispPumpCb, nullptr, &gvu_xor_cyc)
        : src_rc;
    uint32_t sram_mism = 0u;
    if (src_rc == 0 && gxrc == 0 && crc == 0) {
        for (uint32_t i = 0u; i < kBytes; ++i) {
            if (dma_dst[i] != cpu_dst[i]) ++sram_mism;
        }
    }

    /* Benchmark fused on-chip SRAM + GVU LUT_DIRECT (zero intermediate DDR round-trip, zero BRAM DMA). */
    memset(dma_dst, 0x5Au, kBytes);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    Vp1902PreprocStats sgvu_st{};
    const int sgvu_rc = vp1902_npu_sram_gvu_hwc_to_nchw_int8(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                                             kW, kH, kW * 3u, kGvuLutScratchAddr, nullptr,
                                                             ispPumpCb, nullptr, &sgvu_st);
    uint32_t sgvu_mism = 0u;
    if (sgvu_rc == 0 && crc == 0) {
        for (uint32_t i = 0u; i < kBytes; ++i) {
            if (dma_dst[i] != cpu_dst[i]) ++sgvu_mism;
        }
    }

    /* Benchmark systolic SAURIA 1x3 stride-3 + GVU GEMM_FUSED (^0x80) + 32-B TDMA. */
    memset(dma_dst, 0x5Au, kBytes);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    Vp1902PreprocStats sauria_st{};
    const int sauria_rc = vp1902_npu_sauria_gvu_hwc_to_nchw_int8(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                                                 kW, kH, kW * 3u, kGvuLutScratchAddr, nullptr,
                                                                 ispPumpCb, nullptr, &sauria_st);
    uint32_t sauria_mism = 0u;
    if (sauria_rc == 0 && crc == 0) {
        for (uint32_t i = 0u; i < kBytes; ++i) {
            if (dma_dst[i] != cpu_dst[i]) ++sauria_mism;
        }
    }
    g_runner.resetLutCache();
    g_runner.resetHwShadow();

    if (drc != 0 || xrc != 0 || crc != 0 || mism != 0u || src_rc != 0 || gxrc != 0 || sram_mism != 0u ||
        sgvu_rc != 0 || sgvu_mism != 0u || sauria_rc != 0 || sauria_mism != 0u) {
        uart_put_u32("DMA_TEST_FAIL mism=", mism, " sram_mism=");
        uart_put_u32("", sram_mism, " sgvu_mism=");
        uart_put_u32("", sgvu_mism, " sauria_mism=");
        uart_put_u32("", sauria_mism, "\r\n");
        return;
    }
    uart_put_u32("DMA_TEST_PASS bytes=", kBytes, " mism=0 sauria_gvu_cyc=");
    uart_put_u32("", sauria_st.dma_cycles, " sram_gvu_cyc=");
    uart_put_u32("", sgvu_st.dma_cycles, " sram_cyc=");
    uart_put_u32("", sram_st.dma_cycles, " gvu_xor_cyc=");
    uart_put_u32("", gvu_xor_cyc, " cpu_xor_cyc=");
    uart_put_u32("", cpu_xor_cyc, " dma_cyc=");
    uart_put_u32("", dst_st.dma_cycles, " cpu_fused_cyc=");
    uart_put_u32("", cpu_cyc, "\r\n");
}

void cmdSnap(void)
{
    if (!g_isp_ok) {
        uart_puts("SNAP FAIL isp not ready\r\n");
        return;
    }
    Vp1902IspFrame fr{};
    if (vp1902_isp_acquire_latest(&g_isp, kAcquireTimeoutCycles, &fr) != 0) {
        uart_puts("SNAP FAIL timeout or stream fault\r\n");
        return;
    }
    copyWordsWithPump(FX1_VP1902_RGB_ARCHIVE_BASE, fr.rgb_addr, FX1_VP1902_CH2_RGB_BYTES);
    const int rel_rc = vp1902_isp_release_frame(&g_isp, &fr);
    if (rel_rc != 0) {
        uart_puts("SNAP FAIL release error\r\n");
        return;
    }
    g_rgb_archive_valid = true;
    g_rgb_archive_frame = fr.frame_id;
    uart_puts("ISP frame done size=640x640 RGB888 frame=0x");
    uart_put_hex(fr.frame_id);
    uart_put_u32(" slot=", fr.slot, " done_lock=0x");
    uart_put_hex(fr.done_csr_locked);
    uart_puts(" free_lock=0x");
    uart_put_hex(fr.free_csr_locked);
    uart_puts(" done_rel=0x");
    uart_put_hex(fr.done_csr_released);
    uart_puts(" free_rel=0x");
    uart_put_hex(fr.free_csr_released);
    uart_puts(" archive=0x");
    uart_put_hex(FX1_VP1902_RGB_ARCHIVE_BASE);
    uart_puts("\r\n");
}

void printStepLog(uint32_t iter, uint32_t seq, uint32_t fid, const Vp1902RunStats &st,
                  const Vp1902PreprocStats &pre)
{
    /* CSV for server-side capture (tools/fpga_timing_logger.py). Cycles @100 MHz: 100000 = 1 ms. */
    uart_put_u32("ITER,", iter, ",");
    uart_put_u32("", seq, ",0x");
    uart_put_hex(fid);
    uart_put_u32(",", pre.dma_cycles, ",");
    uart_put_u32("", pre.xor_cycles, ",");
    uart_put_u32("", st.total_cycles, ",");
    uart_put_u32("", st.steps_run, ",");
    uart_put_u32("", static_cast<uint32_t>(pre.mode_used), "\r\n");
    const uint32_t n = st.steps_run < VP1902_MAX_STEP_LOG ? st.steps_run : VP1902_MAX_STEP_LOG;
    for (uint32_t i = 0u; i < n; ++i) {
        uart_put_u32("STEP,", iter, ",");
        uart_put_u32("", i, ",");
        uart_put_u32("", st.step_kind[i], ",");
        uart_put_u32("", st.step_cycles[i], "\r\n");
    }
    uart_puts("ITER_END\r\n");
}

bool runOneInference(uint32_t iter_idx)
{
    if (!g_isp_ok || !g_npu_ok || !g_runner.plan().valid) {
        uart_puts("INFER_FAIL prerequisite missing (need ISP + NPU + verified model)\r\n");
        return false;
    }

    Vp1902IspFrame fr{};
    if (vp1902_isp_acquire_latest(&g_isp, kAcquireTimeoutCycles, &fr) != 0) {
        uart_puts("INFER_FAIL isp acquire timeout\r\n");
        return false;
    }

    /* Reserve a slot in the 4-slot FIFO output ring (0xD2000000..0xD3FFFFFF, 8 MiB/slot):
     * prefers FREE, otherwise reclaims oldest READY; NEVER overwrites HOST_READING. */
    Vp1902OutSlotHandle out_h{};
    const uint64_t isp_ts = (static_cast<uint64_t>(fr.frame_id) << 32) | static_cast<uint64_t>(fr.sof_ts);
    if (vp1902_out_ring_reserve(&g_out_ring, fr.frame_id, isp_ts, &out_h) != 0) {
        (void)vp1902_isp_release_frame(&g_isp, &fr);
        uart_puts("INFER_FAIL no writable output ring slot\r\n");
        return false;
    }

    Vp1902PreprocStats pre_st{};
    int pre_rc = 0;
    int rel_rc = 0;
    const uint32_t input_enc = g_runner.plan().input_encoding;

    if (g_preproc_mode == VP1902_PREPROC_NPU_SAURIA_GVU && g_runner.opgenReady() &&
        g_gvu_xor_ok && input_enc == VP1902_INPUT_ENC_INT8_M128) {
        /* Ultra-fast 100% NPU systolic HWC->NCHW + fused ^0x80 (32-B TDMA segments, zero BRAM DMA). */
        pre_rc = vp1902_npu_sauria_gvu_hwc_to_nchw_int8(
            &g_npu_dma_port, fr.rgb_addr, FX1_VP1902_NCHW_BASE,
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
            g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
            nullptr, ispPumpCb, nullptr, &pre_st);
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
        rel_rc = vp1902_isp_release_frame(&g_isp, &fr);
    } else if (g_preproc_mode == VP1902_PREPROC_NPU_SRAM_GVU && g_runner.opgenReady() &&
               g_gvu_xor_ok && input_enc == VP1902_INPUT_ENC_INT8_M128) {
        /* Zero-BRAM fused on-chip NPU pipeline: DDR -> SRAM_A -> SRAM_B -> VBANK0 -> GVU -> VBANK2 -> SRAM_A -> DDR. */
        pre_rc = vp1902_npu_sram_gvu_hwc_to_nchw_int8(
            &g_npu_dma_port, fr.rgb_addr, FX1_VP1902_NCHW_BASE,
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
            g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
            nullptr, ispPumpCb, nullptr, &pre_st);
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
        rel_rc = vp1902_isp_release_frame(&g_isp, &fr);
    } else if (g_preproc_mode == VP1902_PREPROC_NPU_DMA ||
               g_preproc_mode == VP1902_PREPROC_NPU_SRAM) {
        /* Phase 1: VP1902 NPU internal ReDMA Tensor Sequencer transposes
         * HWC RGB888 [640,640,3] (ISP CH2 slot) -> NCHW [1,3,640,640]. */
        pre_rc = (g_preproc_mode == VP1902_PREPROC_NPU_SRAM && g_runner.opgenReady())
            ? vp1902_npu_dma_sram_hwc_to_nchw(
                &g_npu_dma_port, fr.rgb_addr, FX1_VP1902_NCHW_BASE,
                FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                ispPumpCb, nullptr, &pre_st)
            : vp1902_npu_dma_hwc_to_nchw(
                &g_npu_dma_port, fr.rgb_addr, FX1_VP1902_NCHW_BASE,
                FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                ispPumpCb, nullptr, &pre_st);

        /* Immediately unlock CH2 slot (DONE W1C -> FREE W1S) as soon as NPU DMA finishes reading! */
        rel_rc = vp1902_isp_release_frame(&g_isp, &fr);

        /* Phase 2: apply uint8 -> int8 (zp=-128, ^0x80) in-place on NCHW buffer if required by model.
         * Uses hardware NPU GVU LUT_DIRECT when self-tested, falling back to CPU word-XOR otherwise. */
        if (pre_rc == 0 && rel_rc == 0 && input_enc == VP1902_INPUT_ENC_INT8_M128) {
            if (g_use_gvu_xor && g_gvu_xor_ok) {
                uint32_t gvu_cyc = 0u;
                pre_rc = vp1902_npu_gvu_xor_msb(
                    &g_npu_dma_port, FX1_VP1902_NCHW_BASE, FX1_VP1902_CH2_RGB_BYTES,
                    g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
                    nullptr, ispPumpCb, nullptr, &gvu_cyc);
                g_runner.resetLutCache();
                pre_st.xor_used_gvu = (pre_rc == 0);
                pre_st.xor_cycles = gvu_cyc;
            } else {
                const uint32_t t_xor0 = fx1_cycles();
                pre_rc = vp1902_nchw_xor_msb_inplace(
                    reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(FX1_VP1902_NCHW_BASE)),
                    FX1_VP1902_CH2_RGB_BYTES,
                    ispPumpCb,
                    nullptr);
                pre_st.xor_used_gvu = false;
                pre_st.xor_cycles = fx1_cycles() - t_xor0;
            }
        }
    } else {
        const uint32_t t_pre0 = fx1_cycles();
        pre_rc = vp1902_rgb888_to_nchw(
            reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(fr.rgb_addr)),
            reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(FX1_VP1902_NCHW_BASE)),
            FX1_ISP_CH2_RGB_WIDTH,
            FX1_ISP_CH2_RGB_HEIGHT,
            input_enc,
            ispPumpCb,
            nullptr);
        pre_st.mode_used = VP1902_PREPROC_CPU_PACKED32;
        pre_st.dma_cycles = fx1_cycles() - t_pre0;
        rel_rc = vp1902_isp_release_frame(&g_isp, &fr);
    }

    if (pre_rc != 0 || rel_rc != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        uart_puts("INFER_FAIL preprocess or release failed\r\n");
        return false;
    }

    /* Map NPU output tensors directly into the reserved NPU_WRITING ring slot (zero copy!). */
    const Vp1902WorkspacePlan &pl = g_runner.plan();
    uint32_t slot_out_bases[VP1902_PKG_MAX_OUTPUTS]{};
    for (uint32_t k = 0u; k < pl.num_outputs; ++k) {
        if (k == pl.reg_output_idx) slot_out_bases[k] = out_h.reg_bus_addr;
        else if (k == pl.cls_output_idx) slot_out_bases[k] = out_h.cls_bus_addr;
        else slot_out_bases[k] = out_h.slot_bus_addr + VP1902_OUT_SLOT_HEADER_BYTES;
    }

    Vp1902RunStats st{};
    const int npu_rc = g_runner.runToOutputs(FX1_VP1902_NCHW_BASE, slot_out_bases,
                                             ispPumpCb, nullptr, &st);
    if (npu_rc != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        uart_put_u32("INFER_FAIL step=", st.steps_run, " rc=-");
        uart_put_u32("", static_cast<uint32_t>(npu_rc < 0 ? -npu_rc : npu_rc), "\r\n");
        return false;
    }

    const uint32_t reg_fnv = st.output_fnv1a[pl.reg_output_idx];
    const uint32_t cls_fnv = st.output_fnv1a[pl.cls_output_idx];
    /* Publish NPU_WRITING -> READY with full fence iorw, iorw ordering! */
    if (vp1902_out_ring_publish(&g_out_ring, &out_h, reg_fnv, cls_fnv, 0u, 0u) != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        uart_puts("INFER_FAIL ring publish error\r\n");
        return false;
    }

    ++g_infer_count;
    g_last_frame = fr;
    g_last_stats = st;
    g_last_pre_stats = pre_st;
    g_last_published = out_h;
    g_last_infer_valid = true;

    const uint32_t kCycPerMs = FX1_VP1902_CLOCK_HZ / 1000u;
    const uint32_t dma_ms = pre_st.dma_cycles / kCycPerMs;
    const uint32_t xor_ms = pre_st.xor_cycles / kCycPerMs;
    const uint32_t npu_ms = st.total_cycles / kCycPerMs;
    const uint32_t fnv_ms = st.fnv_cycles / kCycPerMs;
    const uint32_t total_ms = dma_ms + xor_ms + npu_ms + fnv_ms;
    uart_put_u32("INFER_OK iter=", iter_idx, " seq=");
    uart_put_u32("", out_h.seq, " out_slot=");
    uart_put_u32("", out_h.slot_id, "@0x");
    uart_put_hex(out_h.slot_bus_addr);
    uart_put_u32(" drop_out=", g_out_ring.dropped_oldest_count, " frame_id=0x");
    uart_put_hex(fr.frame_id);
    uart_put_u32(" isp_slot=", fr.slot, " pre_mode=");
    uart_puts(preprocModeName(pre_st.mode_used));
    if (pre_st.mode_used == VP1902_PREPROC_NPU_DMA || pre_st.mode_used == VP1902_PREPROC_NPU_SRAM) {
        uart_puts(pre_st.xor_used_gvu ? "+gvu_xor" : "+cpu_xor");
    }
    uart_put_u32(" dma_ms=", dma_ms, " xor_ms=");
    uart_put_u32("", xor_ms, " npu_ms=");
    uart_put_u32("", npu_ms, " fnv_ms=");
    uart_put_u32("", fnv_ms, " total_ms=");
    uart_put_u32("", total_ms, "");
    if (pre_st.mode_used == VP1902_PREPROC_NPU_DMA ||
        pre_st.mode_used == VP1902_PREPROC_NPU_SRAM ||
        pre_st.mode_used == VP1902_PREPROC_NPU_SRAM_GVU ||
        pre_st.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU) {
        uart_puts(" dma_src=0x");
        uart_put_hex(pre_st.source_bus_addr);
        uart_puts(" dma_dst=0x");
        uart_put_hex(pre_st.destination_bus_addr);
        uart_put_u32(" dma_desc=", pre_st.descriptors_issued, " rd_logical=");
        uart_put_u32("", pre_st.source_bytes, " wr_logical=");
        uart_put_u32("", pre_st.destination_bytes, " segment=");
        uart_put_u32("", pre_st.segment_bytes, "B tdma_segments=");
        uart_put_u32("", pre_st.segment_count, " shape=640x640x3 poll_reads=");
        uart_put_u32("", pre_st.poll_reads, " axi_data_bits=128");
    }
    uart_puts(" reg_fnv=0x");
    uart_put_hex(reg_fnv);
    uart_puts(" cls_fnv=0x");
    uart_put_hex(cls_fnv);
    uart_puts("\r\n");
    if (g_step_log) printStepLog(iter_idx, out_h.seq, fr.frame_id, st, pre_st);
    return true;
}

/* Autonomous continuous FPGA loop: ISP streams frames -> NPU selects latest frame ID
 * (discarding intermediate frames during inference) -> writes output to 4-slot FIFO ring
 * [0xD2000000..0xD3FFFFFF] continuously. Send any UART byte ('q'/Ctrl-C) to pause into shell. */
void runContinuousLoop(void)
{
    uart_puts("STREAM_START while(1) ISP->LatestFrameID->NPU->4SlotRing[0xD2000000..0xD3FFFFFF] "
              "(press any key to pause into shell)\r\n");
    uint32_t iter = 1u;
    while (1) {
        uint8_t stop_b = 0u;
        if (fx1_vp1902_uart_getc(&stop_b) > 0) {
            break;
        }
        /* Service/drain any stale ISP CH2 slots before acquiring the newest frame. */
        ispPumpTrampoline();
        if (!runOneInference(iter++)) {
            /* Keep looping on transient frame timeout unless ISP/NPU faulted permanently. */
            if (!g_isp_ok || g_isp.fault || !g_npu_ok || !g_runner.plan().valid) {
                break;
            }
        }
    }
    uart_puts("STREAM_PAUSED (entering UART shell; type stream to resume or exit to return)\r\n");
}

void cmdUpload(const char *args)
{
    /* Format: upload <addr_hex> <len_hex> <crc32_hex> */
    char tok[3][16];
    unsigned ti = 0u;
    const char *p = args;
    while (*p && ti < 3u) {
        while (*p == ' ') ++p;
        if (!*p) break;
        unsigned len = 0u;
        while (*p && *p != ' ') {
            if (len < sizeof(tok[0]) - 1u) tok[ti][len++] = *p;
            ++p;
        }
        tok[ti][len] = '\0';
        ++ti;
    }
    uint32_t addr = 0u, length = 0u, expected_crc = 0u;
    if (ti != 3u || !parseU32Hex(tok[0], &addr) || !parseU32Hex(tok[1], &length) ||
        !parseU32Hex(tok[2], &expected_crc)) {
        uart_puts("UPLOAD_FAIL usage: upload <addr_hex> <len_hex> <crc32_hex>\r\n");
        return;
    }
    if (addr < g_regions.model_base || addr >= g_regions.model_base + g_regions.model_size ||
        length == 0u || length > (g_regions.model_base + g_regions.model_size - addr)) {
        uart_puts("UPLOAD_FAIL address/length out of PL DDR4 BLOB region\r\n");
        return;
    }

    uart_puts("READY\r\n");
    uint8_t *dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(addr));
    uint32_t got_crc = 0u;
    for (uint32_t off = 0u; off < length; off += kUploadChunk) {
        const uint32_t chunk = (length - off) < kUploadChunk ? (length - off) : kUploadChunk;
        if (uart_raw_read(dst + off, chunk, kRxTimeoutCycles) != 0) {
            uart_raw_putc('E');
            uart_puts("\r\nUPLOAD_FAIL rx timeout\r\n");
            return;
        }
        got_crc = fx1_vp1902_crc32_update(got_crc, dst + off, chunk);
        ispPumpTrampoline();
        uart_raw_putc('K');
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    if (got_crc != expected_crc) {
        uart_puts("\r\nUPLOAD_FAIL crc mismatch got=0x");
        uart_put_hex(got_crc);
        uart_puts(" exp=0x");
        uart_put_hex(expected_crc);
        uart_puts("\r\n");
        return;
    }
    uart_puts("\r\nUPLOAD_OK addr=0x");
    uart_put_hex(addr);
    uart_puts(" len=0x");
    uart_put_hex(length);
    uart_puts(" crc=0x");
    uart_put_hex(got_crc);
    uart_puts("\r\n");

    if (addr == FX1_VP1902_MODEL_DDR_BASE) {
        cmdVerify();
    }
}

void cmdDumpRgb(void)
{
    if (!g_rgb_archive_valid) {
        uart_puts("IMAGE FAIL no valid RGB archive; run snap first\r\n");
        return;
    }
    uart_puts("RGB 640 640 1920 1228800\r\n");
    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(
        static_cast<uintptr_t>(FX1_VP1902_RGB_ARCHIVE_BASE));
    uint32_t crc = 0u;
    for (uint32_t i = 0u; i < FX1_VP1902_CH2_RGB_BYTES; ++i) {
        uint8_t b = p[i];
        fx1_vp1902_uart_putc(static_cast<char>(b));
        crc = fx1_vp1902_crc32_update(crc, &b, 1u);
    }
    uart_puts("\r\nRGB CRC32 0x");
    uart_put_hex(crc);
    uart_puts("\r\n");
}

void cmdDumpOut(uint32_t idx)
{
    const Vp1902WorkspacePlan &pl = g_runner.plan();
    if (!g_last_infer_valid || !pl.valid || idx >= pl.num_outputs) {
        uart_puts("OUT FAIL no valid inference output\r\n");
        return;
    }
    const uint32_t bytes = pl.output_bytes[idx];
    const uint32_t addr = (idx == pl.reg_output_idx) ? g_last_published.reg_bus_addr
                        : (idx == pl.cls_output_idx) ? g_last_published.cls_bus_addr
                        : pl.output_bases[idx];
    uart_put_u32("TENSOR OUT", idx, " ");
    uart_put_u32("", bytes, "\r\n");
    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(
        static_cast<uintptr_t>(addr));
    uint32_t crc = 0u;
    for (uint32_t i = 0u; i < bytes; ++i) {
        uint8_t b = p[i];
        fx1_vp1902_uart_putc(static_cast<char>(b));
        crc = fx1_vp1902_crc32_update(crc, &b, 1u);
    }
    uart_puts("\r\nOUT CRC32 0x");
    uart_put_hex(crc);
    uart_puts("\r\n");
}

} // namespace

extern "C" int main(void)
{
    uart_puts("\r\n================================================\r\n");
    uart_puts("FX1 VP1902 UNIFIED ISP -> CH2 RGB888 -> NPU APP\r\n");
    uart_puts("PDI: m_fpt_fx1_camera_board_top.pdi (BRAM_200K)\r\n");
    uart_puts("================================================\r\n");

    g_runner.reset();
    vp1902_default_memory_regions(&g_regions);
    (void)vp1902_out_ring_init(&g_out_ring, g_regions.out_base,
                               VP1902_OUT_RING_SLOT_STRIDE, nullptr, nullptr, nullptr);
    g_npu_ok = g_runner.initNpu();
    vp1902_npu_dma_default_port(&g_npu_dma_port);
    g_bram_dma_ok = probeBramDmaSelfTest();
    g_bram_accel_on = g_bram_dma_ok;
    if (g_bram_accel_on) {
        g_runner.setBramBuffers(g_bram_prog_win, 4096u, g_bram_work_buf, sizeof(g_bram_work_buf));
    }
    g_tdma_shadow_ok = probeTdmaShadowSelfTest();
    if (g_tdma_shadow_ok) {
        g_runner.setTdmaShadowEnabled(true);
    }
    g_gvu_xor_ok = probeGvuXorSelfTest();
    g_use_gvu_xor = g_gvu_xor_ok;
    probeFastPreprocSelfTests();
    uart_put_u32("[NPU] boot_ok=", g_npu_ok ? 1u : 0u, " opgen=");
    uart_put_u32("", g_runner.opgenReady() ? 1u : 0u, " bitstream=");
    uart_put_u32("", g_runner.bitstreamId(), " dfc_words=");
    uart_put_u32("", g_runner.dfcWords(), " bram=");
    uart_put_u32("", g_bram_dma_ok ? 1u : 0u, " tdma_sh=");
    uart_put_u32("", g_tdma_shadow_ok ? 1u : 0u, " gvu_xor=");
    uart_put_u32("", g_gvu_xor_ok ? 1u : 0u, " fnv=");
    uart_put_u32("", g_runner.computeFnv() ? 1u : 0u, " preproc=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts("\r\n");

    Vp1902IspPort isp_port{};
    vp1902_isp_default_port(&isp_port);
    const int isp_rc = vp1902_isp_init(&g_isp, &isp_port);
    g_isp_ok = (isp_rc == 0);
    if (g_isp_ok) {
        fx1_vp1902_uart_service = ispPumpTrampoline;
        uart_puts("[ISP] CH2-only 640x640 RGB888 stream active @ 0x");
        uart_put_hex(FX1_VP1902_CH2_RGB_BASE);
        uart_puts(" stride=0x");
        uart_put_hex(FX1_VP1902_CH2_RGB_STRIDE);
        uart_puts("\r\n");
    } else {
        uart_put_u32("[ISP] init failed rc=-", static_cast<uint32_t>(-isp_rc), " fault=0x");
        uart_put_hex(g_isp.fault);
        uart_puts("\r\n");
    }

    if (g_runner.validateAndPlan(g_regions) == 0) {
        uart_puts("[MODEL] preloaded MDP2 (CDG1 whole-graph) package detected in PL DDR4\r\n");
    }
    printModelPlan();
    printHelp();

    /* Autonomous FPGA mode: if ISP, NPU, and preloaded model in PL DDR4 0xDC000000 are all ready,
     * immediately enter continuous while(1) ISP -> LatestFrameID -> NPU -> 4-slot FIFO ring loop! */
    if (g_isp_ok && g_npu_ok && g_runner.plan().valid) {
        runContinuousLoop();
    }

    char cmd[80];
    unsigned n = 0u;
    bool overflow = false;
    for (;;) {
        ispPumpTrampoline();
        uint8_t byte = 0u;
        if (fx1_vp1902_uart_getc(&byte) <= 0) {
            continue;
        }
        if (byte == '\r' || byte == '\n') {
            if (overflow) {
                uart_puts("Command too long\r\n");
            } else if (n > 0u) {
                cmd[n] = '\0';
                if (strcmp(cmd, "help") == 0) {
                    printHelp();
                } else if (strcmp(cmd, "probe") == 0) {
                    cmdProbe();
                } else if (strcmp(cmd, "status") == 0) {
                    cmdStatus();
                } else if (strcmp(cmd, "prof") == 0) {
                    cmdProf();
                } else if (strcmp(cmd, "ring") == 0) {
                    cmdRingStatus();
                } else if (strcmp(cmd, "claim") == 0) {
                    cmdClaim();
                } else if (strncmp(cmd, "release ", 8u) == 0) {
                    cmdRelease(cmd + 8);
                } else if (strcmp(cmd, "verify") == 0) {
                    cmdVerify();
                } else if (strcmp(cmd, "preproc npu_sauria_gvu") == 0) {
                    if (!g_runner.opgenReady() || !g_gvu_xor_ok) {
                        uart_puts("PREPROC_FAIL opgen or GVU unavailable\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
                        uart_puts("PREPROC_OK mode=npu_sauria_gvu (SAURIA 1x3 s=3 + GVU GEMM_FUSED ^0x80 + 32-B TDMA)\r\n");
                    }
                } else if (strcmp(cmd, "preproc npu_sram_gvu") == 0) {
                    if (!g_runner.opgenReady() || !g_gvu_xor_ok) {
                        uart_puts("PREPROC_FAIL opgen or GVU LUT_DIRECT unavailable\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SRAM_GVU;
                        uart_puts("PREPROC_OK mode=npu_sram_gvu (fused SRAM_A->SRAM_B->VBANK0->GVU->DDR)\r\n");
                    }
                } else if (strcmp(cmd, "preproc npu_dma") == 0) {
                    g_preproc_mode = VP1902_PREPROC_NPU_DMA;
                    uart_puts("PREPROC_OK mode=npu_dma (ReDMA Tensor Sequencer 0x08530080)\r\n");
                } else if (strcmp(cmd, "preproc npu_sram") == 0) {
                    if (!g_runner.opgenReady()) {
                        uart_puts("PREPROC_FAIL opgen not available\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SRAM;
                        uart_puts("PREPROC_OK mode=npu_sram (ReDMA burst SRAM_A->SRAM_B on-chip COPY)\r\n");
                    }
                } else if (strcmp(cmd, "preproc cpu") == 0) {
                    g_preproc_mode = VP1902_PREPROC_CPU_PACKED32;
                    uart_puts("PREPROC_OK mode=cpu_packed32 (32-bit word-load fused HWC->NCHW+XOR)\r\n");
                } else if (strcmp(cmd, "steplog on") == 0) {
                    g_step_log = true;
                    uart_puts("STEPLOG_OK enabled (ITER/STEP CSV per inference)\r\n");
                } else if (strcmp(cmd, "steplog off") == 0) {
                    g_step_log = false;
                    uart_puts("STEPLOG_OK disabled\r\n");
                } else if (strcmp(cmd, "bram on") == 0) {
                    if (!g_bram_dma_ok) {
                        uart_puts("BRAM_FAIL BRAM DMA self-test unavailable\r\n");
                    } else {
                        g_bram_accel_on = true;
                        g_runner.setBramBuffers(g_bram_prog_win, 4096u, g_bram_work_buf, sizeof(g_bram_work_buf));
                        uart_puts("BRAM_OK enabled (16 KiB CDP1 window + 80 KiB SRAM_C bias cache + BRAM upsample)\r\n");
                    }
                } else if (strcmp(cmd, "bram off") == 0) {
                    g_bram_accel_on = false;
                    g_runner.setBramBuffers(nullptr, 0u, nullptr, 0u);
                    uart_puts("BRAM_OK disabled (direct PL DDR4 prog/bias + NPU SRAM upsample)\r\n");
                } else if (strcmp(cmd, "xor gvu") == 0) {
                    if (!g_gvu_xor_ok) {
                        uart_puts("XOR_FAIL GVU LUT_DIRECT self-test unavailable\r\n");
                    } else {
                        g_use_gvu_xor = true;
                        uart_puts("XOR_OK mode=gvu (hardware GVU LUT_DIRECT opcode 10)\r\n");
                    }
                } else if (strcmp(cmd, "xor cpu") == 0) {
                    g_use_gvu_xor = false;
                    uart_puts("XOR_OK mode=cpu (32-bit word XOR)\r\n");
                } else if (strcmp(cmd, "fnv on") == 0) {
                    g_runner.setComputeFnv(true);
                    uart_puts("FNV_OK enabled\r\n");
                } else if (strcmp(cmd, "fnv off") == 0) {
                    g_runner.setComputeFnv(false);
                    uart_puts("FNV_OK disabled (zero output-hash CPU overhead)\r\n");
                } else if (strcmp(cmd, "test dma") == 0) {
                    cmdTestDma();
                } else if (strcmp(cmd, "snap") == 0) {
                    cmdSnap();
                } else if (strcmp(cmd, "dump rgb") == 0) {
                    cmdDumpRgb();
                } else if (strcmp(cmd, "dump out 0") == 0) {
                    cmdDumpOut(0u);
                } else if (strcmp(cmd, "dump out 1") == 0) {
                    cmdDumpOut(1u);
                } else if (strcmp(cmd, "infer") == 0) {
                    (void)runOneInference(1u);
                } else if (strncmp(cmd, "infer ", 6u) == 0) {
                    uint32_t count = 1u;
                    if (!parseU32Dec(cmd + 6, &count) || count == 0u) {
                        uart_puts("INFER_FAIL bad count\r\n");
                    } else {
                        for (uint32_t i = 1u; i <= count; ++i) {
                            if (!runOneInference(i)) break;
                        }
                    }
                } else if (strcmp(cmd, "stream") == 0 || strcmp(cmd, "run") == 0) {
                    runContinuousLoop();
                } else if (strncmp(cmd, "upload ", 7u) == 0) {
                    cmdUpload(cmd + 7);
                } else if (strncmp(cmd, "baud ", 5u) == 0) {
                    uint32_t div = 0u;
                    if (!parseU32Dec(cmd + 5, &div) || div < 5u || div > 1000u) {
                        uart_puts("BAUD_FAIL valid divisor 5..1000 (54=115200, 27=230400, 13=460800)\r\n");
                    } else {
                        uart_put_u32("BAUD_OK div=", div, "\r\n");
                        uart_set_divisor(div);
                    }
                } else if (strcmp(cmd, "exit") == 0) {
                    fx1_vp1902_uart_service = nullptr;
                    if (g_isp_ok) {
                        if (!vp1902_isp_stop(&g_isp)) {
                            uart_puts("STOP TIMEOUT; retry exit\r\n");
                            fx1_vp1902_uart_service = ispPumpTrampoline;
                            n = 0u;
                            overflow = false;
                            continue;
                        }
                        g_isp_ok = false;
                    }
                    uart_puts("APP STOPPED; returning to resident\r\n");
                    if (uart_get_divisor() != FX1_VP1902_UART_DIV_MONITOR) {
                        uart_set_divisor(FX1_VP1902_UART_DIV_MONITOR);
                    }
                    return 0;
                } else {
                    uart_puts("Unknown command; use help\r\n");
                }
            }
            n = 0u;
            overflow = false;
        } else if (byte == 8u || byte == 127u) {
            if (n > 0u) --n;
        } else if (n < sizeof(cmd) - 1u) {
            cmd[n++] = static_cast<char>(byte);
        } else {
            overflow = true;
        }
    }
}

#else /* Standalone probe profiles: ISRAM_48K and BRAM_200K */
#include "CpuDirectExecutor.h"
#include "fx1_isp/fx1_isp_csr.h"

extern "C" int main(void)
{
    uart_puts("[VP1902] bare-metal app boot\r\n");
#if defined(FX1_VP1902_PROFILE_ISRAM_48K)
    uart_puts("[VP1902] profile=ISRAM_48K PDI=NPU-only expected\r\n");
    CpuDirectExecutor npu;
    npu.boot();
    if (!npu.bootOk()) {
        uart_puts("[VP1902] NPU probe failed\r\n");
        fx1_vp1902_fail(1u);
        return 1;
    }
    uart_puts("[VP1902] NPU DFC/SAURIA/ReDMA probe passed\r\n");
    fx1_vp1902_pass();
#elif defined(FX1_VP1902_PROFILE_BRAM_200K)
    uart_puts("[VP1902] profile=BRAM_200K PDI=Camera ISP expected\r\n");
    const uint32_t isp_id = *(volatile const uint32_t *)(uintptr_t)(
        FX1_VP1902_ISP_BASE + FX1_ISP_COMMON_VER_ID_OFFSET);
    if (isp_id == 0u || isp_id == 0xFFFFFFFFu) {
        uart_puts("[VP1902] ISP CSR probe failed\r\n");
        return 1;
    }
    uart_puts("[VP1902] ISP CSR COMMON_VER_ID=0x");
    uart_put_hex(isp_id);
    uart_puts("\r\n");
#endif
    uart_puts("[VP1902] probe complete; return to resident monitor\r\n");
    return 0;
}
#endif
