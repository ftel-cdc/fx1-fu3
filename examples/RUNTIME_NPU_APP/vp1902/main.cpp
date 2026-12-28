#include "fx1_vp1902_memory_map.h"
#include "uart.h"

#if defined(FX1_VP1902_PROFILE_UNIFIED)
#include <stdint.h>
#include <string.h>
#include "Vp1902GraphRunner.h"
#include "Vp1902Isp3a.h"
#include "Vp1902IspBridge.h"
#include "Vp1902MipiCsi.h"
#include "Vp1902ModelPkg.h"
#include "Vp1902OutputRing.h"
#include "Vp1902Preprocess.h"
#include "Vp1902YoloPostproc.h"
#include "fx1_isp/fx1_isp_csr.h"

namespace {

/* Large ISP + Native 3A state lives in PL DDR4 .workspace (0xD1500000, 1 MiB) to keep BRAM DATA small. */
Vp1902IspBridge g_isp __attribute__((section(".workspace")));
Vp1902Isp3a g_isp_3a __attribute__((section(".workspace")));
fx1_isp_profile_t g_isp_boot_profile __attribute__((section(".workspace")));
/* Fast zero-wait-state DATA BRAM DMA buffers (0xC004xxxx; 32 KiB + 128 KiB = 160 KiB / 256 KiB).
 * Used strictly by CpuDirectExecutor (CDP1 window, 2x64 KiB SRAM_C bias cache, BRAM upsample)
 * and PostProc; HWC->NCHW preprocess is 100% NPU DMA (zero BRAM DMA). */
alignas(64) uint32_t g_bram_prog_win[8192];
alignas(64) uint8_t  g_bram_work_buf[131072];
Vp1902GraphRunner g_runner;
Vp1902MemoryRegions g_regions{};
Vp1902NpuDmaPort g_npu_dma_port{};
Vp1902YoloPostprocPort g_pp_port{};
Vp1902YoloPostprocConfig g_pp_cfg{};
Vp1902YoloCoordMode g_pp_coord_mode = VP1902_COORD_ISP_CROP_1920X1080;
uint32_t g_pp_conf_pct = 25u;
bool g_pp_npu_hybrid_ok = false;
bool g_pp_npu_n1_ddr_ok = false;
bool g_pp_cpu_bram_ok = false;
Vp1902OutputRing g_out_ring{};
Vp1902PreprocMode g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
bool g_isp_ok = false;
bool g_npu_ok = false;
bool g_bram_dma_ok = false;
bool g_bram_accel_on = false;
bool g_tdma_shadow_ok = false;
bool g_step_log = false; /* per-step timing CSV off by default (enable with `steplog on`) */
uint8_t g_stream_log_mode = 0u; /* 0=full (non-blocking TX), 1=compact, 2=off */
bool g_dfc_sauria_ok = false;
uint32_t g_dfc_flags = VP1902_SAURIA_VBANK2_FULL;
bool g_sauria_gvu_ok = false;
uint32_t g_sauria_flags = VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER;
bool g_sram_gvu_ok = false;
bool g_sram_ok = false;
bool g_gvu_xor_ok = false;
bool g_use_gvu_xor = false;
bool g_archive_infer_rgb = false;
bool g_rgb_archive_valid = false;
bool g_last_infer_valid = false;
uint32_t g_last_pump_cycles = 0u;
uint32_t g_rgb_archive_frame = 0u;
uint32_t g_infer_count = 0u;
Vp1902IspFrame g_last_frame{};
Vp1902RunStats g_last_stats{};
Vp1902PreprocStats g_last_pre_stats{};
Vp1902YoloPostprocStats g_last_pp_stats{};
Vp1902OutSlotHandle g_last_published{};
uint32_t g_last_reg_fnv = 0u;
uint32_t g_last_cls_fnv = 0u;

/* Safe scratch inside 64 MiB NPU_WORK (safely above STAGE 256 KiB + Q5 ROWSTK ~1.65 MiB -> 0xD81D2880
 * and above RAW_REG 0xD8400000 / RAW_CLS 0xD8490000 / PP_SCRATCH 0xD84A0000). */
constexpr uint32_t kGvuLutScratchAddr  = FX1_VP1902_NPU_WORK_BASE + 0x004C0000u; /* 8 KiB scratch (LUT+WEI+SBANK) */
constexpr uint32_t kGvuTestScratchAddr = FX1_VP1902_NPU_WORK_BASE + 0x004C2000u; /* 128 B */
constexpr uint32_t kDfcScratchAddr     = FX1_VP1902_NPU_WORK_BASE + 0x004D0000u; /* 64 KiB DFC scratch (LUT+WEI+SBANK+40KiB START_C) */
constexpr uint32_t kUpsTestScratchAddr = FX1_VP1902_NPU_WORK_BASE + 0x004E0000u; /* 16 KiB upsample A/B probe (src 3200 B + dst 12800 B) */
constexpr uint32_t kUploadChunk = 1024u;
constexpr uint32_t kRxTimeoutCycles = 5u * FX1_VP1902_CLOCK_HZ;
constexpr uint32_t kAcquireTimeoutCycles = 5u * FX1_VP1902_CLOCK_HZ; /* supports ISP down to 0.2 FPS */
constexpr uint32_t kPumpIntervalCycles = FX1_VP1902_CLOCK_HZ / 200u; /* 5 ms 1-CSR fast-path (~0.5 us idle, safe up to 200+ FPS) */

bool g_in_isp_pump = false;

void ispPumpTrampoline(void)
{
    uart_tx_drain();
    if (!g_isp_ok || g_in_isp_pump) return;
    g_in_isp_pump = true;
    vp1902_isp_pump(&g_isp);
    vp1902_isp_3a_drain(&g_isp_3a, &g_isp);
    g_last_pump_cycles = fx1_cycles();
    g_in_isp_pump = false;
}

void isp3aObsTrampoline(void *user, const neon_isp_session_observation_t *obs)
{
    (void)user;
    vp1902_isp_3a_on_observation(&g_isp_3a, &g_isp, obs);
}

uint32_t sensorMmioRead(void *u, uint32_t off)
{
    (void)u;
    return *(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_IIC_BASE + off);
}

void sensorMmioWrite(void *u, uint32_t off, uint32_t val)
{
    (void)u;
    *(volatile uint32_t *)(uintptr_t)(FX1_VP1902_IIC_BASE + off) = val;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

uint32_t sensorCyclesCb(void *u) { (void)u; return fx1_cycles(); }
uint32_t sensorFrameCb(void *u)
{
    (void)u;
    return *(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_ISP_BASE + FX1_ISP_TUNE_NEXT_FRAME_OFFSET);
}
void sensorServiceCb(void *u) { (void)u; ispPumpTrampoline(); }

void ispPumpCb(void *user)
{
    (void)user;
    uart_tx_drain();
    if (!g_isp_ok || g_in_isp_pump) return;
    const uint32_t now = fx1_cycles();
    if ((now - g_last_pump_cycles) >= kPumpIntervalCycles) {
        g_in_isp_pump = true;
        /* 1-CSR fast check + at most 1x BRAM-stack poll (NO 5x 3a_drain loop!) -> zero DDR3 storm. */
        vp1902_isp_pump_fast(&g_isp);
        /* Stamp AFTER pump completes so slow DDR3 contention can never self-trigger back-to-back. */
        g_last_pump_cycles = fx1_cycles();
        g_in_isp_pump = false;
    }
}

void uartServiceCb(void)
{
    ispPumpCb(nullptr);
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

void copyDdrFast(uint32_t dst_addr, uint32_t src_addr, uint32_t bytes)
{
    if (g_npu_ok && (bytes & 15u) == 0u) {
        g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30004u, 0u);
        uint32_t rem = bytes;
        uint32_t s = src_addr;
        uint32_t d = dst_addr;
        bool ok = true;
        while (rem > 0u) {
            const uint32_t chunk = (rem > 65536u) ? 65536u : rem;
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30010u, s);
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30020u, d);
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30030u, chunk);
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30000u, 0x3u);
            bool done = false;
            for (uint32_t k = 0u; k < 2000000u; ++k) {
                if ((g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x3000Cu) & 0x3u) == 0x3u) {
                    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3000Cu, 0x3u);
                    done = true;
                    break;
                }
            }
            if (!done) { ok = false; break; }
            s += chunk;
            d += chunk;
            rem -= chunk;
            ispPumpCb(nullptr);
        }
        if (ok) {
            __asm__ volatile("fence iorw, iorw" ::: "memory");
            return;
        }
    }
    copyWordsWithPump(dst_addr, src_addr, bytes);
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
    if (m == VP1902_PREPROC_NPU_DFC_SAURIA) return "npu_dfc_sauria";
    if (m == VP1902_PREPROC_NPU_SAURIA_GVU) return "npu_sauria_gvu";
    if (m == VP1902_PREPROC_NPU_SRAM_GVU) return "npu_sram_gvu";
    if (m == VP1902_PREPROC_NPU_SRAM) return "npu_sram";
    if (m == VP1902_PREPROC_NPU_DMA) return "npu_dma";
    return "cpu_packed32";
}

const char *dfcCModeName(uint32_t f)
{
    if (f & VP1902_DFC_FLAG_TILE512) return "t512_m4";
    if ((f & VP1902_DFC_FLAG_ONCHIP_CONST) && (f & VP1902_DFC_FLAG_MINI_C4)) return "oc_m4";
    if (f & VP1902_DFC_FLAG_ONCHIP_CONST) return "oc_m32";
    if (f & VP1902_DFC_FLAG_MINI_C4) return "mini4";
    if (f & VP1902_DFC_FLAG_MINI_C) return "mini";
    if (f & VP1902_DFC_FLAG_ONCHIP_C) return "onchip";
    return "ddr";
}

const char *coordModeName(Vp1902YoloCoordMode m)
{
    if (m == VP1902_COORD_ISP_CROP_1920X1080) return "isp";
    if (m == VP1902_COORD_DIRECT_1920X1080) return "1920";
    return "640";
}

void applyPostprocCoordMode(Vp1902YoloCoordMode mode)
{
    g_pp_coord_mode = mode;
    if (mode == VP1902_COORD_ISP_CROP_1920X1080) {
        if (g_isp_ok) {
            const uint32_t c_ctrl = *(volatile const uint32_t *)(uintptr_t)(
                FX1_VP1902_ISP_BASE + FX1_ISP_CH2_CROP_CTRL_OFFSET);
            const uint32_t c_orig = *(volatile const uint32_t *)(uintptr_t)(
                FX1_VP1902_ISP_BASE + FX1_ISP_CH2_CROP_ORIGIN_OFFSET);
            const uint32_t c_size = *(volatile const uint32_t *)(uintptr_t)(
                FX1_VP1902_ISP_BASE + FX1_ISP_CH2_CROP_SIZE_OFFSET);
            const bool crop_en = (c_ctrl & 1u) != 0u;
            const uint32_t cx = c_orig & 0xFFFFu;
            const uint32_t cy = (c_orig >> 16) & 0xFFFFu;
            const uint32_t cw = c_size & 0xFFFFu;
            const uint32_t ch = (c_size >> 16) & 0xFFFFu;
            vp1902_yolo_postproc_set_coord_from_isp(&g_pp_cfg, 1920u, 1080u, crop_en, cx, cy, cw, ch);
        } else {
            vp1902_yolo_postproc_set_coord_from_isp(&g_pp_cfg, 1920u, 1080u, true, 420u, 0u, 1080u, 1080u);
        }
    } else if (mode == VP1902_COORD_DIRECT_1920X1080) {
        vp1902_yolo_postproc_set_coord_from_isp(&g_pp_cfg, 1920u, 1080u, false, 0u, 0u, 1920u, 1080u);
    } else {
        vp1902_yolo_postproc_set_coord_from_isp(&g_pp_cfg, 640u, 640u, false, 0u, 0u, 640u, 640u);
    }
}

/* Prints non-negative IEEE-754 binary32 bits with 3 fractional digits using pure integer math (0 FPU). */
void uartPutF32Fixed3(uint32_t bits)
{
    if ((bits << 1) == 0u) {
        uart_puts("0.000");
        return;
    }
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127;
    const uint64_t mant24 = static_cast<uint64_t>((bits & 0x007FFFFFu) | 0x00800000u);
    uint64_t scaled = mant24 * 1000u;
    uint32_t millis = 0u;
    if (exp >= 23) {
        const uint32_t sh = static_cast<uint32_t>(exp - 23);
        millis = (sh < 20u) ? static_cast<uint32_t>(scaled << sh) : 999999999u;
    } else {
        const uint32_t rsh = static_cast<uint32_t>(23 - exp);
        if (rsh < 40u) {
            millis = static_cast<uint32_t>((scaled + (1ULL << (rsh - 1u))) >> rsh);
        }
    }
    const uint32_t ip = millis / 1000u;
    const uint32_t fp = millis % 1000u;
    uart_put_u32("", ip, ".");
    if (fp < 100u) uart_puts("0");
    if (fp < 10u) uart_puts("0");
    uart_put_u32("", fp, "");
}

void printHelp(void)
{
    uart_puts("VP1902 ISP+NPU READY: help|probe|status|diag ddr|iq|csi <status|recover|tpg on|tpg off|exp s p>|"
              "prof|ring|claim [fid]|release <e s q>|verify|upload <a l c>|baud <d>|"
              "preproc <npu_dfc_sauria|npu_sauria_gvu|npu_sram_gvu|npu_sram|npu_dma|cpu>|"
              "dfc_c <ddr|mini|mini4|oc_m32|oc_m4|onchip>|upsample <stream|bram|sram|split>|"
              "postproc <npu_hybrid|npu_n1_ddr|cpu_bram|cpu_only>|postcoord <isp|1920|640>|"
              "postconf <1..99>|archive <on|off>|drawbbox|bram <on|off>|xor <gvu|cpu>|"
              "fnv <on|off>|steplog <on|off>|test dma|test postproc|snap|infer [N]|stream|"
              "dump rgb|dump bbox [s]|dump out <0|1>| exit\r\n");
}

int diagDma1d(uint32_t src, uint32_t dst, uint32_t bytes, uint32_t *out_isr)
{
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3000Cu, 0x3u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30010u, src);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30020u, dst);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30030u, bytes);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30000u, 0x3u);
    for (uint32_t p = 0u; p < 500000u; ++p) {
        const uint32_t isr = g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x3000Cu);
        if ((isr & 0x3u) == 0x3u) {
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3000Cu, 0x3u);
            if (out_isr) *out_isr = isr;
            return 0;
        }
    }
    if (out_isr) *out_isr = g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x3000Cu);
    return -1;
}

int diagTdmaCopy(uint32_t src, uint32_t dst, uint32_t bytes)
{
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30080u, 0x2u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30084u, 0u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30088u, src);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3008Cu, dst);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30090u, 0x00010001u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30094u, 1u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30098u, 0u);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x3009Cu, bytes);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x300A0u, bytes);
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x300A4u, bytes);
    for (uint32_t off = 0x300A8u; off <= 0x300C0u; off += 4u) {
        g_npu_dma_port.npu_write32(g_npu_dma_port.user, off, 0u);
    }
    g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30080u, 0x1u);
    for (uint32_t p = 0u; p < 500000u; ++p) {
        if ((g_npu_dma_port.npu_read32(g_npu_dma_port.user, 0x30080u) & 0x4u) == 0x4u) {
            g_npu_dma_port.npu_write32(g_npu_dma_port.user, 0x30080u, 0x2u);
            return 0;
        }
    }
    return -1;
}

void uartDrainShort(void)
{
    const uint32_t t0 = fx1_cycles();
    while ((fx1_cycles() - t0) < 300000u) {} /* 3 ms so 16-B UART FIFO finishes shifting out */
}

void cmdDiagDdr(void)
{
    /* 1. Non-destructive CPU R/W + 64/128/256 MiB aliasing sweep across 0xD1A00000..0xDF000000. */
    static constexpr uint32_t kAddrs[6] = {
        0xD1A00000u, 0xD2000000u, 0xD4000000u, 0xD84D0000u, 0xDC000000u, 0xDF000000u
    };
    uint32_t saved[6];
    uint32_t pass_mask = 0u;
    for (uint32_t i = 0u; i < 6u; ++i) {
        saved[i] = *reinterpret_cast<volatile const uint32_t *>(static_cast<uintptr_t>(kAddrs[i]));
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        *reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(kAddrs[i])) =
            0xA55A0000u ^ (kAddrs[i] >> 12);
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    for (uint32_t i = 0u; i < 6u; ++i) {
        const uint32_t exp = 0xA55A0000u ^ (kAddrs[i] >> 12);
        const uint32_t got = *reinterpret_cast<volatile const uint32_t *>(static_cast<uintptr_t>(kAddrs[i]));
        if (got == exp) pass_mask |= (1u << i);
    }
    for (uint32_t i = 0u; i < 6u; ++i) {
        *reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(kAddrs[i])) = saved[i];
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    uart_puts(pass_mask == 0x3Fu ? "[DDR_DIAG] 0:cpu256m=PASS mask=0x" : "[DDR_DIAG] 0:cpu256m=FAIL mask=0x");
    uart_put_hex(pass_mask);
    uart_puts("\r\n");
    uartDrainShort();

    if (!g_npu_ok) return;
    /* 2. Step-by-step NPU ReDMA isolation (SRAM-only -> DDR read -> DDR write -> TDMA DDR -> BRAM). */
    volatile uint8_t *ddr = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(kGvuTestScratchAddr));
    for (uint32_t k = 0u; k < 64u; ++k) {
        ddr[k] = static_cast<uint8_t>(0x30u + k);
        ddr[64u + k] = 0xAAu;
        ddr[128u + k] = 0x55u;
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    uint32_t isr = 0u;
    uart_puts("[DDR_DIAG] 1:sramA->sramB ...");
    uartDrainShort();
    int r1 = diagDma1d(0x00000000u, 0x00040000u, 64u, &isr);
    uart_put_u32(" rc=", static_cast<uint32_t>(r1 == 0 ? 0u : 1u), "\r\n");

    uart_puts("[DDR_DIAG] 2:ddr->sramA ...");
    uartDrainShort();
    int r2 = diagDma1d(kGvuTestScratchAddr, 0x00000000u, 64u, &isr);
    uart_put_u32(" rc=", static_cast<uint32_t>(r2 == 0 ? 0u : 1u), "\r\n");

    uart_puts("[DDR_DIAG] 3:sramA->ddr ...");
    uartDrainShort();
    int r3 = diagDma1d(0x00000000u, kGvuTestScratchAddr + 64u, 64u, &isr);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    if (r3 == 0) {
        for (uint32_t k = 0u; k < 64u; ++k) {
            if (ddr[64u + k] != static_cast<uint8_t>(0x30u + k)) { r3 = -2; break; }
        }
    }
    uart_put_u32(" rc=", static_cast<uint32_t>(r3 == 0 ? 0u : (r3 == -2 ? 2u : 1u)), "\r\n");

    uart_puts("[DDR_DIAG] 4:tdma_ddr->ddr ...");
    uartDrainShort();
    int r4 = g_runner.opgenReady() ? diagTdmaCopy(kGvuTestScratchAddr, kGvuTestScratchAddr + 128u, 64u) : -3;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    if (r4 == 0) {
        for (uint32_t k = 0u; k < 64u; ++k) {
            if (ddr[128u + k] != static_cast<uint8_t>(0x30u + k)) { r4 = -2; break; }
        }
    }
    uart_put_u32(" rc=", static_cast<uint32_t>(r4 == 0 ? 0u : (r4 == -2 ? 2u : 1u)), "\r\n");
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
    g_dfc_sauria_ok = false;
    g_dfc_flags = VP1902_SAURIA_VBANK2_FULL;
    g_sauria_gvu_ok = false;
    g_sram_gvu_ok = false;
    g_sram_ok = false;
    vp1902_npu_dfc_invalidate_cache();
    if (!g_npu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_DMA;
        uart_puts("[PREPROC] NPU probe unavailable; selected=npu_dma\r\n");
        return;
    }

    /* Use 320x40 (= 12,800 px = 4 full production 3,200-px tiles = 38,400 B) under LIVE ISP CH2
     * PL DDR4 traffic so boot self-test validates exact production c_in=10, w_sub=320 SAURIA geometry,
     * VBANK2 ping-pong swap, direct VBANK2->PL DDR4, and DFC 1-shot n_spatial=4>2 (defeating
     * errata_dfc_send_c_spill via preload_en=0!) across 3 back-to-back passes = 115,200 B! */
    constexpr uint32_t kW = 320u, kH = 40u, kBytes = kW * kH * 3u;
    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    constexpr uint32_t kSrcAddr  = FX1_VP1902_NCHW_BASE + 0x00200000u;
    constexpr uint32_t kDstAddr  = FX1_VP1902_NCHW_BASE + 0x00220000u;
    constexpr uint32_t kGoldAddr = FX1_VP1902_NCHW_BASE + 0x00240000u;
    uint8_t *src = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kSrcAddr));
    uint8_t *dst = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kDstAddr));
    uint8_t *gold = reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(kGoldAddr));

    /* Non-repeating LCG pattern across all 38,400 B so any 16-B Errata-1 duplication fails immediately. */
    uint32_t lcg = 0x13579BDFu;
    for (uint32_t i = 0u; i < kBytes; ++i) {
        lcg = lcg * 1664525u + 1013904223u;
        src[i] = static_cast<uint8_t>((lcg >> 24) ^ (i & 0xFFu));
    }
    (void)vp1902_rgb888_to_nchw(src, gold, kW, kH, VP1902_INPUT_ENC_INT8_M128, nullptr, nullptr);
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    Vp1902NpuDmaPort probe_port = g_npu_dma_port;
    probe_port.poll_limit = 2000000u;

    /* 0. Ultra-fast systolic SAURIA v5 (CpuDirect anchor):
     *    First test DIRECT VBANK2->PL DDR4 (3 passes under live ISP CH2 traffic), then fall back
     *    to on-chip VBANK2->SRAM_B burst ladder. Record warm pass-3 cycles for fair DFC comparison. */
    g_sauria_flags = 0u;
    uint32_t probed_seg = 0u;
    uint32_t v5_4t_cyc = 0xFFFFFFFFu;
    if (g_runner.opgenReady() && g_gvu_xor_ok) {
        constexpr uint32_t kBase = VP1902_SAURIA_FLAG_NO_PRELOAD | VP1902_SAURIA_FLAG_AGU_SCATTER;
        constexpr uint32_t kPP   = kBase | VP1902_SAURIA_FLAG_PINGPONG;
        constexpr uint32_t kDir  = kPP | VP1902_SAURIA_FLAG_VBANK2_DIRECT;
        static constexpr uint32_t kFlagCandidates[19] = {
            kDir  | VP1902_SAURIA_VBANK2_FULL,
            kDir  | VP1902_SAURIA_VBANK2_1600B,
            kDir  | VP1902_SAURIA_VBANK2_640B,
            kDir  | VP1902_SAURIA_VBANK2_320B,
            kDir  | VP1902_SAURIA_VBANK2_128B,
            kDir  | VP1902_SAURIA_VBANK2_64B,
            kPP   | VP1902_SAURIA_VBANK2_FULL,
            kPP   | VP1902_SAURIA_VBANK2_1600B,
            kPP   | VP1902_SAURIA_VBANK2_640B,
            kPP   | VP1902_SAURIA_VBANK2_320B,
            kPP   | VP1902_SAURIA_VBANK2_128B,
            kPP   | VP1902_SAURIA_VBANK2_64B,
            kBase | VP1902_SAURIA_VBANK2_FULL,
            kBase | VP1902_SAURIA_VBANK2_1600B,
            kBase | VP1902_SAURIA_VBANK2_640B,
            kBase | VP1902_SAURIA_VBANK2_320B,
            kBase | VP1902_SAURIA_VBANK2_64B,
            VP1902_SAURIA_FLAG_NO_PRELOAD,
            0u
        };
        for (uint32_t fi = 0u; fi < 19u; ++fi) {
            const uint32_t cand = kFlagCandidates[fi];
            const uint32_t reps = (cand & VP1902_SAURIA_FLAG_VBANK2_DIRECT) ? 3u : 1u;
            bool ok = true;
            uint32_t seg_got = 0u;
            uint32_t last_cyc = 0xFFFFFFFFu;
            for (uint32_t rep = 0u; rep < reps && ok; ++rep) {
                ispPumpTrampoline();
                memset(dst, 0x5Au, kBytes);
                __asm__ volatile("fence iorw, iorw" ::: "memory");
                Vp1902PreprocStats st{};
                if (vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                                              kGvuLutScratchAddr, nullptr, cand,
                                                              nullptr, nullptr, &st) != 0) {
                    ok = false;
                    break;
                }
                seg_got = st.segment_bytes;
                last_cyc = st.dma_cycles;
                for (uint32_t i = 0u; i < kBytes; ++i) {
                    if (dst[i] != gold[i]) { ok = false; break; }
                }
            }
            if (ok) {
                g_sauria_gvu_ok = true;
                g_sauria_flags = cand;
                probed_seg = seg_got;
                v5_4t_cyc = last_cyc;
                break;
            }
        }
    }

    /* 0b. 1-shot autonomous 113-word DFC GEMM_FUSED probe (zero per-tile CVA6 MMIO!):
     *     Tests spec-baseline full_ddr -> mini_c (128 B C-DMA) -> onchip_c (SRAM_A tail),
     *     each for 3 back-to-back passes on 4 tiles (> 2, proves preload_en=0 immunity to
     *     errata_dfc_send_c_spill!), and auto-selects DFC only if bit-exact AND faster than v5. */
    uint32_t dfc_probed_seg = 0u;
    uint32_t dfc_4t_cyc = 0xFFFFFFFFu;
    uint32_t dfc_best_est128 = 0xFFFFFFFFu;
    auto runDfcProbe = [&](uint32_t pw, uint32_t ph, uint32_t cand,
                           uint32_t *out_seg, uint32_t *out_cyc, uint32_t *out_wait) -> bool {
        const uint32_t pbytes = pw * ph * 3u;
        uint32_t seg_got = 0u;
        uint32_t last_cyc = 0xFFFFFFFFu;
        uint32_t last_wait = 0xFFFFFFFFu;
        for (uint32_t rep = 0u; rep < 3u; ++rep) {
            ispPumpTrampoline();
            memset(dst, 0x5Au, pbytes);
            __asm__ volatile("fence iorw, iorw" ::: "memory");
            Vp1902PreprocStats st{};
            if (vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&probe_port, kSrcAddr, kDstAddr, pw, ph, pw * 3u,
                                                       kDfcScratchAddr, nullptr, cand,
                                                       nullptr, nullptr, &st) != 0) {
                return false;
            }
            seg_got = st.segment_bytes;
            last_cyc = st.dma_cycles;
            last_wait = st.compute_wait_cycles;
            for (uint32_t i = 0u; i < pbytes; ++i) {
                if (dst[i] != gold[i]) return false;
            }
        }
        if (out_seg) *out_seg = seg_got;
        if (out_cyc) *out_cyc = last_cyc;
        if (out_wait) *out_wait = last_wait;
        return true;
    };

    if (g_runner.dfcWords() >= 113u && g_runner.opgenReady() && g_gvu_xor_ok) {
        uart_puts("[PREPROC] probing DFC 1-shot (4 tiles)...\r\n");
        static constexpr uint32_t kSegTiers[5] = {
            VP1902_SAURIA_VBANK2_FULL,
            VP1902_SAURIA_VBANK2_1600B,
            VP1902_SAURIA_VBANK2_640B,
            VP1902_SAURIA_VBANK2_320B,
            VP1902_SAURIA_VBANK2_64B
        };
        uint32_t best_seg_tier = 0u;
        uint32_t ddr_cyc = 0xFFFFFFFFu;
        for (uint32_t si = 0u; si < 5u; ++si) {
            uint32_t seg_got = 0u;
            uint32_t cyc_got = 0xFFFFFFFFu;
            uint32_t wait_got = 0xFFFFFFFFu;
            if (runDfcProbe(kW, kH, kSegTiers[si], &seg_got, &cyc_got, &wait_got)) {
                g_dfc_sauria_ok = true;
                best_seg_tier = kSegTiers[si];
                g_dfc_flags = best_seg_tier;
                dfc_probed_seg = seg_got;
                ddr_cyc = cyc_got;
                dfc_4t_cyc = cyc_got;
                dfc_best_est128 = (cyc_got - wait_got) + 32u * wait_got;
                break;
            }
        }
        if (g_dfc_sauria_ok) {
            uart_put_u32("[PREPROC] DFC ddr PASS seg=", dfc_probed_seg, "B 4t_us=");
            uart_put_u32("", ddr_cyc / kCycPerUs, "; probing mini/mini4/oc...\r\n");
            struct DfcOpt { const char *name; uint32_t flag; };
            static constexpr DfcOpt kOpts[3] = {
                {"mini",   VP1902_DFC_FLAG_MINI_C},
                {"mini4",  VP1902_DFC_FLAG_MINI_C4},
                {"oc_m4",  VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C4}
            };
            bool oc_m4_ok = false;
            for (uint32_t oi = 0u; oi < 3u; ++oi) {
                uint32_t c_cyc = 0xFFFFFFFFu;
                uint32_t c_wait = 0xFFFFFFFFu;
                const uint32_t cand = best_seg_tier | kOpts[oi].flag;
                if (runDfcProbe(kW, kH, cand, nullptr, &c_cyc, &c_wait)) {
                    const uint32_t est128 = (c_cyc - c_wait) + 32u * c_wait;
                    uart_puts("[PREPROC] DFC ");
                    uart_puts(kOpts[oi].name);
                    uart_put_u32(" PASS 4t_us=", c_cyc / kCycPerUs, " wait_us=");
                    uart_put_u32("", c_wait / kCycPerUs, " est128_us=");
                    uart_put_u32("", est128 / kCycPerUs, "\r\n");
                    if (oi == 2u) oc_m4_ok = true;
                    if (est128 < dfc_best_est128) {
                        dfc_best_est128 = est128;
                        dfc_4t_cyc = c_cyc;
                        g_dfc_flags = cand;
                    }
                }
            }
            if (!oc_m4_ok) {
                uint32_t c_cyc = 0xFFFFFFFFu;
                uint32_t c_wait = 0xFFFFFFFFu;
                const uint32_t cand = best_seg_tier | VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C;
                if (runDfcProbe(kW, kH, cand, nullptr, &c_cyc, &c_wait)) {
                    const uint32_t est128 = (c_cyc - c_wait) + 32u * c_wait;
                    uart_put_u32("[PREPROC] DFC oc_m32 PASS 4t_us=", c_cyc / kCycPerUs, " wait_us=");
                    uart_put_u32("", c_wait / kCycPerUs, " est128_us=");
                    uart_put_u32("", est128 / kCycPerUs, "\r\n");
                    if (est128 < dfc_best_est128) {
                        dfc_best_est128 = est128;
                        dfc_4t_cyc = c_cyc;
                        g_dfc_flags = cand;
                    }
                }
            }
        }
    }

    /* 1. Fused 100% NPU-DMA+GVU path: DDR->SRAM_A->(3D COPY)->SRAM_B->VBANK0->GVU->SRAM_A->(3D COPY)->DDR. */
    if (g_runner.opgenReady() && g_gvu_xor_ok) {
        memset(dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        Vp1902PreprocStats st{};
        if (vp1902_npu_sram_gvu_hwc_to_nchw_int8(&probe_port, kSrcAddr, kDstAddr, kW, kH, kW * 3u,
                                                 kGvuLutScratchAddr, nullptr, ispPumpCb, nullptr, &st) == 0) {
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
                                            ispPumpCb, nullptr, &st) == 0) {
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
                                       ispPumpCb, nullptr, &st) == 0) {
            bool ok = true;
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (static_cast<uint8_t>(dst[i] ^ 0x80u) != gold[i]) { ok = false; break; }
            }
            npu_dma_ok = ok;
        }
    }

    /* 3b. Q7 512-beat DFC tile probe (c_in=10, w_sub=512 -> 80 tiles vs 128 for 640x640, -37.5% DDR3 overhead).
     *     Runs after 320x40 probes so src/gold can safely expand to 512x40 (61,440 B <= 128 KiB probe window). */
    if (g_dfc_sauria_ok && g_runner.gvuReadCap() >= 5120u) {
        constexpr uint32_t kW512 = 512u, kH512 = 40u, kBytes512 = kW512 * kH512 * 3u;
        for (uint32_t i = kBytes; i < kBytes512; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            src[i] = static_cast<uint8_t>((lcg >> 24) ^ (i & 0xFFu));
        }
        (void)vp1902_rgb888_to_nchw(src, gold, kW512, kH512, VP1902_INPUT_ENC_INT8_M128, ispPumpCb, nullptr);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        uint32_t seg512 = 0u, c512 = 0xFFFFFFFFu, w512 = 0xFFFFFFFFu;
        const uint32_t cand512 = VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_TILE512 | VP1902_DFC_FLAG_MINI_C4;
        if (runDfcProbe(kW512, kH512, cand512, &seg512, &c512, &w512)) {
            const uint32_t est80 = (c512 - w512) + 20u * w512;
            uart_put_u32("[PREPROC] DFC t512_m4 PASS 4t_us=", c512 / kCycPerUs, " wait_us=");
            uart_put_u32("", w512 / kCycPerUs, " est80_us=");
            uart_put_u32("", est80 / kCycPerUs, "\r\n");
            if (est80 < dfc_best_est128) {
                dfc_best_est128 = est80;
                dfc_4t_cyc = c512;
                dfc_probed_seg = seg512;
                g_dfc_flags = cand512;
            }
        }
    }

    if (g_dfc_sauria_ok && (!g_sauria_gvu_ok || dfc_4t_cyc < v5_4t_cyc)) {
        g_preproc_mode = VP1902_PREPROC_NPU_DFC_SAURIA;
    } else if (g_sauria_gvu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
    } else if (g_sram_gvu_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SRAM_GVU;
    } else if (g_sram_ok) {
        g_preproc_mode = VP1902_PREPROC_NPU_SRAM;
    } else {
        g_preproc_mode = VP1902_PREPROC_NPU_DMA;
    }

    vp1902_npu_dfc_invalidate_cache();
    g_runner.resetLutCache();
    g_runner.resetHwShadow();
    uart_put_u32("[PREPROC] dfc_sauria=", g_dfc_sauria_ok ? 1u : 0u, "(flags=0x");
    uart_put_hex(g_dfc_flags);
    uart_put_u32(",seg=", dfc_probed_seg, "B,c=");
    uart_puts(dfcCModeName(g_dfc_flags));
    uart_put_u32(",4t_us=", g_dfc_sauria_ok ? (dfc_4t_cyc / kCycPerUs) : 0u, ") sauria_gvu=");
    uart_put_u32("", g_sauria_gvu_ok ? 1u : 0u, "(flags=0x");
    uart_put_hex(g_sauria_flags);
    uart_put_u32(",seg=", probed_seg, "B,dir=");
    uart_put_u32("", (g_sauria_flags & VP1902_SAURIA_FLAG_VBANK2_DIRECT) ? 1u : 0u, ",4t_us=");
    uart_put_u32("", g_sauria_gvu_ok ? (v5_4t_cyc / kCycPerUs) : 0u, ") sram_gvu=");
    uart_put_u32("", g_sram_gvu_ok ? 1u : 0u, " sram=");
    uart_put_u32("", g_sram_ok ? 1u : 0u, " npu_dma=");
    uart_put_u32("", npu_dma_ok ? 1u : 0u, " selected=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts("\r\n");
}

/* Populates deterministic multi-scale (stride 8, 16, 32), 2-class (HEAD & PERSON) synthetic
 * cls [1,2,8400] and active-anchor reg [1,64,8400] tensors for bit-exact NPU vs CPU self-tests
 * and microsecond post-processing benchmarks. */
void fillSyntheticYoloScene(uint32_t cls_addr, uint32_t reg_addr, uint32_t target_k)
{
    volatile uint32_t *cls_w = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(cls_addr));
    constexpr uint32_t kFillNeg128 = 0x80808080u;
    for (uint32_t w = 0u; w < (VP1902_YOLO_CLS_BYTES >> 2); ++w) {
        cls_w[w] = kFillNeg128;
    }
    if (target_k == 0u) {
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        return;
    }

    /* Anchor clusters across all 3 FPN heads (stride 8: r<80, stride 16: 80..99, stride 32: 100..104)
     * with 4 overlapping anchors per cluster so C3 NMS exercises real suppression + tie-breaks. */
    static constexpr uint16_t kClusterSeeds[16] = {
        412u, 1137u, 2260u, 3385u, 4512u, 5638u,
        6412u, 6785u, 7124u, 7560u, 7892u,
        8012u, 8115u, 8218u, 8305u, 8374u
    };
    volatile uint8_t *cls_b = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(cls_addr));
    volatile uint8_t *reg_b = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(reg_addr));

    uint32_t placed = 0u;
    for (uint32_t pass = 0u; placed < target_k && pass < 16u; ++pass) {
        for (uint32_t ci = 0u; ci < 16u && placed < target_k; ++ci) {
            const uint32_t base_a = static_cast<uint32_t>(kClusterSeeds[ci]) + pass * 17u;
            const uint32_t a = (base_a < VP1902_YOLO_ANCHORS) ? base_a : (base_a % VP1902_YOLO_ANCHORS);
            const uint32_t k_cls = (ci + pass) & 1u;
            const int8_t q_hi = static_cast<int8_t>(116 + ((ci * 3u + pass * 5u) % 12u)); /* 116..127 */
            const int8_t q_lo = static_cast<int8_t>(q_hi - 3);
            cls_b[0u * VP1902_YOLO_ANCHORS + a] = static_cast<uint8_t>(k_cls == 0u ? q_hi : q_lo);
            cls_b[1u * VP1902_YOLO_ANCHORS + a] = static_cast<uint8_t>(k_cls == 1u ? q_hi : q_lo);

            /* Peak DFL bins around 2..7 on all 4 sides so decoded boxes are well-formed and finite. */
            for (uint32_t side = 0u; side < 4u; ++side) {
                const uint32_t peak = 2u + ((ci + side + pass) % 6u);
                for (uint32_t bin = 0u; bin < 16u; ++bin) {
                    const uint32_t dist = (bin > peak) ? (bin - peak) : (peak - bin);
                    const int32_t v = 64 - static_cast<int32_t>(dist) * 14;
                    const int8_t qv = static_cast<int8_t>(v < -120 ? -120 : v);
                    reg_b[(side * 16u + bin) * VP1902_YOLO_ANCHORS + a] = static_cast<uint8_t>(qv);
                }
            }
            ++placed;
        }
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

const char *upsampleModeName(CpuDirectExecutor::UpsampleMode m)
{
    switch (m) {
    case CpuDirectExecutor::UPSAMPLE_STREAM: return "stream";
    case CpuDirectExecutor::UPSAMPLE_BRAM:   return "bram";
    case CpuDirectExecutor::UPSAMPLE_SRAM:   return "sram";
    default:                                 return "split";
    }
}

void probeUpsampleFastest(void)
{
    if (!g_npu_ok || !g_runner.opgenReady()) return;
    constexpr uint32_t kC = 4u, kH = 20u, kW = 40u, kS = 2u;
    constexpr uint32_t kIn = kC * kH * kW;
    constexpr uint32_t kOut = kC * (kH * kS) * (kW * kS);
    constexpr uint32_t kSrc = kUpsTestScratchAddr;
    constexpr uint32_t kDst = kUpsTestScratchAddr + 0x1000u;
    volatile uint8_t *src = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(kSrc));
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(kDst));
    for (uint32_t i = 0u; i < kIn; ++i) {
        src[i] = static_cast<uint8_t>((i * 41u + 17u) & 0xFFu);
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");

    static constexpr CpuDirectExecutor::UpsampleMode kModes[4] = {
        CpuDirectExecutor::UPSAMPLE_STREAM,
        CpuDirectExecutor::UPSAMPLE_BRAM,
        CpuDirectExecutor::UPSAMPLE_SRAM,
        CpuDirectExecutor::UPSAMPLE_SPLIT,
    };
    CpuDirectExecutor::UpsampleMode best = CpuDirectExecutor::UPSAMPLE_STREAM;
    uint32_t best_cyc = 0xFFFFFFFFu;
    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    uart_puts("[UPSAMPLE]");
    for (uint32_t mi = 0u; mi < 4u; ++mi) {
        const auto m = kModes[mi];
        if (m == CpuDirectExecutor::UPSAMPLE_BRAM && !g_bram_accel_on) continue;
        for (uint32_t i = 0u; i < kOut; ++i) dst[i] = 0x5Au;
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        uint32_t cyc = 0u;
        int rc = g_runner.runUpsampleTest(kSrc, kDst, kC, kH, kW, kS, m, &cyc);
        bool ok = (rc == 0);
        if (ok) {
            for (uint32_t c = 0u; c < kC && ok; ++c) {
                for (uint32_t y = 0u; y < kH * kS && ok; ++y) {
                    const uint32_t sb = (c * kH + (y >> 1)) * kW;
                    const uint32_t db = (c * kH * kS + y) * (kW * kS);
                    for (uint32_t x = 0u; x < kW * kS; ++x) {
                        if (dst[db + x] != static_cast<uint8_t>(((sb + (x >> 1)) * 41u + 17u) & 0xFFu)) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
        }
        uart_puts(" ");
        uart_puts(upsampleModeName(m));
        if (ok) {
            uart_put_u32("=", cyc / kCycPerUs, "us");
            if (cyc < best_cyc) { best_cyc = cyc; best = m; }
        } else {
            uart_puts("=FAIL");
        }
        ispPumpTrampoline();
    }
    if (best_cyc != 0xFFFFFFFFu) {
        g_runner.setUpsampleMode(best);
    }
    uart_puts(" selected=");
    uart_puts(upsampleModeName(g_runner.upsampleMode()));
    uart_puts("\r\n");
}

void probePostprocSelfTest(void)
{
    g_pp_npu_hybrid_ok = false;
    g_pp_npu_n1_ddr_ok = false;
    g_pp_cpu_bram_ok = false;

    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    constexpr uint32_t kGoldBoxAddr = FX1_VP1902_PP_SCRATCH_BASE + 0x00008000u;
    constexpr uint32_t kTestBoxAddr = FX1_VP1902_PP_SCRATCH_BASE + 0x0000C000u;

    fillSyntheticYoloScene(FX1_VP1902_RAW_CLS_BASE, FX1_VP1902_RAW_REG_BASE, 36u);
    ispPumpTrampoline();

    Vp1902YoloPostprocBuffers gold_bufs{};
    gold_bufs.cls_bus_addr = FX1_VP1902_RAW_CLS_BASE;
    gold_bufs.reg_bus_addr = FX1_VP1902_RAW_REG_BASE;
    gold_bufs.boxes_dst_bus_addr = kGoldBoxAddr;
    gold_bufs.ddr_scratch_bus_addr = FX1_VP1902_PP_SCRATCH_BASE;

    Vp1902YoloPostprocConfig cfg = g_pp_cfg;
    cfg.mode = VP1902_POSTPROC_CPU_ONLY;
    Vp1902YoloPostprocStats gold_st{};
    if (vp1902_yolo_postproc_run(&g_pp_port, &cfg, &gold_bufs, ispPumpCb, nullptr, &gold_st) != 0 ||
        gold_st.bbox_count == 0u) {
        g_pp_cfg.mode = VP1902_POSTPROC_CPU_ONLY;
        uart_puts("[POSTPROC] golden self-test failed; selected=cpu_only\r\n");
        return;
    }

    auto verifyMode = [&](Vp1902YoloPostprocMode m, bool with_bram, uint32_t vpr, uint32_t lpt,
                          Vp1902YoloPostprocStats *out_st) -> bool {
        Vp1902YoloPostprocBuffers b = gold_bufs;
        b.boxes_dst_bus_addr = kTestBoxAddr;
        if (with_bram && g_bram_dma_ok) {
            b.bram_work_bus_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bram_work_buf));
            b.bram_work_bytes = sizeof(g_bram_work_buf);
        }
        memset(reinterpret_cast<void *>(static_cast<uintptr_t>(kTestBoxAddr)), 0x5Au,
               gold_st.bbox_count * VP1902_BBOX_RECORD_SIZE);
        __asm__ volatile("fence iorw, iorw" ::: "memory");

        Vp1902YoloPostprocConfig c = g_pp_cfg;
        c.mode = m;
        c.vpr = vpr;
        c.lpt = lpt;
        Vp1902YoloPostprocStats st{};
        if (vp1902_yolo_postproc_run(&g_pp_port, &c, &b, ispPumpCb, nullptr, &st) != 0) {
            return false;
        }
        if (st.mode_used != m || st.bbox_count != gold_st.bbox_count || st.truncated != gold_st.truncated) {
            return false;
        }
        const uint8_t *gptr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(kGoldBoxAddr));
        const uint8_t *tptr = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(kTestBoxAddr));
        if (memcmp(gptr, tptr, gold_st.bbox_count * VP1902_BBOX_RECORD_SIZE) != 0) {
            return false;
        }
        if (out_st) *out_st = st;
        return true;
    };

    /* Auto-detect bitstream GVU MAXPOOL 4x4 s=4 summary layout: packed (1,32) on 509ede1, or tile (3,8). */
    static constexpr uint32_t kLayouts[2][2] = {{1u, 32u}, {3u, 8u}};
    Vp1902YoloPostprocStats hyb_st{};
    if (g_npu_ok && g_runner.opgenReady() && g_bram_dma_ok) {
        for (uint32_t li = 0u; li < 2u; ++li) {
            if (verifyMode(VP1902_POSTPROC_NPU_HYBRID, true, kLayouts[li][0], kLayouts[li][1], &hyb_st)) {
                g_pp_npu_hybrid_ok = true;
                g_pp_cfg.vpr = kLayouts[li][0];
                g_pp_cfg.lpt = kLayouts[li][1];
                break;
            }
        }
    }
    if (g_npu_ok && g_runner.opgenReady()) {
        if (g_pp_npu_hybrid_ok) {
            g_pp_npu_n1_ddr_ok = verifyMode(VP1902_POSTPROC_NPU_N1_DDR, false, g_pp_cfg.vpr, g_pp_cfg.lpt, nullptr);
        } else {
            for (uint32_t li = 0u; li < 2u; ++li) {
                if (verifyMode(VP1902_POSTPROC_NPU_N1_DDR, false, kLayouts[li][0], kLayouts[li][1], nullptr)) {
                    g_pp_npu_n1_ddr_ok = true;
                    g_pp_cfg.vpr = kLayouts[li][0];
                    g_pp_cfg.lpt = kLayouts[li][1];
                    break;
                }
            }
        }
    }
    if (g_npu_ok && g_bram_dma_ok) {
        g_pp_cpu_bram_ok = verifyMode(VP1902_POSTPROC_CPU_BRAM, true, g_pp_cfg.vpr, g_pp_cfg.lpt, nullptr);
    }

    if (g_pp_npu_hybrid_ok) g_pp_cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
    else if (g_pp_npu_n1_ddr_ok) g_pp_cfg.mode = VP1902_POSTPROC_NPU_N1_DDR;
    else if (g_pp_cpu_bram_ok) g_pp_cfg.mode = VP1902_POSTPROC_CPU_BRAM;
    else g_pp_cfg.mode = VP1902_POSTPROC_CPU_ONLY;

    g_runner.resetLutCache();
    g_runner.resetHwShadow();

    uart_put_u32("[POSTPROC] npu_hybrid=", g_pp_npu_hybrid_ok ? 1u : 0u, " npu_n1_ddr=");
    uart_put_u32("", g_pp_npu_n1_ddr_ok ? 1u : 0u, " cpu_bram=");
    uart_put_u32("", g_pp_cpu_bram_ok ? 1u : 0u, " n1_layout=");
    uart_puts(g_pp_cfg.vpr == 1u ? "packed" : "tile");
    uart_puts(" selected=");
    uart_puts(vp1902_yolo_postproc_mode_name(g_pp_cfg.mode));
    uart_puts(" coord=");
    uart_puts(coordModeName(g_pp_coord_mode));
    uart_put_u32(" boxes=", gold_st.bbox_count, " hybrid_us=");
    uart_put_u32("", g_pp_npu_hybrid_ok ? (hyb_st.total_cycles / kCycPerUs) : 0u, " cpu_us=");
    uart_put_u32("", gold_st.total_cycles / kCycPerUs, "\r\n");
}

void cmdTestPostproc(void)
{
    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    constexpr uint32_t kGoldBoxAddr = FX1_VP1902_PP_SCRATCH_BASE + 0x00008000u;
    constexpr uint32_t kTestBoxAddr = FX1_VP1902_PP_SCRATCH_BASE + 0x0000C000u;

    struct CaseSpec { const char *name; uint32_t target_k; };
    static constexpr CaseSpec kCases[3] = {
        {"empty_k0", 0u},
        {"typical_k64", 64u},
        {"crowded_k256", 256u}
    };
    static constexpr Vp1902YoloPostprocMode kModes[4] = {
        VP1902_POSTPROC_NPU_HYBRID,
        VP1902_POSTPROC_NPU_N1_DDR,
        VP1902_POSTPROC_CPU_BRAM,
        VP1902_POSTPROC_CPU_ONLY
    };

    uart_puts("POSTPROC_BENCH (bit-exact vs cpu_only, 100 MHz us):\r\n");
    bool all_ok = true;
    for (uint32_t ci = 0u; ci < 3u; ++ci) {
        fillSyntheticYoloScene(FX1_VP1902_RAW_CLS_BASE, FX1_VP1902_RAW_REG_BASE, kCases[ci].target_k);
        ispPumpTrampoline();

        Vp1902YoloPostprocBuffers gold_bufs{};
        gold_bufs.cls_bus_addr = FX1_VP1902_RAW_CLS_BASE;
        gold_bufs.reg_bus_addr = FX1_VP1902_RAW_REG_BASE;
        gold_bufs.boxes_dst_bus_addr = kGoldBoxAddr;
        gold_bufs.ddr_scratch_bus_addr = FX1_VP1902_PP_SCRATCH_BASE;

        Vp1902YoloPostprocConfig gcfg = g_pp_cfg;
        gcfg.mode = VP1902_POSTPROC_CPU_ONLY;
        Vp1902YoloPostprocStats gold_st{};
        const int grc = vp1902_yolo_postproc_run(&g_pp_port, &gcfg, &gold_bufs, ispPumpCb, nullptr, &gold_st);
        if (grc != 0) {
            uart_puts("POSTPROC_TEST_FAIL golden run error\r\n");
            all_ok = false;
            break;
        }

        for (uint32_t mi = 0u; mi < 4u; ++mi) {
            const Vp1902YoloPostprocMode m = kModes[mi];
            if (m == VP1902_POSTPROC_NPU_HYBRID && (!g_npu_ok || !g_runner.opgenReady() || !g_bram_dma_ok)) continue;
            if (m == VP1902_POSTPROC_NPU_N1_DDR && (!g_npu_ok || !g_runner.opgenReady())) continue;
            if (m == VP1902_POSTPROC_CPU_BRAM && (!g_npu_ok || !g_bram_dma_ok)) continue;

            Vp1902YoloPostprocBuffers b = gold_bufs;
            b.boxes_dst_bus_addr = kTestBoxAddr;
            if ((m == VP1902_POSTPROC_NPU_HYBRID || m == VP1902_POSTPROC_CPU_BRAM) && g_bram_dma_ok) {
                b.bram_work_bus_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bram_work_buf));
                b.bram_work_bytes = sizeof(g_bram_work_buf);
            }
            if (gold_st.bbox_count > 0u) {
                memset(reinterpret_cast<void *>(static_cast<uintptr_t>(kTestBoxAddr)), 0x5Au,
                       gold_st.bbox_count * VP1902_BBOX_RECORD_SIZE);
                __asm__ volatile("fence iorw, iorw" ::: "memory");
            }
            Vp1902YoloPostprocConfig c = g_pp_cfg;
            c.mode = m;
            Vp1902YoloPostprocStats st{};
            const int rc = vp1902_yolo_postproc_run(&g_pp_port, &c, &b, ispPumpCb, nullptr, &st);
            bool match = (rc == 0 && st.bbox_count == gold_st.bbox_count && st.truncated == gold_st.truncated);
            if (match && gold_st.bbox_count > 0u) {
                const uint8_t *gp = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(kGoldBoxAddr));
                const uint8_t *tp = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(kTestBoxAddr));
                match = (memcmp(gp, tp, gold_st.bbox_count * VP1902_BBOX_RECORD_SIZE) == 0);
            }
            if (!match) all_ok = false;

            uart_puts("  ");
            uart_puts(kCases[ci].name);
            uart_puts(" mode=");
            uart_puts(vp1902_yolo_postproc_mode_name(st.mode_used));
            uart_puts(match ? " PASS" : " FAIL");
            uart_put_u32(" total_us=", st.total_cycles / kCycPerUs, " n1_us=");
            uart_put_u32("", st.n1_npu_cycles / kCycPerUs, " cls_dma_us=");
            uart_put_u32("", st.cls_dma_cycles / kCycPerUs, " c1_us=");
            uart_put_u32("", st.c1_scan_cycles / kCycPerUs, " c2_dma_us=");
            uart_put_u32("", st.c2_dma_cycles / kCycPerUs, " c2_dfl_us=");
            uart_put_u32("", st.c2_dfl_cycles / kCycPerUs, " c3_us=");
            uart_put_u32("", st.c3_nms_cycles / kCycPerUs, " c4_us=");
            uart_put_u32("", st.c4_emit_cycles / kCycPerUs, " cand=");
            uart_put_u32("", st.candidates, " boxes=");
            uart_put_u32("", st.bbox_count, " hits=");
            uart_put_u32("", st.n1_hits, " reg_desc=");
            uart_put_u32("", st.reg_dma_descs, "\r\n");
            ispPumpTrampoline();
        }
    }
    g_runner.resetLutCache();
    g_runner.resetHwShadow();
    uart_puts(all_ok ? "POSTPROC_TEST_PASS all modes 0-mismatch\r\n"
                     : "POSTPROC_TEST_FAIL mismatch detected\r\n");
}

void cmdProf(void)
{
    if (!g_last_infer_valid) {
        uart_puts("PROF no inference completed yet\r\n");
        return;
    }
    constexpr uint32_t kCycPerMs = FX1_VP1902_CLOCK_HZ / 1000u;
    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    const uint32_t pre_dma_ms = g_last_pre_stats.dma_cycles / kCycPerMs;
    const uint32_t pre_xor_ms = g_last_pre_stats.xor_cycles / kCycPerMs;
    const uint32_t conv_ms = g_last_stats.conv_cycles / kCycPerMs;
    const uint32_t add_ms = g_last_stats.add_cycles / kCycPerMs;
    const uint32_t pool_ms = g_last_stats.pool_cycles / kCycPerMs;
    const uint32_t copy_ms = g_last_stats.copy_cycles / kCycPerMs;
    const uint32_t up_ms = g_last_stats.upsample_cycles / kCycPerMs;
    const uint32_t lut_ms = g_last_stats.lut_direct_cycles / kCycPerMs;
    const uint32_t npu_ms = g_last_stats.total_cycles / kCycPerMs;
    const uint32_t post_us = g_last_pp_stats.total_cycles / kCycPerUs;
    const uint32_t post_ms = g_last_pp_stats.total_cycles / kCycPerMs;
    const uint32_t fnv_ms = g_last_stats.fnv_cycles / kCycPerMs;
    const uint32_t slow_ms = g_last_stats.slowest_step_cycles / kCycPerMs;
    const uint32_t total_ms = pre_dma_ms + pre_xor_ms + npu_ms + post_ms + fnv_ms;

    uart_puts("PROF pre_mode=");
    uart_puts(preprocModeName(g_last_pre_stats.mode_used));
    if (g_last_pre_stats.mode_used == VP1902_PREPROC_CPU_PACKED32) {
        uart_puts(" xor=fused");
    } else if (g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_DFC_SAURIA ||
               g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU ||
               g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_SRAM_GVU ||
               g_last_pre_stats.xor_used_gvu) {
        uart_puts(" xor=gvu");
    } else {
        uart_puts(" xor=cpu");
    }
    uart_puts(" post_mode=");
    uart_puts(vp1902_yolo_postproc_mode_name(g_last_pp_stats.mode_used));
    uart_puts(g_runner.bramAccelEnabled() ? " bram=on" : " bram=off");
    uart_puts(g_runner.tdmaShadowEnabled() ? " tdma_sh=on" : " tdma_sh=off");
    uart_puts(" ups=");
    uart_puts(upsampleModeName(g_runner.upsampleMode()));
    uart_put_u32(" pre_us=", (g_last_pre_stats.dma_cycles + g_last_pre_stats.xor_cycles) / kCycPerUs, " post_us=");
    uart_put_u32("", post_us, " npu_ms=");
    uart_put_u32("", npu_ms, " fnv_ms=");
    uart_put_u32("", fnv_ms, " total_ms=");
    uart_put_u32("", total_ms, "\r\n");

    uart_put_u32("  POSTPROC_US total=", post_us, " n1=");
    uart_put_u32("", g_last_pp_stats.n1_npu_cycles / kCycPerUs, " cls_dma=");
    uart_put_u32("", g_last_pp_stats.cls_dma_cycles / kCycPerUs, " c1=");
    uart_put_u32("", g_last_pp_stats.c1_scan_cycles / kCycPerUs, " c2_dma=");
    uart_put_u32("", g_last_pp_stats.c2_dma_cycles / kCycPerUs, " c2_dfl=");
    uart_put_u32("", g_last_pp_stats.c2_dfl_cycles / kCycPerUs, " c3=");
    uart_put_u32("", g_last_pp_stats.c3_nms_cycles / kCycPerUs, " c4=");
    uart_put_u32("", g_last_pp_stats.c4_emit_cycles / kCycPerUs, " boxes=");
    uart_put_u32("", g_last_pp_stats.bbox_count, " cand=");
    uart_put_u32("", g_last_pp_stats.candidates, " hits=");
    uart_put_u32("", g_last_pp_stats.n1_hits, " reg_desc=");
    uart_put_u32("", g_last_pp_stats.reg_dma_descs, "\r\n");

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

    if (g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_SAURIA_GVU ||
        g_last_pre_stats.mode_used == VP1902_PREPROC_NPU_DFC_SAURIA) {
        uart_put_u32("  PREPROC_US total=", g_last_pre_stats.dma_cycles / kCycPerUs, " setup=");
        uart_put_u32("", g_last_pre_stats.setup_cycles / kCycPerUs, " vbank2=");
        uart_put_u32("", g_last_pre_stats.vbank2_cycles / kCycPerUs, " ddr_io=");
        uart_put_u32("", g_last_pre_stats.ddr_io_cycles / kCycPerUs, " sa_wait=");
        uart_put_u32("", g_last_pre_stats.compute_wait_cycles / kCycPerUs, " seg=");
        uart_put_u32("", g_last_pre_stats.segment_bytes, "B segs=");
        uart_put_u32("", g_last_pre_stats.segment_count, "\r\n");
    }
}

void cmdRingStatus(void)
{
    uart_puts("OUT_RING base=0x");
    uart_put_hex(g_out_ring.ring_bus_base);
    uart_puts(" stride=0x");
    uart_put_hex(g_out_ring.slot_stride);
    uart_put_u32(" epoch=", g_out_ring.epoch, " ready=");
    uart_put_u32("", g_out_ring.ready_count, " published=");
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
        uart_put_u32(" bbox_count=", h.bbox_count, " seq=");
        uart_put_u32("", h.seq, " frame_id=0x");
        uart_put_hex(h.frame_id);
        uart_puts(" flags=0x");
        uart_put_hex(h.flags);
        uart_puts(" boxes@0x");
        uart_put_hex(base + VP1902_OUT_SLOT_HEADER_BYTES);
        uart_puts("\r\n");
    }
}

void cmdClaim(const char *args)
{
    uint32_t last_fid = 0u;
    if (args) {
        while (*args == ' ') ++args;
        if (*args && !parseU32Hex(args, &last_fid)) {
            uart_puts("CLAIM_FAIL usage: claim [last_frame_id_hex]\r\n");
            return;
        }
    }
    Vp1902OutSlotHandle h{};
    const int rc = vp1902_out_ring_claim_latest(&g_out_ring, last_fid, &h);
    if (rc == VP1902_CLAIM_NO_NEW_DATA) {
        uart_puts("CLAIM_NO_NEW_DATA\r\n");
        return;
    }
    if (rc != VP1902_CLAIM_OK && rc != VP1902_CLAIM_BUSY_HELD) {
        uart_put_u32("CLAIM_FAIL rc=-", static_cast<uint32_t>(-rc), "\r\n");
        return;
    }
    uart_puts(rc == VP1902_CLAIM_BUSY_HELD ? "CLAIM_BUSY_HELD epoch=" : "CLAIM_OK epoch=");
    uart_put_u32("", h.epoch, " slot=");
    uart_put_u32("", h.slot_id, " seq=");
    uart_put_u32("", h.seq, " frame_id=0x");
    uart_put_hex(h.frame_id);
    uart_put_u32(" bbox_count=", h.bbox_count, " flags=0x");
    uart_put_hex(h.flags);
    uart_puts(" addr=0x");
    uart_put_hex(h.slot_bus_addr);
    uart_puts(" boxes=0x");
    uart_put_hex(h.boxes_bus_addr);
    uart_puts("\r\n");
}

void cmdRelease(const char *args)
{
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
    uint32_t epoch = 0u, sid = 0u, seq = 0u;
    if (ti != 3u || !parseU32Dec(tok[0], &epoch) || !parseU32Dec(tok[1], &sid) || !parseU32Dec(tok[2], &seq)) {
        uart_puts("RELEASE_FAIL usage: release <epoch_dec> <slot_dec> <seq_dec>\r\n");
        return;
    }
    const int rc = vp1902_out_ring_release(&g_out_ring, epoch, sid, seq);
    if (rc == VP1902_RELEASE_OK) {
        uart_put_u32("RELEASE_OK epoch=", epoch, " slot=");
        uart_put_u32("", sid, " seq=");
        uart_put_u32("", seq, " state=FREE\r\n");
    } else if (rc == VP1902_RELEASE_STALE) {
        uart_put_u32("RELEASE_STALE epoch=", epoch, " slot=");
        uart_put_u32("", sid, " seq=");
        uart_put_u32("", seq, "\r\n");
    } else {
        uart_put_u32("RELEASE_FAIL rc=-", static_cast<uint32_t>(-rc), "\r\n");
    }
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
    uart_put_u32("LONG_RD=", (p.flags & VP1902_PKG_FLAG_GVU_LONG_READ) ? 1u : 0u, " ");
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
    uart_put_u32("PROBE_DFC_WORDS=", g_runner.dfcWords(), " ");
    uart_put_u32("PROBE_GVU_RD=", g_runner.gvuReadCap(), "\r\n");
    printModelPlan();
}

void cmdIqStatus(void)
{
    Vp1902Isp3aStatus s{};
    vp1902_isp_3a_get_status(&g_isp_3a, &g_isp.profile, &s);
    uart_put_u32("IQ_3A ready=", s.ready ? 1u : 0u, " tpg=");
    uart_put_u32("", s.tpg_mode ? 1u : 0u, " sensor=");
    uart_put_u32("", s.sensor_configured ? 1u : 0u, " calls=");
    uart_put_u32("", s.calls, " ae=");
    uart_put_u32("", s.ae_results, " awb=");
    uart_put_u32("", s.awb_results, " iq=");
    uart_put_u32("", s.iq_results, " applied=");
    uart_put_u32("", s.applied, " held=");
    uart_put_u32("", s.held, "\r\n");

    uart_put_u32("IQ_AEC luma=", s.luma, " target=");
    uart_put_u32("", s.target, " lux_q16=0x");
    uart_put_hex(s.lux_q16);
    uart_put_u32(" lines=", s.sensor_lines, " gain_q8=");
    uart_put_u32("", s.sensor_gain_q8, " shr=");
    uart_put_u32("", s.sensor_shr, " pgc=");
    uart_put_u32("", s.sensor_pgc, " dgain=");
    uart_put_u32("", s.sensor_dgain, " i2c_ok=");
    uart_put_u32("", s.sensor_writes_ok, " i2c_err=");
    uart_put_u32("", s.sensor_writes_err, "\r\n");

    uart_put_u32("IQ_AWB_WB wb_en=", s.wb_en, " cct=");
    uart_put_u32("", s.cct_kelvin, "K r_q8=");
    uart_put_u32("", s.wb_red_q8, " g_q8=");
    uart_put_u32("", s.wb_green_q8, " b_q8=");
    uart_put_u32("", s.wb_blue_q8, " prof_id=");
    uart_put_u32("", s.applied_id, "\r\n");

    uart_put_u32("IQ_BLC en=", s.blc_en, " rscale=");
    uart_put_u32("", s.blc_range_scale, " ped=");
    uart_put_u32("", s.blc_pedestal, " ofs=");
    uart_put_u32("", s.blc_ofs[0], ",");
    uart_put_u32("", s.blc_ofs[1], ",");
    uart_put_u32("", s.blc_ofs[2], ",");
    uart_put_u32("", s.blc_ofs[3], "\r\n");

    uart_put_u32("IQ_2DNR en=", s.nr_en, " mode=");
    uart_put_u32("", s.nr_mode, " lv=");
    uart_put_u32("", s.nr_levels, " med=");
    uart_put_u32("", s.nr_median, " blend=");
    uart_put_u32("", s.nr_blend_q8, " scale=");
    uart_put_u32("", s.nr_scale_q8, " L1/2/3=");
    uart_put_u32("", s.nr_l1_ll, "/");
    uart_put_u32("", s.nr_l2_ll, "/");
    uart_put_u32("", s.nr_l3_ll, "\r\n");

    uart_put_u32("IQ_CNF en=", s.cnf_en, " mas=");
    uart_put_u32("", s.cnf_mas_valid, " eps=");
    uart_put_u32("", s.cnf_gf_eps, " rad=");
    uart_put_u32("", s.cnf_radius, " blend=");
    uart_put_u32("", s.cnf_blend_q8, "\r\n");

    uart_put_u32("IQ_EE en=", s.ee_en, " act=");
    uart_put_u32("", s.ee_act_en, " con=");
    uart_put_u32("", s.ee_con_en, " rad=");
    uart_put_u32("", s.ee_rad_en, " alpha=");
    uart_put_u32("", s.ee_alpha_q15, " beta=");
    uart_put_u32("", s.ee_beta_q15, " clamp=");
    uart_put_u32("", s.ee_clamp_pos, "/");
    uart_put_u32("", s.ee_clamp_neg, "\r\n");

    uart_put_u32("IQ_BLOCKS ccm=", s.ccm_en, " lsc=");
    uart_put_u32("", s.lsc_en, " gamma=");
    uart_put_u32("", s.gamma_en, " gtm=");
    uart_put_u32("", s.gtm_en, " bpc=");
    uart_put_u32("", s.bpc_en, "\r\n");
}

void cmdStatus(void)
{
    Vp1902IspStatus st{};
    vp1902_isp_get_status(&g_isp, &st);

    logHex("ISP_COMMON_VER_ID", st.common_ver_id);
    logHex("ISP_TUNE_REV", st.tune_rev);
    logHex("ISP_OUTPUT_ENABLE", st.output_enable);
    logHex("ISP_DMA_CTRL", st.dma_ctrl);
    logHex("ISP_DMA_STAT", st.dma_stat);
    logHex("ISP_INPUT_FRAMES", st.input_stream_frames);
    logHex("ISP_CH1_FRAMES", st.ch1_frame_count);
    logHex("ISP_CH1_ODMA_BUF_DONE", st.ch1_buf_done);
    logHex("ISP_CH1_ODMA_BUF_FREE", st.ch1_buf_free);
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
    logHex("MAP_RAW_REG_BASE", FX1_VP1902_RAW_REG_BASE);
    logHex("MAP_RAW_CLS_BASE", FX1_VP1902_RAW_CLS_BASE);
    logHex("MAP_MODEL_BLOB_BASE", FX1_VP1902_MODEL_DDR_BASE);
    logHex("MAP_ARENA_BASE", FX1_VP1902_ARENA_BASE);

    uart_put_u32("NPU_READY=", g_npu_ok ? 1u : 0u, " ");
    uart_put_u32("NPU_DFC_WORDS=", g_runner.dfcWords(), " ");
    uart_puts("PREPROC_MODE=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts(" POSTPROC_MODE=");
    uart_puts(vp1902_yolo_postproc_mode_name(g_pp_cfg.mode));
    uart_puts(" COORD=");
    uart_puts(coordModeName(g_pp_coord_mode));
    uart_put_u32(" CONF=", g_pp_conf_pct, "%(qmin=");
    uart_put_u32("", static_cast<uint32_t>(g_pp_cfg.q_min), ")");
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

    /* Benchmark systolic SAURIA v2 (C_in=10/8 + GVU GEMM_FUSED ^0x80 + AGU scatter + SRAM_B batch). */
    memset(dma_dst, 0x5Au, kBytes);
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    Vp1902PreprocStats sauria_st{};
    const int sauria_rc = vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                                                    kW, kH, kW * 3u, kGvuLutScratchAddr, nullptr,
                                                                    g_sauria_flags, ispPumpCb, nullptr, &sauria_st);
    uint32_t sauria_mism = 0u;
    if (sauria_rc == 0 && crc == 0) {
        for (uint32_t i = 0u; i < kBytes; ++i) {
            if (dma_dst[i] != cpu_dst[i]) ++sauria_mism;
        }
    }
    /* Benchmark 1-shot autonomous 113-word DFC GEMM_FUSED when available. */
    Vp1902PreprocStats dfc_st{};
    int dfc_rc = 0;
    uint32_t dfc_mism = 0u;
    if (g_dfc_sauria_ok) {
        memset(dma_dst, 0x5Au, kBytes);
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        dfc_rc = vp1902_npu_dfc_sauria_hwc_to_nchw_int8(&g_npu_dma_port, kSrcAddr, kDmaDst,
                                                        kW, kH, kW * 3u, kDfcScratchAddr, nullptr,
                                                        g_dfc_flags, ispPumpCb, nullptr, &dfc_st);
        if (dfc_rc == 0 && crc == 0) {
            for (uint32_t i = 0u; i < kBytes; ++i) {
                if (dma_dst[i] != cpu_dst[i]) ++dfc_mism;
            }
        }
    }
    vp1902_npu_dfc_invalidate_cache();
    g_runner.resetLutCache();
    g_runner.resetHwShadow();

    if (drc != 0 || xrc != 0 || crc != 0 || mism != 0u || src_rc != 0 || gxrc != 0 || sram_mism != 0u ||
        sgvu_rc != 0 || sgvu_mism != 0u || sauria_rc != 0 || sauria_mism != 0u || dfc_rc != 0 || dfc_mism != 0u) {
        uart_put_u32("DMA_TEST_FAIL mism=", mism, " sram_mism=");
        uart_put_u32("", sram_mism, " sgvu_mism=");
        uart_put_u32("", sgvu_mism, " sauria_mism=");
        uart_put_u32("", sauria_mism, " dfc_mism=");
        uart_put_u32("", dfc_mism, "\r\n");
        return;
    }
    uart_put_u32("DMA_TEST_PASS bytes=", kBytes, " mism=0 dfc_sauria_cyc=");
    uart_put_u32("", dfc_st.dma_cycles, " sauria_gvu_cyc=");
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

static constexpr uint32_t kNchwPingPong[2] = {
    FX1_VP1902_NCHW_BASE,
    FX1_VP1902_NCHW_BASE + 0x00400000u
};

int archiveAndReleaseFrame(Vp1902IspFrame &fr)
{
    if (g_archive_infer_rgb) {
        copyDdrFast(FX1_VP1902_RGB_ARCHIVE_BASE, fr.rgb_addr, FX1_VP1902_CH2_RGB_BYTES);
        g_rgb_archive_valid = true;
        g_rgb_archive_frame = fr.frame_id;
    }
    return vp1902_isp_release_frame(&g_isp, &fr);
}

void fillRawOutBases(uint32_t raw_out_bases[VP1902_PKG_MAX_OUTPUTS])
{
    const Vp1902WorkspacePlan &pl = g_runner.plan();
    for (uint32_t k = 0u; k < pl.num_outputs; ++k) {
        if (k == pl.reg_output_idx) raw_out_bases[k] = FX1_VP1902_RAW_REG_BASE;
        else if (k == pl.cls_output_idx) raw_out_bases[k] = FX1_VP1902_RAW_CLS_BASE;
        else raw_out_bases[k] = FX1_VP1902_PP_SCRATCH_BASE;
    }
}

void fillPostprocBufs(uint32_t boxes_dst_bus_addr, Vp1902YoloPostprocBuffers *pp_bufs)
{
    memset(pp_bufs, 0, sizeof(*pp_bufs));
    pp_bufs->cls_bus_addr = FX1_VP1902_RAW_CLS_BASE;
    pp_bufs->reg_bus_addr = FX1_VP1902_RAW_REG_BASE;
    pp_bufs->boxes_dst_bus_addr = boxes_dst_bus_addr;
    pp_bufs->ddr_scratch_bus_addr = FX1_VP1902_PP_SCRATCH_BASE;
    if (g_bram_accel_on && g_bram_dma_ok) {
        pp_bufs->bram_work_bus_addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bram_work_buf));
        pp_bufs->bram_work_bytes = sizeof(g_bram_work_buf);
    }
}

void recordAndPrintInferOk(uint32_t iter_idx,
                           const Vp1902IspFrame &fr,
                           const Vp1902OutSlotHandle &out_h,
                           const Vp1902PreprocStats &pre_st,
                           const Vp1902RunStats &st,
                           const Vp1902YoloPostprocStats &pp_st,
                           uint32_t reg_fnv,
                           uint32_t cls_fnv)
{
    ++g_infer_count;
    g_last_frame = fr;
    g_last_stats = st;
    g_last_pre_stats = pre_st;
    g_last_pp_stats = pp_st;
    g_last_published = out_h;
    g_last_reg_fnv = reg_fnv;
    g_last_cls_fnv = cls_fnv;
    g_last_infer_valid = true;

    constexpr uint32_t kCycPerMs = FX1_VP1902_CLOCK_HZ / 1000u;
    constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
    const uint32_t pre_us = (pre_st.dma_cycles + pre_st.xor_cycles) / kCycPerUs;
    const uint32_t post_us = pp_st.total_cycles / kCycPerUs;
    const uint32_t npu_ms = st.total_cycles / kCycPerMs;
    const uint32_t total_ms = (pre_st.dma_cycles + pre_st.xor_cycles + st.total_cycles +
                               pp_st.total_cycles + st.fnv_cycles) / kCycPerMs;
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
    uart_put_u32(" pre_us=", pre_us, " post_mode=");
    uart_puts(vp1902_yolo_postproc_mode_name(pp_st.mode_used));
    uart_put_u32(" post_us=", post_us, " boxes=");
    uart_put_u32("", pp_st.bbox_count, " cand=");
    uart_put_u32("", pp_st.candidates, " hits=");
    uart_put_u32("", pp_st.n1_hits, " n1_us=");
    uart_put_u32("", pp_st.n1_npu_cycles / kCycPerUs, " c1_us=");
    uart_put_u32("", pp_st.c1_scan_cycles / kCycPerUs, " c2_dma_us=");
    uart_put_u32("", pp_st.c2_dma_cycles / kCycPerUs, " c2_dfl_us=");
    uart_put_u32("", pp_st.c2_dfl_cycles / kCycPerUs, " c3_us=");
    uart_put_u32("", pp_st.c3_nms_cycles / kCycPerUs, " c4_us=");
    uart_put_u32("", pp_st.c4_emit_cycles / kCycPerUs, " npu_ms=");
    uart_put_u32("", npu_ms, " total_ms=");
    uart_put_u32("", total_ms, "");
    if (pp_st.truncated) uart_puts(" TRUNC=1");
    if (g_runner.computeFnv()) {
        uart_puts(" reg_fnv=0x");
        uart_put_hex(reg_fnv);
        uart_puts(" cls_fnv=0x");
        uart_put_hex(cls_fnv);
    }
    uart_puts("\r\n");
    if (g_step_log) printStepLog(iter_idx, out_h.seq, fr.frame_id, st, pre_st);
}

bool runOneInference(uint32_t iter_idx)
{
    if (!g_isp_ok || !g_npu_ok || !g_runner.plan().valid) {
        uart_puts("INFER_FAIL prerequisite missing (need ISP + NPU + verified model)\r\n");
        return false;
    }

    vp1902_isp_3a_set_paused(&g_isp_3a, true);

    Vp1902IspFrame fr{};
    if (vp1902_isp_acquire_latest(&g_isp, kAcquireTimeoutCycles, &fr) != 0) {
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_puts("INFER_FAIL isp acquire timeout\r\n");
        return false;
    }

    Vp1902OutSlotHandle out_h{};
    if (vp1902_out_ring_reserve(&g_out_ring, fr.frame_id, &out_h) != 0) {
        (void)vp1902_isp_release_frame(&g_isp, &fr);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_puts("INFER_FAIL no writable output ring slot\r\n");
        return false;
    }

    static uint32_t s_nchw_buf_idx = 0u;
    const uint32_t nchw_dst_addr = kNchwPingPong[s_nchw_buf_idx];
    s_nchw_buf_idx ^= 1u;

    Vp1902PreprocStats pre_st{};
    int pre_rc = 0;
    int rel_rc = 0;
    const uint32_t input_enc = g_runner.plan().input_encoding;

    if (g_preproc_mode == VP1902_PREPROC_NPU_DFC_SAURIA && g_runner.dfcWords() >= 113u &&
        g_runner.opgenReady() && g_gvu_xor_ok && input_enc == VP1902_INPUT_ENC_INT8_M128) {
        pre_rc = vp1902_npu_dfc_sauria_hwc_to_nchw_int8(
            &g_npu_dma_port, fr.rgb_addr, nchw_dst_addr,
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
            kDfcScratchAddr, nullptr, g_dfc_flags, ispPumpCb, nullptr, &pre_st);
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
        rel_rc = archiveAndReleaseFrame(fr);
    } else if (g_preproc_mode == VP1902_PREPROC_NPU_SAURIA_GVU && g_runner.opgenReady() &&
        g_gvu_xor_ok && input_enc == VP1902_INPUT_ENC_INT8_M128) {
        pre_rc = vp1902_npu_sauria_gvu_hwc_to_nchw_int8_ex(
            &g_npu_dma_port, fr.rgb_addr, nchw_dst_addr,
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
            g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
            nullptr, g_sauria_flags, ispPumpCb, nullptr, &pre_st);
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
        rel_rc = archiveAndReleaseFrame(fr);
    } else if (g_preproc_mode == VP1902_PREPROC_NPU_SRAM_GVU && g_runner.opgenReady() &&
               g_gvu_xor_ok && input_enc == VP1902_INPUT_ENC_INT8_M128) {
        pre_rc = vp1902_npu_sram_gvu_hwc_to_nchw_int8(
            &g_npu_dma_port, fr.rgb_addr, nchw_dst_addr,
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
            g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
            nullptr, ispPumpCb, nullptr, &pre_st);
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
        rel_rc = archiveAndReleaseFrame(fr);
    } else if (g_preproc_mode == VP1902_PREPROC_NPU_DMA ||
               g_preproc_mode == VP1902_PREPROC_NPU_SRAM) {
        pre_rc = (g_preproc_mode == VP1902_PREPROC_NPU_SRAM && g_runner.opgenReady())
            ? vp1902_npu_dma_sram_hwc_to_nchw(
                &g_npu_dma_port, fr.rgb_addr, nchw_dst_addr,
                FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                ispPumpCb, nullptr, &pre_st)
            : vp1902_npu_dma_hwc_to_nchw(
                &g_npu_dma_port, fr.rgb_addr, nchw_dst_addr,
                FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                ispPumpCb, nullptr, &pre_st);
        rel_rc = archiveAndReleaseFrame(fr);
        if (pre_rc == 0 && rel_rc == 0 && input_enc == VP1902_INPUT_ENC_INT8_M128) {
            if (g_use_gvu_xor && g_gvu_xor_ok) {
                uint32_t gvu_cyc = 0u;
                pre_rc = vp1902_npu_gvu_xor_msb(
                    &g_npu_dma_port, nchw_dst_addr, FX1_VP1902_CH2_RGB_BYTES,
                    g_runner.plan().gvu_lut_scratch_base ? g_runner.plan().gvu_lut_scratch_base : kGvuLutScratchAddr,
                    nullptr, ispPumpCb, nullptr, &gvu_cyc);
                g_runner.resetLutCache();
                pre_st.xor_used_gvu = (pre_rc == 0);
                pre_st.xor_cycles = gvu_cyc;
            } else {
                const uint32_t t_xor0 = fx1_cycles();
                pre_rc = vp1902_nchw_xor_msb_inplace(
                    reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(nchw_dst_addr)),
                    FX1_VP1902_CH2_RGB_BYTES, ispPumpCb, nullptr);
                pre_st.xor_used_gvu = false;
                pre_st.xor_cycles = fx1_cycles() - t_xor0;
            }
        }
    } else {
        const uint32_t t_pre0 = fx1_cycles();
        pre_rc = vp1902_rgb888_to_nchw(
            reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(fr.rgb_addr)),
            reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(nchw_dst_addr)),
            FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, input_enc, ispPumpCb, nullptr);
        pre_st.mode_used = VP1902_PREPROC_CPU_PACKED32;
        pre_st.dma_cycles = fx1_cycles() - t_pre0;
        rel_rc = archiveAndReleaseFrame(fr);
    }

    if (pre_rc != 0 || rel_rc != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_puts("INFER_FAIL preprocess or release failed\r\n");
        return false;
    }

    uint32_t raw_out_bases[VP1902_PKG_MAX_OUTPUTS]{};
    fillRawOutBases(raw_out_bases);

    Vp1902RunStats st{};
    const int npu_rc = g_runner.runToOutputs(nchw_dst_addr, raw_out_bases,
                                             ispPumpCb, nullptr, &st);
    vp1902_npu_dfc_invalidate_cache();
    if (npu_rc != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_put_u32("INFER_FAIL step=", st.steps_run, " rc=-");
        uart_put_u32("", static_cast<uint32_t>(npu_rc < 0 ? -npu_rc : npu_rc), "\r\n");
        return false;
    }

    Vp1902YoloPostprocBuffers pp_bufs{};
    fillPostprocBufs(out_h.boxes_bus_addr, &pp_bufs);

    Vp1902YoloPostprocStats pp_st{};
    const int pp_rc = vp1902_yolo_postproc_run(&g_pp_port, &g_pp_cfg, &pp_bufs,
                                               ispPumpCb, nullptr, &pp_st);
    if (pp_st.used_npu_n1) {
        g_runner.resetLutCache();
        g_runner.resetHwShadow();
    }
    if (pp_rc != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_put_u32("INFER_FAIL postproc rc=-", static_cast<uint32_t>(pp_rc < 0 ? -pp_rc : pp_rc), "\r\n");
        return false;
    }

    if (vp1902_out_ring_publish(&g_out_ring, &out_h, pp_st.bbox_count, pp_st.truncated) != 0) {
        (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
        uart_puts("INFER_FAIL ring publish error\r\n");
        return false;
    }
    vp1902_isp_3a_set_paused(&g_isp_3a, false);
    out_h.bbox_count = pp_st.bbox_count;
    out_h.flags = pp_st.truncated ? VP1902_BBOX_FLAG_TRUNCATED : 0u;
    const Vp1902WorkspacePlan &pl = g_runner.plan();
    recordAndPrintInferOk(iter_idx, fr, out_h, pre_st, st, pp_st,
                          st.output_fnv1a[pl.reg_output_idx],
                          st.output_fnv1a[pl.cls_output_idx]);
    return true;
}

/* Autonomous continuous FPGA loop: ISP streams frames -> NPU selects latest frame ID
 * -> writes BBoxSlot to 4-slot FIFO ring [0xD2000000..0xD3FFFFFF] continuously.
 * FPS-independent (low FPS down to <1 FPS and high FPS up to 200+ FPS): no fixed-FPS busy waits.
 * In default npu_dfc_sauria + npu_hybrid mode, overlaps frame k+1 async NPU DFC preprocess
 * in parallel with frame k CPU postproc (DFL+NMS+FP32 on DATA BRAM) + ring publish + UART print.
 * Send any byte to pause into shell. */
void runContinuousLoop(void)
{
    uart_puts("STREAM_START while(1) ISP->LatestFrameID->NPU->4SlotRing[0xD2000000..0xD3FFFFFF] "
              "(press any key to pause into shell)\r\n");
    const bool can_pipe =
        g_isp_ok && g_npu_ok && g_runner.plan().valid &&
        g_preproc_mode == VP1902_PREPROC_NPU_DFC_SAURIA &&
        g_runner.dfcWords() >= 113u && g_runner.opgenReady() && g_gvu_xor_ok &&
        g_bram_accel_on && g_bram_dma_ok && !g_archive_infer_rgb &&
        g_pp_cfg.mode == VP1902_POSTPROC_NPU_HYBRID &&
        g_runner.plan().input_encoding == VP1902_INPUT_ENC_INT8_M128;

    uint32_t iter = 1u;
    if (!can_pipe) {
        while (1) {
            uint8_t stop_b = 0u;
            if (fx1_vp1902_uart_getc(&stop_b) > 0) break;
            ispPumpTrampoline();
            vp1902_isp_3a_worker(&g_isp_3a, &g_isp);
            if (!runOneInference(iter++)) {
                if (!g_isp_ok || g_isp.fault || !g_npu_ok || !g_runner.plan().valid) break;
            }
        }
        goto stream_done;
    }

    {
        struct DeferredPostCtx {
            bool active;
            bool pp_done;
            bool published;
            bool fail;
            uint32_t iter_idx;
            Vp1902IspFrame fr;
            Vp1902OutSlotHandle out_h;
            Vp1902PreprocStats pre_st;
            Vp1902RunStats npu_st;
            Vp1902YoloPostprocJob pp_job;
            Vp1902YoloPostprocStats pp_st;
            uint32_t reg_fnv;
            uint32_t cls_fnv;
        };
        auto dfcDoneYield = [](void *u) -> bool {
            return vp1902_npu_dfc_sauria_poll_done(static_cast<const Vp1902DfcAsyncJob *>(u));
        };
        auto curNpuDfcDoneYield = [](void *) -> bool {
            return ((*(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_NPU_BASE + 0x0000u)) & 0x2u) != 0u;
        };
        auto emitStreamResult = [](DeferredPostCtx *d) {
            if (g_stream_log_mode == 0u) {
                uart_tx_set_async(1);
                recordAndPrintInferOk(d->iter_idx, d->fr, d->out_h, d->pre_st, d->npu_st, d->pp_st,
                                      d->reg_fnv, d->cls_fnv);
                uart_tx_set_async(0);
                return;
            }
            ++g_infer_count;
            g_last_frame = d->fr;
            g_last_stats = d->npu_st;
            g_last_pre_stats = d->pre_st;
            g_last_pp_stats = d->pp_st;
            g_last_published = d->out_h;
            g_last_reg_fnv = d->reg_fnv;
            g_last_cls_fnv = d->cls_fnv;
            g_last_infer_valid = true;
            if (g_stream_log_mode == 2u) return;
            uart_tx_set_async(1);
            constexpr uint32_t kCycPerUs = FX1_VP1902_CLOCK_HZ / 1000000u;
            constexpr uint32_t kCycPerMs = FX1_VP1902_CLOCK_HZ / 1000u;
            uart_put_u32("S ", d->iter_idx, " 0x");
            uart_put_hex(d->fr.frame_id);
            uart_put_u32(" b=", d->pp_st.bbox_count, " ");
            uart_put_u32("", (d->pre_st.dma_cycles + d->pre_st.xor_cycles) / kCycPerUs, "/");
            uart_put_u32("", d->pp_st.total_cycles / kCycPerUs, "/");
            uart_put_u32("", d->npu_st.total_cycles / kCycPerMs, "\r\n");
            uart_tx_set_async(0);
        };
        auto advanceDeferred = [](DeferredPostCtx *d, vp1902_pp_yield_fn yfn, void *yuser,
                                  void (*emit)(DeferredPostCtx *)) {
            if (!d || !d->active) return;
            if (!d->pp_done) {
                const int rc = vp1902_yolo_postproc_step(&d->pp_job, /*allow_dma_writeback=*/false,
                                                         yfn, yuser, &d->pp_st);
                if (rc == 1) return; /* Yielded cleanly (<150 us); resume on next DFC step! */
                if (rc < 0) {
                    (void)vp1902_out_ring_abort(&g_out_ring, &d->out_h);
                    d->active = false;
                    d->fail = true;
                    return;
                }
                d->pp_done = true;
            }
            if (!d->published) {
                if (vp1902_out_ring_publish(&g_out_ring, &d->out_h, d->pp_st.bbox_count, d->pp_st.truncated) != 0) {
                    (void)vp1902_out_ring_abort(&g_out_ring, &d->out_h);
                    d->active = false;
                    d->fail = true;
                    return;
                }
                d->out_h.bbox_count = d->pp_st.bbox_count;
                d->out_h.flags = d->pp_st.truncated ? VP1902_BBOX_FLAG_TRUNCATED : 0u;
                d->published = true;
            }
            d->active = false;
            emit(d);
            uart_tx_drain();
        };

        uint32_t raw_out_bases[VP1902_PKG_MAX_OUTPUTS]{};
        fillRawOutBases(raw_out_bases);
        Vp1902DfcAsyncJob pending_dfc{};
        Vp1902IspFrame pending_fr{};
        Vp1902PreprocStats pending_pre_st{};
        DeferredPostCtx deferred{};
        struct StepHookState {
            DeferredPostCtx *d;
            bool (*npu_done)(void *);
            void (*emit)(DeferredPostCtx *);
            void (*advance)(DeferredPostCtx *, vp1902_pp_yield_fn, void *, void (*)(DeferredPostCtx *));
        } hook_state{&deferred, curNpuDfcDoneYield, emitStreamResult, advanceDeferred};
        auto onStepDfcBusy = [](void *u, uint32_t step_idx) {
            uart_tx_drain();
            StepHookState *hs = static_cast<StepHookState *>(u);
            if (!hs || !hs->d || !hs->d->active) return;
            const bool flush_now = (step_idx == 0xFFFFFFFFu);
            hs->advance(hs->d, flush_now ? nullptr : hs->npu_done, nullptr, hs->emit);
        };
        uint32_t pending_nchw = 0u;
        bool pending_ready = false;
        uint32_t nchw_idx = 0u;

        auto retirePending = [&]() -> int {
            if (!pending_dfc.active) return 0;
            const int wrc = vp1902_npu_dfc_sauria_wait(&pending_dfc, ispPumpCb, nullptr, &pending_pre_st);
            g_runner.resetLutCache();
            g_runner.resetHwShadow();
            const int rrc = vp1902_isp_release_frame(&g_isp, &pending_fr);
            pending_ready = (wrc == 0 && rrc == 0);
            return (wrc != 0) ? wrc : rrc;
        };

        while (1) {
            uint8_t stop_b = 0u;
            if (fx1_vp1902_uart_getc(&stop_b) > 0) {
                (void)retirePending();
                advanceDeferred(&deferred, nullptr, nullptr, emitStreamResult);
                break;
            }
            ispPumpTrampoline();
            vp1902_isp_3a_worker(&g_isp_3a, &g_isp);

            vp1902_isp_3a_set_paused(&g_isp_3a, true);
            Vp1902IspFrame fr{};
            Vp1902PreprocStats pre_st{};
            uint32_t nchw_addr = 0u;
            if (pending_dfc.active) {
                if (retirePending() != 0) {
                    advanceDeferred(&deferred, nullptr, nullptr, emitStreamResult);
                    vp1902_isp_3a_set_paused(&g_isp_3a, false);
                    uart_puts("INFER_FAIL async dfc wait\r\n");
                    if (!g_isp_ok || g_isp.fault || !g_npu_ok) break;
                    continue;
                }
            }
            if (pending_ready) {
                fr = pending_fr;
                pre_st = pending_pre_st;
                nchw_addr = pending_nchw;
                pending_ready = false;
            } else {
                advanceDeferred(&deferred, nullptr, nullptr, emitStreamResult);
                if (vp1902_isp_acquire_latest(&g_isp, kAcquireTimeoutCycles, &fr) != 0) {
                    vp1902_isp_3a_set_paused(&g_isp_3a, false);
                    uart_puts("INFER_FAIL isp acquire timeout\r\n");
                    if (!g_isp_ok || g_isp.fault) break;
                    continue;
                }
                nchw_addr = kNchwPingPong[nchw_idx];
                nchw_idx ^= 1u;
                const int pre_rc = vp1902_npu_dfc_sauria_hwc_to_nchw_int8(
                    &g_npu_dma_port, fr.rgb_addr, nchw_addr,
                    FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                    kDfcScratchAddr, nullptr, g_dfc_flags, ispPumpCb, nullptr, &pre_st);
                g_runner.resetLutCache();
                g_runner.resetHwShadow();
                const int rel_rc = vp1902_isp_release_frame(&g_isp, &fr);
                if (pre_rc != 0 || rel_rc != 0) {
                    vp1902_isp_3a_set_paused(&g_isp_3a, false);
                    uart_puts("INFER_FAIL preprocess or release failed\r\n");
                    if (!g_isp_ok || g_isp.fault || !g_npu_ok) break;
                    continue;
                }
            }

            /* Enable zero-wait ISP keep_latest (holds <= 1/4 slot with newest frame_id during NPU;
             * leaves 3/4 slots rotating continuously for ISP at any FPS) + cooperative DFC hook. */
            vp1902_isp_set_keep_latest(&g_isp, true);
            g_runner.setDfcBusyHook(onStepDfcBusy, &hook_state);
            Vp1902RunStats st{};
            const int npu_rc = g_runner.runToOutputs(nchw_addr, raw_out_bases,
                                                     ispPumpCb, nullptr, &st);
            g_runner.setDfcBusyHook(nullptr, nullptr);
            if (deferred.active) advanceDeferred(&deferred, nullptr, nullptr, emitStreamResult);
            vp1902_npu_dfc_invalidate_cache();
            if (npu_rc != 0 || deferred.fail) {
                deferred.fail = false;
                vp1902_isp_set_keep_latest(&g_isp, false);
                vp1902_isp_3a_set_paused(&g_isp_3a, false);
                if (npu_rc != 0) {
                    uart_put_u32("INFER_FAIL step=", st.steps_run, " rc=-");
                    uart_put_u32("", static_cast<uint32_t>(npu_rc < 0 ? -npu_rc : npu_rc), "\r\n");
                } else {
                    uart_puts("INFER_FAIL deferred postproc/publish\r\n");
                }
                break;
            }

            /* Reserve BBoxSlot only after previous frame is guaranteed published (strictly <= 1 NPU_WRITING slot). */
            Vp1902OutSlotHandle out_h{};
            if (vp1902_out_ring_reserve(&g_out_ring, fr.frame_id, &out_h) != 0) {
                vp1902_isp_set_keep_latest(&g_isp, false);
                vp1902_isp_3a_set_paused(&g_isp_3a, false);
                uart_puts("INFER_FAIL no writable output ring slot\r\n");
                continue;
            }

            Vp1902YoloPostprocBuffers pp_bufs{};
            fillPostprocBufs(out_h.boxes_bus_addr, &pp_bufs);
            memset(&deferred, 0, sizeof(deferred));
            const int ppb_rc = vp1902_yolo_postproc_begin(&g_pp_port, &g_pp_cfg, &pp_bufs,
                                                          /*pack_for_async=*/true,
                                                          ispPumpCb, nullptr, &deferred.pp_job);
            if (deferred.pp_job.st.used_npu_n1) {
                g_runner.resetLutCache();
                g_runner.resetHwShadow();
            }
            if (ppb_rc != 0) {
                (void)vp1902_out_ring_abort(&g_out_ring, &out_h);
                vp1902_isp_set_keep_latest(&g_isp, false);
                vp1902_isp_3a_set_paused(&g_isp_3a, false);
                uart_put_u32("INFER_FAIL postproc rc=-", static_cast<uint32_t>(ppb_rc < 0 ? -ppb_rc : ppb_rc), "\r\n");
                break;
            }

            /* Non-blocking acquire (<5 us from keep_latest; zero fixed-FPS spin if ISP is slower)
             * + launch frame k+1 async NPU DFC preprocess. */
            if (vp1902_isp_acquire_latest(&g_isp, 0u, &pending_fr) == 0) {
                pending_nchw = kNchwPingPong[nchw_idx];
                if (vp1902_npu_dfc_sauria_start(
                        &g_npu_dma_port, pending_fr.rgb_addr, pending_nchw,
                        FX1_ISP_CH2_RGB_WIDTH, FX1_ISP_CH2_RGB_HEIGHT, FX1_ISP_CH2_RGB_STRIDE,
                        kDfcScratchAddr, nullptr, g_dfc_flags, &pending_dfc) == 0) {
                    nchw_idx ^= 1u;
                } else {
                    (void)vp1902_isp_release_frame(&g_isp, &pending_fr);
                }
            }

            const Vp1902WorkspacePlan &pl = g_runner.plan();
            deferred.active = true;
            deferred.iter_idx = iter++;
            deferred.fr = fr;
            deferred.out_h = out_h;
            deferred.pre_st = pre_st;
            deferred.npu_st = st;
            deferred.reg_fnv = st.output_fnv1a[pl.reg_output_idx];
            deferred.cls_fnv = st.output_fnv1a[pl.cls_output_idx];

            /* Run frame k CPU postproc (100% BRAM, 0 NPU MMIO) during frame k+1 DFC preprocess.
             * Yields <150 us when DFC completes, resuming cooperatively across NPU Steps 0, 1, 2...;
             * UART log is queued non-blocking (~25 us) and drained during NPU polling! */
            advanceDeferred(&deferred, pending_dfc.active ? dfcDoneYield : nullptr, &pending_dfc, emitStreamResult);
            vp1902_isp_3a_set_paused(&g_isp_3a, false);
            if (deferred.fail) {
                deferred.fail = false;
                (void)retirePending();
                uart_puts("INFER_FAIL postproc finish/publish\r\n");
                break;
            }
            if (pending_dfc.active && vp1902_npu_dfc_sauria_poll_done(&pending_dfc)) {
                (void)retirePending();
            }
        }
        (void)retirePending();
        advanceDeferred(&deferred, nullptr, nullptr, emitStreamResult);
        vp1902_isp_set_keep_latest(&g_isp, false);
        vp1902_isp_3a_set_paused(&g_isp_3a, false);
    }
stream_done:
    uart_tx_flush();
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
    vp1902_isp_3a_set_paused(&g_isp_3a, true);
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
    vp1902_isp_3a_set_paused(&g_isp_3a, false);
}

void cmdDumpOut(uint32_t idx)
{
    const Vp1902WorkspacePlan &pl = g_runner.plan();
    if (!g_last_infer_valid || !pl.valid || idx >= pl.num_outputs) {
        uart_puts("OUT FAIL no valid inference output\r\n");
        return;
    }
    const uint32_t bytes = pl.output_bytes[idx];
    const uint32_t addr = (idx == pl.reg_output_idx) ? FX1_VP1902_RAW_REG_BASE
                        : (idx == pl.cls_output_idx) ? FX1_VP1902_RAW_CLS_BASE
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

void cmdDumpBbox(const char *args)
{
    uint32_t slot_id = (g_out_ring.last_published_slot >= 0)
        ? static_cast<uint32_t>(g_out_ring.last_published_slot)
        : 0u;
    if (args) {
        while (*args == ' ') ++args;
        if (*args && (!parseU32Dec(args, &slot_id) || slot_id >= VP1902_OUT_RING_SLOT_COUNT)) {
            uart_puts("BBOX_FAIL usage: dump bbox [0..3]\r\n");
            return;
        }
    }
    Vp1902OutSlotHeader h{};
    if (vp1902_out_ring_read_header(&g_out_ring, slot_id, &h) != 0) {
        uart_puts("BBOX_FAIL header read error\r\n");
        return;
    }
    const uint32_t base = g_out_ring.ring_bus_base + slot_id * g_out_ring.slot_stride;
    uart_put_u32("BBOX_SLOT slot=", slot_id, " addr=0x");
    uart_put_hex(base);
    uart_puts(" state=");
    uart_puts(vp1902_slot_state_name(h.state));
    uart_put_u32(" bbox_count=", h.bbox_count, " frame_id=0x");
    uart_put_hex(h.frame_id);
    uart_put_u32(" seq=", h.seq, " flags=0x");
    uart_put_hex(h.flags);
    uart_puts(" coord=");
    uart_puts(coordModeName(g_pp_coord_mode));
    uart_puts("\r\n");

    const uint32_t show = (h.bbox_count <= VP1902_BBOX_MAX_PER_SLOT) ? h.bbox_count : VP1902_BBOX_MAX_PER_SLOT;
    const volatile uint32_t *bp = reinterpret_cast<const volatile uint32_t *>(
        static_cast<uintptr_t>(base + VP1902_OUT_SLOT_HEADER_BYTES));
    for (uint32_t i = 0u; i < show; ++i) {
        const uint32_t cid  = bp[6u * i + 0u];
        const uint32_t conf = bp[6u * i + 1u];
        const uint32_t x1   = bp[6u * i + 2u];
        const uint32_t y1   = bp[6u * i + 3u];
        const uint32_t x2   = bp[6u * i + 4u];
        const uint32_t y2   = bp[6u * i + 5u];
        uart_put_u32("  [", i, "] cls=");
        uart_puts(cid == VP1902_YOLO_LABEL_HEAD ? "HEAD(0)" : (cid == VP1902_YOLO_LABEL_PERSON ? "PERSON(1)" : "UNK"));
        uart_puts(" conf=");
        uartPutF32Fixed3(conf);
        uart_puts("(0x");
        uart_put_hex(conf);
        uart_puts(") box=(");
        uartPutF32Fixed3(x1);
        uart_puts(",");
        uartPutF32Fixed3(y1);
        uart_puts(",");
        uartPutF32Fixed3(x2);
        uart_puts(",");
        uartPutF32Fixed3(y2);
        uart_puts(")\r\n");
    }
    uart_puts("BBOX_END\r\n");
}

/* Converts non-negative IEEE-754 binary32 bits to rounded Q4 fixed-point (0 FPU, 0 soft-float). */
int32_t f32BitsToQ4(uint32_t bits)
{
    if ((bits << 1) == 0u || (bits >> 31) != 0u) return 0;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFFu) - 127;
    const uint32_t mant24 = (bits & 0x007FFFFFu) | 0x00800000u;
    const int32_t shift = exp + 4 - 23;
    if (shift >= 0) {
        return (shift < 7) ? static_cast<int32_t>(mant24 << shift) : 65535;
    }
    const uint32_t rsh = static_cast<uint32_t>(-shift);
    if (rsh >= 25u) return 0;
    return static_cast<int32_t>((mant24 + (1u << (rsh - 1u))) >> rsh);
}

/* Draws 2-px colored rectangles from the last published BBoxSlot directly onto the archived
 * 640x640 RGB888 frame at FX1_VP1902_RGB_ARCHIVE_BASE (HEAD=cyan, PERSON=lime; 0 FPU). */
void cmdDrawBbox(void)
{
    if (!g_rgb_archive_valid || !g_last_infer_valid) {
        uart_puts("DRAWBBOX_FAIL run archive on + infer 1 first\r\n");
        return;
    }
    const uint32_t slot_id = g_last_published.slot_id;
    Vp1902OutSlotHeader h{};
    if (vp1902_out_ring_read_header(&g_out_ring, slot_id, &h) != 0) {
        uart_puts("DRAWBBOX_FAIL header read error\r\n");
        return;
    }
    if (g_rgb_archive_frame != h.frame_id) {
        uart_puts("DRAWBBOX_FAIL archived frame_id mismatch (run archive on before infer 1)\r\n");
        return;
    }
    volatile uint8_t *img = reinterpret_cast<volatile uint8_t *>(
        static_cast<uintptr_t>(FX1_VP1902_RGB_ARCHIVE_BASE));
    const uint32_t base = g_out_ring.ring_bus_base + slot_id * g_out_ring.slot_stride;
    const volatile uint32_t *bp = reinterpret_cast<const volatile uint32_t *>(
        static_cast<uintptr_t>(base + VP1902_OUT_SLOT_HEADER_BYTES));
    const uint32_t n = (h.bbox_count <= VP1902_BBOX_MAX_PER_SLOT) ? h.bbox_count : VP1902_BBOX_MAX_PER_SLOT;

    auto to640 = [](int32_t v_q4, int32_t crop_q4, int32_t m_q16) -> int32_t {
        if (m_q16 <= 0) return 0;
        const int64_t num = static_cast<int64_t>(v_q4 - crop_q4) * 65536LL;
        int32_t px_q4 = static_cast<int32_t>((num + (num >= 0 ? (m_q16 / 2) : -(m_q16 / 2))) / m_q16);
        int32_t px = (px_q4 + 8) >> 4;
        if (px < 0) px = 0;
        if (px > 639) px = 639;
        return px;
    };
    auto setPx = [&](int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b) {
        if (x < 0 || x >= 640 || y < 0 || y >= 640) return;
        const uint32_t off = (static_cast<uint32_t>(y) * 640u + static_cast<uint32_t>(x)) * 3u;
        img[off + 0u] = r;
        img[off + 1u] = g;
        img[off + 2u] = b;
    };

    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t cid = bp[6u * i + 0u];
        const int32_t x1 = to640(f32BitsToQ4(bp[6u * i + 2u]), g_pp_cfg.crop_x_q4, g_pp_cfg.m_x_q16);
        const int32_t y1 = to640(f32BitsToQ4(bp[6u * i + 3u]), g_pp_cfg.crop_y_q4, g_pp_cfg.m_y_q16);
        const int32_t x2 = to640(f32BitsToQ4(bp[6u * i + 4u]), g_pp_cfg.crop_x_q4, g_pp_cfg.m_x_q16);
        const int32_t y2 = to640(f32BitsToQ4(bp[6u * i + 5u]), g_pp_cfg.crop_y_q4, g_pp_cfg.m_y_q16);
        if (x2 <= x1 || y2 <= y1) continue;
        const uint8_t r = (cid == VP1902_YOLO_LABEL_HEAD) ? 0u : 255u;
        const uint8_t g = 255u;
        const uint8_t b = (cid == VP1902_YOLO_LABEL_HEAD) ? 255u : 0u;
        for (int32_t t = 0; t < 2; ++t) {
            for (int32_t x = x1; x <= x2; ++x) {
                setPx(x, y1 + t, r, g, b);
                setPx(x, y2 - t, r, g, b);
            }
            for (int32_t y = y1; y <= y2; ++y) {
                setPx(x1 + t, y, r, g, b);
                setPx(x2 - t, y, r, g, b);
            }
        }
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    uart_puts("DRAWBBOX_OK frame_id=0x");
    uart_put_hex(h.frame_id);
    uart_put_u32(" boxes=", n, " coord=");
    uart_puts(coordModeName(g_pp_coord_mode));
    uart_puts("\r\n");
}

} // namespace

extern "C" void cmdCsiStatus(void)
{
    Vp1902MipiCsiStatus cst{};
    vp1902_csi_get_status(&cst);
    logHex("CSI_IP_VERSION", cst.ip_version);
    if (!cst.ftel_csi_present) {
        uart_puts("CSI_STATUS non-FTEL CSI IP (skipping)\r\n");
        return;
    }
    logHex("CSI_CORE_CONFIG", cst.core_config);
    logHex("CSI_CORE_STATUS", cst.core_status);
    logHex("CSI_PROTOCOL_CONFIG", cst.protocol_config);
    logHex("CSI_PHY_CONFIG", cst.phy_config);
    logHex("CSI_PHY_STATUS", cst.phy_status);
    logHex("CSI_LANE_STATUS", cst.lane_status);
    logHex("CSI_LANE_ALIGN_STATUS", cst.lane_align_status);
    logHex("CSI_STREAM_CONFIG", cst.stream_config);
    logHex("CSI_TPG_CONTROL", cst.tpg_control);
    logHex("CSI_FRAME_COUNT", cst.frame_count);
    logHex("CSI_PACKET_COUNT", cst.packet_count);
    logHex("CSI_FRAME_DROP_COUNT", cst.frame_drop_count);
    logHex("CSI_ECC_ERROR_COUNT", cst.ecc_error_count);
    logHex("CSI_CRC_ERROR_COUNT", cst.crc_error_count);
    logHex("CSI_LANE_ABORT_COUNT", cst.lane_abort_count);
    logHex("CSI_IRQ_STATUS", cst.irq_status);
    logHex("XPHY_STATUS", cst.xphy_status);
    logHex("XPHY_DLY_OUT01", cst.xphy_dly_out01);
    logHex("XPHY_DLY_OUT23", cst.xphy_dly_out23);
    uint32_t delta = 0u;
    const bool alive = vp1902_csi_check_alive(1000u, &delta);
    uart_put_u32("CSI_ALIVE=", alive ? 1u : 0u, " delta=");
    uart_put_u32("", delta, " tpg=");
    uart_put_u32("", cst.tpg_active ? 1u : 0u, " owned=");
    uart_put_u32("", cst.sensor_owned ? 1u : 0u, "\r\n");
}

bool startIspAndCsiPipeline(bool force_csi_recover, bool use_tpg)
{
    if (g_isp_ok) {
        fx1_vp1902_uart_service = nullptr;
        (void)vp1902_isp_stop(&g_isp);
        g_isp_ok = false;
    }

    const bool has_ftel_csi = vp1902_csi_is_present();
    bool run_phase2 = false;

    bool live_csi_failed = false;
    if (has_ftel_csi && !use_tpg) {
        uint32_t delta = 0u;
        bool need_recover = force_csi_recover;
        if (!need_recover) {
            if (vp1902_csi_check_alive(1000u, &delta)) {
                uart_put_u32("[CSI] FTEL CSI-2 live link OK (delta=", delta, ")\r\n");
            } else {
                uart_put_u32("[CSI] FTEL CSI-2 link unhealthy (delta=", delta, "); running 2-phase recovery...\r\n");
                need_recover = true;
            }
        }
        if (need_recover) {
            int p1 = vp1902_csi_recover_phase1_ex(/*apply_board_taps=*/true);
            if (p1 != 0) {
                uart_put_u32("[CSI] PHASE1(board_taps) FAIL rc=-", static_cast<uint32_t>(-p1),
                             "; retrying with default PDI XPHY taps...\r\n");
                p1 = vp1902_csi_recover_phase1_ex(/*apply_board_taps=*/false);
            }
            if (p1 == 0) {
                uart_puts("[CSI] PHASE1_NONCONT OK (IMX274 warm-switched to continuous standby)\r\n");
                run_phase2 = true;
            } else {
                uart_put_u32("[CSI] PHASE1_NONCONT FAIL rc=-", static_cast<uint32_t>(-p1), "\r\n");
                cmdCsiStatus();
                live_csi_failed = true;
            }
        }
    }

    const bool effective_tpg = use_tpg || live_csi_failed;
    vp1902_isp_fill_baseline_profile(&g_isp_boot_profile);
    const bool ok_3a = vp1902_isp_3a_init(&g_isp_3a, &g_isp_boot_profile, effective_tpg);
    if (ok_3a) {
        uart_put_u32("[ISP3A] IMX274 tuned IQ loaded (AWB/WB/BLC/2DNR/CNF/EE/CCM/LSC/Gamma) stats=0x",
                     g_isp_boot_profile.statistics.engines, "\r\n");
    } else {
        uart_puts("[ISP3A] WARNING tuned IQ decode failed; falling back to static CSRW baseline\r\n");
    }

    Vp1902IspPort isp_port{};
    vp1902_isp_default_port(&isp_port);
    if (ok_3a) {
        isp_port.initial_profile = &g_isp_boot_profile;
        isp_port.on_observation = isp3aObsTrampoline;
        isp_port.obs_user = nullptr;
    }
    const int isp_rc = vp1902_isp_init(&g_isp, &isp_port);
    g_isp_ok = (isp_rc == 0);
    if (g_isp_ok) {
        fx1_vp1902_uart_service = uartServiceCb;
        applyPostprocCoordMode(g_pp_coord_mode);
        Vp1902IspStatus ist{};
        vp1902_isp_get_status(&g_isp, &ist);
        uart_puts("[ISP] CH2-only 640x640 RGB888 active ver=0x");
        uart_put_hex(ist.common_ver_id);
        uart_puts(" rev=0x");
        uart_put_hex(ist.tune_rev);
        uart_puts(" @ 0x");
        uart_put_hex(FX1_VP1902_CH2_RGB_BASE);
        uart_puts(" stride=0x");
        uart_put_hex(FX1_VP1902_CH2_RGB_STRIDE);
        uart_puts("\r\n");
    } else {
        uart_put_u32("[ISP] init failed rc=-", static_cast<uint32_t>(-isp_rc), " fault=0x");
        uart_put_hex(g_isp.fault);
        uart_puts("\r\n");
        return false;
    }

    if (has_ftel_csi && effective_tpg) {
        if (live_csi_failed) {
            uart_puts("[CSI] WARNING live IMX274 link failed -> auto-fallback to CSI TPG so ISP+DDR+NPU can run\r\n");
        }
        const int trc = vp1902_csi_set_tpg(true);
        if (trc == 0) {
            uart_puts("[CSI] TPG 1920x1080 RAW10 RGGB active -> ISP CH2\r\n");
        } else {
            uart_put_u32("[CSI] TPG enable FAIL rc=-", static_cast<uint32_t>(-trc), "\r\n");
            return false;
        }
    } else if (run_phase2) {
        const int p2 = vp1902_csi_recover_phase2();
        if (p2 == 0) {
            uart_puts("[CSI] PHASE2_CONTINUOUS OK (IMX274 streaming -> ISP CH2)\r\n");
        } else {
            uart_put_u32("[CSI] PHASE2_CONTINUOUS FAIL rc=-", static_cast<uint32_t>(-p2), "\r\n");
            cmdCsiStatus();
            uart_puts("[CSI] WARNING Phase 2 failed -> auto-fallback to CSI TPG\r\n");
            (void)vp1902_csi_set_tpg(true);
            return true;
        }
    }

    if (has_ftel_csi && !effective_tpg && !run_phase2 && !force_csi_recover) {
        /* Verify ISP actually receives frames (early-exits on first frame; 1 s budget supports >= 1 FPS). */
        const uint32_t ct0 = fx1_cycles();
        const uint32_t clim = FX1_VP1902_CLOCK_HZ;
        Vp1902IspStatus chk{};
        do {
            ispPumpTrampoline();
            vp1902_isp_get_status(&g_isp, &chk);
        } while (chk.input_stream_frames == 0u && (uint32_t)(fx1_cycles() - ct0) < clim);
        if (chk.input_stream_frames == 0u) {
            uart_puts("[CSI] ISP_INPUT_FRAMES=0 after handoff; auto-running 2-phase recovery...\r\n");
            return startIspAndCsiPipeline(/*force_csi_recover=*/true, /*use_tpg=*/false);
        }
    }

    /* Boot closed-loop IMX274 AEC/AWB + dynamic IQ updates (identical to FX1_MIPI_ISP_UART). */
    if (ok_3a && !effective_tpg) {
        sensor_io_t sio{};
        sio.read = sensorMmioRead;
        sio.write = sensorMmioWrite;
        sio.cycles = sensorCyclesCb;
        sio.frame = sensorFrameCb;
        sio.service = sensorServiceCb;
        sio.cpu_hz = FX1_VP1902_CLOCK_HZ;
        if (vp1902_isp_3a_boot_sensor(&g_isp_3a, &g_isp, &sio)) {
            /* Warmup up to 3.0 s (exits early once 3 live AEC+AWB+IQ cycles apply; adapts to low or high FPS)
             * so AWB/BLC/2DNR/CNF/EE converge before the first NPU inference frame. */
            const uint32_t wt0 = fx1_cycles();
            const uint32_t wlim = 3u * FX1_VP1902_CLOCK_HZ;
            while ((uint32_t)(fx1_cycles() - wt0) < wlim && g_isp_3a.applied < 3u) {
                ispPumpTrampoline();
                vp1902_isp_3a_worker(&g_isp_3a, &g_isp);
            }
            cmdIqStatus();
        } else {
            uart_puts("[ISP3A] WARNING IMX274 sensor boot failed\r\n");
        }
    }
    return true;
}

int main(void)
{
    uart_puts("\r\n================================================\r\n");
    uart_puts("FX1 VP1902 UNIFIED ISP -> CH2 RGB888 -> NPU APP\r\n");
    uart_puts("PDI: m_fpt_fx1_camera_board_top.pdi (BRAM_200K)\r\n");
    uart_puts("================================================\r\n");

    g_runner.reset();
    vp1902_default_memory_regions(&g_regions);
    (void)vp1902_out_ring_init(&g_out_ring, g_regions.out_base,
                               VP1902_OUT_RING_SLOT_STRIDE, nullptr, 1u, nullptr, nullptr);
    vp1902_yolo_postproc_default_port(&g_pp_port);
    vp1902_yolo_postproc_default_config(&g_pp_cfg, g_pp_coord_mode);
    g_npu_ok = g_runner.initNpu();
    vp1902_npu_dma_default_port(&g_npu_dma_port);
    g_bram_dma_ok = probeBramDmaSelfTest();
    g_bram_accel_on = g_bram_dma_ok;
    if (g_bram_accel_on) {
        g_runner.setBramBuffers(g_bram_prog_win, 8192u, g_bram_work_buf, sizeof(g_bram_work_buf));
        /* Q7 boot self-test: verify 16 KiB + 4,112 B VBANK2 -> BRAM & DDR reads before raising cap to 32 KiB. */
        const uint32_t bram_bus = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(g_bram_work_buf));
        (void)g_runner.runGvuLongReadSelfTest(bram_bus, kUpsTestScratchAddr);
    }
    g_pp_port.gvu_read_cap = g_runner.gvuReadCap();
    g_tdma_shadow_ok = probeTdmaShadowSelfTest();
    if (g_tdma_shadow_ok) {
        g_runner.setTdmaShadowEnabled(true);
    }
    g_gvu_xor_ok = probeGvuXorSelfTest();
    g_use_gvu_xor = g_gvu_xor_ok;

    /* Start live MIPI CSI-2 (auto 2-phase IMX274 recovery if stalled) + ISP CH2 stream
     * BEFORE probing preprocess so VBANK2_DIRECT is verified under real ISP ODMA DDR4 load! */
    (void)startIspAndCsiPipeline(/*force_csi_recover=*/false, /*use_tpg=*/false);

    probeFastPreprocSelfTests();
    probeUpsampleFastest();
    probePostprocSelfTest();
    uart_put_u32("[NPU] boot_ok=", g_npu_ok ? 1u : 0u, " opgen=");
    uart_put_u32("", g_runner.opgenReady() ? 1u : 0u, " bitstream=");
    uart_put_u32("", g_runner.bitstreamId(), " dfc_words=");
    uart_put_u32("", g_runner.dfcWords(), " gvu_rd=");
    uart_put_u32("", g_runner.gvuReadCap(), " bram=");
    uart_put_u32("", g_bram_dma_ok ? 1u : 0u, " tdma_sh=");
    uart_put_u32("", g_tdma_shadow_ok ? 1u : 0u, " gvu_xor=");
    uart_put_u32("", g_gvu_xor_ok ? 1u : 0u, " fnv=");
    uart_put_u32("", g_runner.computeFnv() ? 1u : 0u, " ups=");
    uart_puts(upsampleModeName(g_runner.upsampleMode()));
    uart_puts(" preproc=");
    uart_puts(preprocModeName(g_preproc_mode));
    uart_puts(" postproc=");
    uart_puts(vp1902_yolo_postproc_mode_name(g_pp_cfg.mode));
    uart_puts("\r\n");

    if (g_runner.validateAndPlan(g_regions) == 0) {
        uart_puts("[MODEL] preloaded MDP2 (CDG1 whole-graph) package detected in PL DDR4\r\n");
    }
    printModelPlan();
    printHelp();

    /* Autonomous FPGA mode: if ISP, NPU, and preloaded model in PL DDR4 0xDC000000 are all ready,
     * immediately enter continuous while(1) ISP -> LatestFrameID -> NPU -> 4-slot FIFO ring loop! */
    if (g_isp_ok && g_npu_ok && g_runner.plan().valid &&
        ((g_runner.plan().flags & VP1902_PKG_FLAG_GVU_LONG_READ) == 0u || g_runner.gvuLongReadVerified())) {
        runContinuousLoop();
    }

    char cmd[80];
    unsigned n = 0u;
    bool overflow = false;
    for (;;) {
        ispPumpTrampoline();
        vp1902_isp_3a_worker(&g_isp_3a, &g_isp);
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
                } else if (strcmp(cmd, "diag ddr") == 0) {
                    cmdDiagDdr();
                } else if (strcmp(cmd, "iq") == 0 || strcmp(cmd, "iq status") == 0) {
                    cmdIqStatus();
                } else if (strcmp(cmd, "csi status") == 0) {
                    cmdCsiStatus();
                } else if (strcmp(cmd, "csi recover") == 0) {
                    (void)startIspAndCsiPipeline(/*force_csi_recover=*/true, /*use_tpg=*/false);
                } else if (strcmp(cmd, "csi tpg on") == 0) {
                    (void)startIspAndCsiPipeline(/*force_csi_recover=*/false, /*use_tpg=*/true);
                } else if (strcmp(cmd, "csi tpg off") == 0) {
                    (void)startIspAndCsiPipeline(/*force_csi_recover=*/true, /*use_tpg=*/false);
                } else if (strncmp(cmd, "csi exp ", 8u) == 0) {
                    uint32_t shr = 0u, pgc = 0u;
                    const char *sp = cmd + 8;
                    while (*sp && *sp != ' ') ++sp;
                    if (*sp != ' ') {
                        uart_puts("CSI_EXP_FAIL usage: csi exp <shr 8..2216> <pgc 0..1957>\r\n");
                    } else {
                        char b1[16];
                        const size_t l1 = static_cast<size_t>(sp - (cmd + 8));
                        if (l1 == 0u || l1 >= sizeof(b1)) {
                            uart_puts("CSI_EXP_FAIL bad shr\r\n");
                        } else {
                            memcpy(b1, cmd + 8, l1);
                            b1[l1] = '\0';
                            if (!parseU32Dec(b1, &shr) || !parseU32Dec(sp + 1, &pgc)) {
                                uart_puts("CSI_EXP_FAIL bad numbers\r\n");
                            } else if (vp1902_csi_set_exposure(static_cast<uint16_t>(shr),
                                                               static_cast<uint16_t>(pgc), 0u) == 0) {
                                uart_put_u32("CSI_EXP_OK shr=", shr, " pgc=");
                                uart_put_u32("", pgc, "\r\n");
                            } else {
                                uart_puts("CSI_EXP_FAIL i2c or range error\r\n");
                            }
                        }
                    }
                } else if (strcmp(cmd, "prof") == 0) {
                    cmdProf();
                } else if (strcmp(cmd, "ring") == 0) {
                    cmdRingStatus();
                } else if (strcmp(cmd, "claim") == 0) {
                    cmdClaim(nullptr);
                } else if (strncmp(cmd, "claim ", 6u) == 0) {
                    cmdClaim(cmd + 6);
                } else if (strncmp(cmd, "release ", 8u) == 0) {
                    cmdRelease(cmd + 8);
                } else if (strcmp(cmd, "verify") == 0) {
                    cmdVerify();
                } else if (strcmp(cmd, "preproc npu_dfc_sauria") == 0) {
                    if (g_runner.dfcWords() < 113u || !g_runner.opgenReady() || !g_gvu_xor_ok) {
                        uart_puts("PREPROC_FAIL unavail\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_DFC_SAURIA;
                        vp1902_npu_dfc_invalidate_cache();
                        uart_puts("PREPROC_OK mode=npu_dfc_sauria c=");
                        uart_puts(dfcCModeName(g_dfc_flags));
                        uart_puts("\r\n");
                    }
                } else if (strcmp(cmd, "dfc_c ddr") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u);
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=ddr\r\n");
                } else if (strcmp(cmd, "dfc_c mini") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u) | VP1902_DFC_FLAG_MINI_C;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=mini\r\n");
                } else if (strcmp(cmd, "dfc_c mini4") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u) | VP1902_DFC_FLAG_MINI_C4;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=mini4\r\n");
                } else if (strcmp(cmd, "dfc_c oc_m32") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u) | VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=oc_m32\r\n");
                } else if (strcmp(cmd, "dfc_c oc_m4") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u) | VP1902_DFC_FLAG_ONCHIP_CONST | VP1902_DFC_FLAG_MINI_C4;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=oc_m4\r\n");
                } else if (strcmp(cmd, "dfc_c onchip") == 0) {
                    g_dfc_flags = (g_dfc_flags & 0xFFFFFF00u) | VP1902_DFC_FLAG_ONCHIP_C;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=onchip\r\n");
                } else if (strcmp(cmd, "dfc_c t512_m4") == 0) {
                    g_dfc_flags = VP1902_SAURIA_VBANK2_FULL | VP1902_DFC_FLAG_TILE512 | VP1902_DFC_FLAG_MINI_C4;
                    vp1902_npu_dfc_invalidate_cache();
                    uart_puts("DFC_C_OK mode=t512_m4\r\n");
                } else if (strcmp(cmd, "upsample stream") == 0) {
                    g_runner.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_STREAM);
                    uart_puts("UPSAMPLE_OK mode=stream\r\n");
                } else if (strcmp(cmd, "upsample bram") == 0) {
                    g_runner.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_BRAM);
                    uart_puts("UPSAMPLE_OK mode=bram\r\n");
                } else if (strcmp(cmd, "upsample sram") == 0) {
                    g_runner.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_SRAM);
                    uart_puts("UPSAMPLE_OK mode=sram\r\n");
                } else if (strcmp(cmd, "upsample split") == 0) {
                    g_runner.setUpsampleMode(CpuDirectExecutor::UPSAMPLE_SPLIT);
                    uart_puts("UPSAMPLE_OK mode=split\r\n");
                } else if (strcmp(cmd, "preproc npu_sauria_gvu") == 0) {
                    if (!g_runner.opgenReady() || !g_gvu_xor_ok) {
                        uart_puts("PREPROC_FAIL unavail\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SAURIA_GVU;
                        uart_puts("PREPROC_OK mode=npu_sauria_gvu\r\n");
                    }
                } else if (strcmp(cmd, "preproc npu_sram_gvu") == 0) {
                    if (!g_runner.opgenReady() || !g_gvu_xor_ok) {
                        uart_puts("PREPROC_FAIL unavail\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SRAM_GVU;
                        uart_puts("PREPROC_OK mode=npu_sram_gvu\r\n");
                    }
                } else if (strcmp(cmd, "preproc npu_dma") == 0) {
                    g_preproc_mode = VP1902_PREPROC_NPU_DMA;
                    uart_puts("PREPROC_OK mode=npu_dma\r\n");
                } else if (strcmp(cmd, "preproc npu_sram") == 0) {
                    if (!g_runner.opgenReady()) {
                        uart_puts("PREPROC_FAIL unavail\r\n");
                    } else {
                        g_preproc_mode = VP1902_PREPROC_NPU_SRAM;
                        uart_puts("PREPROC_OK mode=npu_sram\r\n");
                    }
                } else if (strcmp(cmd, "preproc cpu") == 0) {
                    g_preproc_mode = VP1902_PREPROC_CPU_PACKED32;
                    uart_puts("PREPROC_OK mode=cpu_packed32\r\n");
                } else if (strcmp(cmd, "postproc npu_hybrid") == 0) {
                    if (!g_npu_ok || !g_runner.opgenReady() || !g_bram_dma_ok) {
                        uart_puts("POSTPROC_FAIL unavail\r\n");
                    } else {
                        g_pp_cfg.mode = VP1902_POSTPROC_NPU_HYBRID;
                        uart_puts("POSTPROC_OK mode=npu_hybrid\r\n");
                    }
                } else if (strcmp(cmd, "postproc npu_n1_ddr") == 0) {
                    if (!g_npu_ok || !g_runner.opgenReady()) {
                        uart_puts("POSTPROC_FAIL unavail\r\n");
                    } else {
                        g_pp_cfg.mode = VP1902_POSTPROC_NPU_N1_DDR;
                        uart_puts("POSTPROC_OK mode=npu_n1_ddr\r\n");
                    }
                } else if (strcmp(cmd, "postproc cpu_bram") == 0) {
                    if (!g_npu_ok || !g_bram_dma_ok) {
                        uart_puts("POSTPROC_FAIL unavail\r\n");
                    } else {
                        g_pp_cfg.mode = VP1902_POSTPROC_CPU_BRAM;
                        uart_puts("POSTPROC_OK mode=cpu_bram\r\n");
                    }
                } else if (strcmp(cmd, "postproc cpu_only") == 0) {
                    g_pp_cfg.mode = VP1902_POSTPROC_CPU_ONLY;
                    uart_puts("POSTPROC_OK mode=cpu_only\r\n");
                } else if (strcmp(cmd, "postcoord isp") == 0) {
                    applyPostprocCoordMode(VP1902_COORD_ISP_CROP_1920X1080);
                    uart_puts("POSTCOORD_OK mode=isp\r\n");
                } else if (strcmp(cmd, "postcoord 1920") == 0) {
                    applyPostprocCoordMode(VP1902_COORD_DIRECT_1920X1080);
                    uart_puts("POSTCOORD_OK mode=1920\r\n");
                } else if (strcmp(cmd, "postcoord 640") == 0) {
                    applyPostprocCoordMode(VP1902_COORD_MODEL_640X640);
                    uart_puts("POSTCOORD_OK mode=640\r\n");
                } else if (strncmp(cmd, "postconf ", 9u) == 0) {
                    uint32_t pct = 0u;
                    if (!parseU32Dec(cmd + 9, &pct) || pct < 1u || pct > 99u) {
                        uart_puts("POSTCONF_FAIL 1..99\r\n");
                    } else {
                        g_pp_conf_pct = pct;
                        g_pp_cfg.q_min = vp1902_yolo_postproc_qmin_from_conf_pct(pct);
                        uart_put_u32("POSTCONF_OK conf=", pct, "% q_min=");
                        uart_put_u32("", static_cast<uint32_t>(g_pp_cfg.q_min), "\r\n");
                    }
                } else if (strcmp(cmd, "steplog on") == 0) {
                    g_step_log = true;
                    uart_puts("STEPLOG_OK on\r\n");
                } else if (strcmp(cmd, "steplog off") == 0) {
                    g_step_log = false;
                    uart_puts("STEPLOG_OK off\r\n");
                } else if (strcmp(cmd, "streamlog full") == 0) {
                    g_stream_log_mode = 0u;
                    uart_puts("STREAMLOG_OK full\r\n");
                } else if (strcmp(cmd, "streamlog compact") == 0) {
                    g_stream_log_mode = 1u;
                    uart_puts("STREAMLOG_OK compact\r\n");
                } else if (strcmp(cmd, "streamlog off") == 0) {
                    g_stream_log_mode = 2u;
                    uart_puts("STREAMLOG_OK off\r\n");
                } else if (strcmp(cmd, "archive on") == 0) {
                    g_archive_infer_rgb = true;
                    uart_puts("ARCHIVE_OK on\r\n");
                } else if (strcmp(cmd, "archive off") == 0) {
                    g_archive_infer_rgb = false;
                    uart_puts("ARCHIVE_OK off\r\n");
                } else if (strcmp(cmd, "drawbbox") == 0) {
                    cmdDrawBbox();
                } else if (strcmp(cmd, "bram on") == 0) {
                    if (!g_bram_dma_ok) {
                        uart_puts("BRAM_FAIL unavail\r\n");
                    } else {
                        g_bram_accel_on = true;
                        g_runner.setBramBuffers(g_bram_prog_win, 8192u, g_bram_work_buf, sizeof(g_bram_work_buf));
                        uart_puts("BRAM_OK on\r\n");
                    }
                } else if (strcmp(cmd, "bram off") == 0) {
                    g_bram_accel_on = false;
                    g_runner.setBramBuffers(nullptr, 0u, nullptr, 0u);
                    uart_puts("BRAM_OK off\r\n");
                } else if (strcmp(cmd, "xor gvu") == 0) {
                    if (!g_gvu_xor_ok) {
                        uart_puts("XOR_FAIL unavail\r\n");
                    } else {
                        g_use_gvu_xor = true;
                        uart_puts("XOR_OK mode=gvu\r\n");
                    }
                } else if (strcmp(cmd, "xor cpu") == 0) {
                    g_use_gvu_xor = false;
                    uart_puts("XOR_OK mode=cpu\r\n");
                } else if (strcmp(cmd, "fnv on") == 0) {
                    g_runner.setComputeFnv(true);
                    uart_puts("FNV_OK on\r\n");
                } else if (strcmp(cmd, "fnv off") == 0) {
                    g_runner.setComputeFnv(false);
                    uart_puts("FNV_OK off\r\n");
                } else if (strcmp(cmd, "test dma") == 0) {
                    cmdTestDma();
                } else if (strcmp(cmd, "test postproc") == 0) {
                    cmdTestPostproc();
                } else if (strcmp(cmd, "snap") == 0) {
                    cmdSnap();
                } else if (strcmp(cmd, "dump rgb") == 0) {
                    cmdDumpRgb();
                } else if (strcmp(cmd, "dump bbox") == 0) {
                    cmdDumpBbox(nullptr);
                } else if (strncmp(cmd, "dump bbox ", 10u) == 0) {
                    cmdDumpBbox(cmd + 10);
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
                            fx1_vp1902_uart_service = uartServiceCb;
                            n = 0u;
                            overflow = false;
                            continue;
                        }
                        g_isp_ok = false;
                    }
                    vp1902_csi_cleanup_on_exit();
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
