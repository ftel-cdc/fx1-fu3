// CpuDirectExecutor.cpp -- Firmware interpreter for CpuDirect CD_PROGRAM (0x0B)
// Synced with Q7 protocol v8 (mandatory upsampleStream default + GVU long-read 32 KiB self-test & dfcLoad -10 guard).
#include "CpuDirectExecutor.h"
#ifndef NEON_FX1_FPGA
#include "CpuDirectCoherence.h"
#define CD_COH(call) do { if (coh) coh->call; } while (0)
#else
#define CD_COH(call) do { (void)coh; } while (0)
#endif
#include "hal/StageRowStack.h"
#include <algorithm>
#include <cstring>

extern "C" {
#include "uart.h"
}
#ifdef NEON_FX1_FPGA
#include "PostProcYolov8.h"

extern "C" __attribute__((weak)) void cd_graph_trace(uint32_t slot, uint32_t addr, uint32_t len) {
  (void)slot; (void)addr; (void)len;
}
#endif

namespace {

static constexpr uint32_t kClosingWords[29] = {
  0x0004001fu, 0x00000002u, 0x00800020u, 0x08000200u, 0x80040000u, 0x00020000u,
  0x00200008u, 0x00000080u, 0x00000000u, 0xfff80000u, 0x100fffffu, 0x50403020u,
  0x90807060u, 0xd0c0b0a0u, 0x1100f0e0u, 0x51413121u, 0x91817161u, 0xd1c1b1a1u,
  0x0001f1e1u, 0x00020020u, 0x01000084u, 0x00200010u, 0x00000000u, 0x00000020u,
  0x00200001u, 0x00040008u, 0x80010002u, 0x20004000u, 0x000e8f80u
};

static uint32_t recordWordLen(uint32_t w0) {
  const uint8_t op = uint8_t(w0 & 0xFFu);
  const uint8_t b1 = uint8_t((w0 >> 8) & 0xFFu);
  switch (op) {
  case CDP_HEADER:        return 4u;
  case CDP_SAURIA_CFG:    return 30u;
  case CDP_SAURIA_WAIT:
  case CDP_SAURIA_CLOSE:
  case CDP_GVU_GEMM_GO:
  case CDP_GVU_WAIT:
  case CDP_END:           return 1u;
  case CDP_DMA_1D:        return 4u;
  case CDP_PAD2D:         return 11u;
  case CDP_COPY3:         return 12u;
  case CDP_UPSAMPLE:      return 6u;
  case CDP_GVU_LUT_RST:   return 3u;
  case CDP_GVU_REGS:      return 1u + 2u * uint32_t(b1);
#ifdef NEON_FX1_FPGA
  case CDP_DFC_LOAD:      return (w0 >> 24) == 0u ? 1u + uint32_t(b1) + ((w0 >> 16) & 0xFFu)
                               : ((w0 >> 24) == 1u && b1 == 0u) ? 1u + 2u * ((w0 >> 16) & 0xFFu) : 0u;
  case CDP_DFC_START:
  case CDP_DFC_WAIT:      return 1u;
  case CDP_BASES:         return (b1 & 0x81u) ? 0u : 1u + uint32_t(__builtin_popcount(b1));
  case CDP_TRACE:         return 4u;
#endif
  case CDP_HOST_FALLBACK:
    switch (b1) {
    case CD_HOST_ADD2:       return 14u;
    case CD_HOST_UPSAMPLE2X: return 6u;
    case CD_HOST_ROWSTACK:   return 13u;
#ifdef NEON_FX1_FPGA
    case CD_HOST_LUT8:       return 5u;
    case CD_HOST_PP_YOLOV8:  return 6u;
#endif
    default:                 return 0u;
    }
  default:
    return 0u;
  }
}

} // namespace

#ifdef NEON_FX1_FPGA
namespace {
constexpr unsigned kWordOut4 = 28u, kBitCinLastInOut4 = 18u, kBitPreloadInOut4 = 15u;

#ifndef NEON_FPGA_GVU_SEQ_SEG
#define NEON_FPGA_GVU_SEQ_SEG CD_GVU_BANK_READ_MAX
#endif
constexpr uint32_t kGvuSeqSeg = NEON_FPGA_GVU_SEQ_SEG;
constexpr uint32_t kGvuSeqMin = 4u * kGvuSeqSeg;
static_assert(kGvuSeqSeg >= 16u && kGvuSeqSeg <= CD_GVU_BANK_READ_MAX && kGvuSeqSeg % 16u == 0u,
              "NEON_FPGA_GVU_SEQ_SEG: a multiple of 16 in [16, CD_GVU_BANK_READ_MAX]");

bool cdPreloadSafe(const uint32_t *w) {
#ifdef NEON_FPGA_FEEDERS_FIXED
  (void)w; return true;
#else
  const uint32_t incntlim = w[0] & 0x3FFFFu;
  const bool preload = (w[kWordOut4] >> kBitPreloadInOut4) & 1u;
  return !(preload && incntlim >= 3u && incntlim <= 6u);
#endif
}

bool cdCheckId(const char *what, uint32_t got, uint32_t want) {
  if (got == want) return true;
  uart_puts("[CpuDirect] identity mismatch: ");
  uart_puts(what);
  uart_put_u32(" read ", got, "");
  uart_put_u32(" want ", want, "\r\n");
  return false;
}

bool cdKindVp1902(uint32_t kind) { return kind == 0u || kind == 2u || kind == CD_KIND_LUT_DIRECT; }

uint32_t cdCheckStructure(const uint32_t *prog, uint32_t n_words) {
  bool open = false;
  uint32_t finals = 0u, opened_at = 0u;
  for (uint32_t i = 0u; i < n_words;) {
    const uint32_t w = prog[i], len = recordWordLen(w);
    const uint8_t op = uint8_t(w & 0xFFu);
    if (len == 0u || i + len > n_words) return i + 1u;
    if (op == CDP_SAURIA_CLOSE) return i + 1u;
    if (op == CDP_GVU_GEMM_GO) {
      if (open) return i + 1u;
      open = true; finals = 0u; opened_at = i;
    } else if (op == CDP_SAURIA_CFG && ((prog[i + 1u + kWordOut4] >> kBitCinLastInOut4) & 1u)) {
      if (!open || ++finals > 1u) return i + 1u;
    } else if (op == CDP_GVU_WAIT) {
      if (!open || finals != 1u) return i + 1u;
      open = false;
    } else if (op == CDP_END) {
      break;
    }
    i += len;
  }
  return open ? opened_at + 1u : 0u;
}

uint32_t cdCheckDfc(const uint32_t *prog, uint32_t n_words, uint32_t dfc_words) {
  bool loaded = false, running = false;
  uint32_t started_at = 0u;
  for (uint32_t i = 0u; i < n_words;) {
    const uint32_t w = prog[i], len = recordWordLen(w);
    const uint8_t op = uint8_t(w & 0xFFu);
    const uint32_t b1 = (w >> 8) & 0xFFu, n = (w >> 16) & 0xFFu;
    if (len == 0u || i + len > n_words) return i + 1u;
    if (op == CDP_DFC_LOAD) {
      const bool patch = (w >> 24) != 0u;
      if (patch ? !loaded : (dfc_words == 0u || n != dfc_words)) return i + 1u;
      for (uint32_t k = 0u; k < (patch ? n : b1); ++k) {
        const uint32_t e = prog[i + 1u + (patch ? 2u * k : k)];
        if ((e & 0xFFu) >= dfc_words || ((e >> 8) & 0xFFu) > CDP_SPACE_ROWSTK || (e >> 16) != 0u) return i + 1u;
      }
      loaded = true;
    } else if (op == CDP_DFC_START) {
      if (!loaded || running) return i + 1u;
      running = true; started_at = i;
    } else if (op == CDP_DFC_WAIT) {
      if (!running) return i + 1u;
      running = false;
    } else if (op == CDP_END) {
      if (running) return i + 1u;
      break;
    } else if (running) {
      return i + 1u;
    }
    i += len;
  }
  return running ? started_at + 1u : 0u;
}
} // namespace

#ifdef NEON_NPU_MMIO_EXTERN
extern "C" uint8_t *cd_host_ptr(uint32_t addr);
extern "C" uint32_t cd_bus_addr(const void *ptr);
#else
static inline uint8_t *cd_host_ptr(uint32_t addr) { return reinterpret_cast<uint8_t *>(uintptr_t(addr)); }
static inline uint32_t cd_bus_addr(const void *ptr) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ptr)); }
#endif
#endif

__attribute__((optimize("Os")))
void CpuDirectExecutor::boot() {
  stats_ = {};
  lut_hash_ = 0;
  cd_wr32(CD_DMA + 0x04u, 0x3u, &stats_);
  cd_wr32(CD_SAURIA + 0x04u, 0x1u, &stats_);
  cd_wr32(CD_SAURIA + 0x08u, 0x1u, &stats_);

#if defined(NEON_FX1_FPGA)
  boot_ok_ = cdCheckId("DFC id", fx1_npu_mmio_read32(CD_DFC) >> 24, VP1902_ID_DFC);
  boot_ok_ &= cdCheckId("DFC start", fx1_npu_mmio_read32(CD_DFC) & 1u, 0u);
  boot_ok_ &= cdCheckId("SAURIA id", fx1_npu_mmio_read32(CD_SAURIA) >> 24, VP1902_ID_SAURIA);
  boot_ok_ &= cdCheckId("SA_VERSION", fx1_npu_mmio_read32(CD_SAURIA + 0x1Cu), VP1902_SA_VERSION);
  boot_ok_ &= cdCheckId("DMA id", fx1_npu_mmio_read32(CD_DMA) >> 24, VP1902_ID_DMA);
  boot_ok_ &= cdCheckId("GVU idle (reset the board if 1)", fx1_npu_mmio_read32(CD_GVU) & 1u, 0u);
  lut_pending_ = false; gvu_active_ = false; final_in_enable_ = 0u;
  sbank_sel_ = 0u;
  dfc_running_ = false;
  bram_sramc_hits_ = 0u;
  bram_prog_refills_ = 0u;
  resetHwShadow();
  if (boot_ok_) {
    boot_ok_ = cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_) == 0;
    cd_wr32(CD_SAURIA, 0x00800000u, &stats_);
    ++stats_.soft_resets;
    boot_ok_ &= cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_) == 0;
  }
#endif
  cd_wr32(CD_DMA + 0x88u, 0x5A5A0000u, &stats_);
  const uint32_t rb = fx1_npu_mmio_read32(CD_DMA + 0x88u);
  opgen_ = (rb == 0x5A5A0000u);
  cd_wr32(CD_DMA + 0x88u, 0u, &stats_);
  uart_puts(opgen_ ? "[CpuDirect] boot: tensor DMA opgen\r\n"
                   : "[CpuDirect] ERROR boot: no Tensor Sequencer (VP model: set HAS_DMA_OPGEN=1)\r\n");
}

int CpuDirectExecutor::sauriaStart(const uint32_t *words, uint32_t keep_mask) {
  static constexpr uint16_t kBase[4] = {0x200u, 0x400u, 0x600u, 0x800u};
  static constexpr uint8_t  kCnt[4]  = {2u, 17u, 5u, 5u};
#ifdef NEON_FX1_FPGA
  for (int r = 0, q = 0; r < 4; ++r) {
    for (int j = 0; j < kCnt[r]; ++j, ++q) {
      const uint32_t v = words[q];
      if (!sauria_shadow_valid_ || sauria_shadow_[q] != v) {
        cd_wr32(CD_SAURIA + kBase[r] + 4u * uint32_t(j), v, &stats_);
        sauria_shadow_[q] = v;
      }
    }
  }
  sauria_shadow_valid_ = true;
#else
  for (int r = 0, q = 0; r < 4; ++r) {
    for (int j = 0; j < kCnt[r]; ++j) {
      cd_wr32(CD_SAURIA + kBase[r] + 4u * uint32_t(j), words[q++], &stats_);
    }
  }
#endif
  if (cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_)) return -1;
#ifdef NEON_FX1_FPGA
  if (!cdPreloadSafe(words)) {
    uart_put_u32("[CpuDirect] ERROR errata 4: preload with incntlim ", words[0] & 0x3FFFFu, " (3..6)\r\n");
    return -2;
  }
  uint32_t trig = 0u;
  if ((words[kWordOut4] >> kBitCinLastInOut4) & 1u) {
    if (!gvu_active_) { uart_puts("[CpuDirect] ERROR final-Cin launch with the GVU idle\r\n"); return -5; }
    if (++final_in_enable_ > 1u) {
      uart_puts("[CpuDirect] ERROR two output tiles in one GVU enable: program not compiled for VP1902\r\n");
      return -3;
    }
    trig = 1u << 20;
  }
#else
  if (stats_.starts > 0) {
    cd_wr32(CD_SAURIA, 0x00800000u, &stats_);
    ++stats_.soft_resets;
    if (cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_)) return -1;
  }
  const uint32_t trig = 0u;
#endif
  cd_wr32(CD_SAURIA, 0x1u | ((keep_mask & 0x7u) << 17) | trig, &stats_);
  ++stats_.starts;
  return 0;
}

int CpuDirectExecutor::sauriaWait() {
  if (cd_poll(CD_SAURIA + 0x0Cu, 0x1u, 0x1u, &stats_)) return -1;
  cd_wr32(CD_SAURIA + 0x0Cu, 0x1u, &stats_);
  return 0;
}

int CpuDirectExecutor::opgenDesc(uint32_t op, uint32_t raddr, uint32_t waddr,
                                 uint32_t n0, uint32_t n1, uint32_t n2, uint32_t row,
                                 int32_t rs0, int32_t ws0, int32_t rs1, int32_t ws1,
                                 int32_t rs2, int32_t ws2, uint32_t padl, uint32_t padr,
                                 uint32_t full, uint32_t pt, uint32_t pb, uint8_t fill,
                                 uint32_t grp, uint32_t rep0, uint32_t rep1) {
  const uint32_t Bq = CD_DMA + 0x80u;
  const uint32_t opw = ((op & 3u) == 3u)
      ? ((op & 3u) | ((rep0 & 0xFu) << 18) | ((rep1 & 0xFu) << 22))
      : ((op & 3u) | ((pt & 0xFFu) << 2) | ((pb & 0xFFu) << 10) | (uint32_t(fill) << 24));
  const uint32_t regs[16] = {
    opw, raddr, waddr,
    (n0 & 0xFFFFu) | ((n1 & 0xFFFFu) << 16),
    n2 & 0xFFFFu, grp, row,
    uint32_t(rs0), uint32_t(ws0),
    uint32_t(rs1), uint32_t(ws1),
    uint32_t(rs2), uint32_t(ws2),
    padl, padr, full
  };
#ifdef NEON_FX1_FPGA
  if (tdma_shadow_enabled_ && tdma_shadow_valid_) {
    for (uint32_t k = 0u; k < 16u; ++k) {
      if (tdma_shadow_[k] != regs[k]) {
        cd_wr32(Bq + 0x04u + 4u * k, regs[k], &stats_);
        tdma_shadow_[k] = regs[k];
      }
    }
  } else {
    for (uint32_t k = 0u; k < 16u; ++k) {
      cd_wr32(Bq + 0x04u + 4u * k, regs[k], &stats_);
      tdma_shadow_[k] = regs[k];
    }
    if (tdma_shadow_enabled_) tdma_shadow_valid_ = true;
  }
#else
  for (uint32_t k = 0u; k < 16u; ++k) {
    cd_wr32(Bq + 0x04u + 4u * k, regs[k], &stats_);
  }
#endif
  cd_wr32(Bq + 0x00u, 0x1u, &stats_);
  if (cd_poll(Bq + 0x00u, 0x4u, 0x4u, &stats_)) return -1;
  cd_wr32(Bq + 0x00u, 0x2u, &stats_);
  ++stats_.opgen_cmds;
  return 0;
}

int CpuDirectExecutor::pad2d(uint8_t src_sp, uint8_t dst_sp, uint8_t fill, const uint32_t *a,
                             const Bases &b, const uint32_t *next_rec, bool *consumed_next,
                             CpuDirectCoherence *coh) {
  const uint32_t src_addr = res(src_sp, a[0], b);
  const uint32_t dst_addr = res(dst_sp, a[1], b);
  (void)coh;
  const uint32_t n0 = a[2] & 0xFFFFu, n1 = (a[2] >> 16) & 0xFFFFu;
  const uint32_t n2 = a[3] & 0xFFFFu, row_b = (a[3] >> 16) & 0xFFFFu;
  const int32_t rs1 = int32_t(a[4]), ws1 = int32_t(a[5]);
  const int32_t rs2 = int32_t(a[6]), ws2 = int32_t(a[7]);
  const uint8_t pad_l = uint8_t(a[8] & 0xFFu);
  const uint8_t pad_r = uint8_t((a[8] >> 8) & 0xFFu);
  const uint8_t pad_t = uint8_t((a[8] >> 16) & 0xFFu);
  const uint8_t pad_b = uint8_t((a[8] >> 24) & 0xFFu);
  const uint32_t full_row = a[9];
  const uint32_t dst_span = (n2 ? (n2 - 1u) * uint32_t(ws2) : 0u) +
                            (pad_t + n1 + pad_b ? (pad_t + n1 + pad_b - 1u) * uint32_t(ws1) + full_row : 0u);

  if (cd_is_gvu_bank(src_addr)) { uart_puts("[CpuDirect] ERROR PAD2D from a GVU bank\r\n"); return -1; }
  {
    uint32_t target_dst = dst_addr;
#if defined(NEON_FX1_FPGA) && !defined(NEON_FPGA_NO_DIRECT_SRAMA)
    if (dst_sp == CDP_SPACE_STAGE && a[1] == 0u && next_rec &&
        (next_rec[0] & 0xFFu) == CDP_DMA_1D &&
        ((next_rec[0] >> 8) & 0xFFu) == CDP_SPACE_STAGE &&
        ((next_rec[0] >> 16) & 0xFFu) == CDP_SPACE_LOCAL &&
        next_rec[1] == 0u && next_rec[2] < 0x40000u && next_rec[3] >= dst_span) {
      target_dst = next_rec[2];
      *consumed_next = true;
    }
#else
    (void)next_rec; (void)consumed_next; (void)dst_span;
#endif
    if (dst_sp == CDP_SPACE_ROWSTK) CD_COH(ensureDramSized(dst_addr, dst_span));
    return opgenDesc(2u, src_addr, target_dst, n0, n1, n2, row_b,
                     0, 0, rs1, ws1, rs2, ws2, pad_l, pad_r, full_row, pad_t, pad_b, fill);
  }
}

__attribute__((optimize("Os")))
int CpuDirectExecutor::copy3(uint8_t src_sp, uint8_t dst_sp, const uint32_t *a, const Bases &b,
                             CpuDirectCoherence *coh) {
  const uint32_t src_addr = res(src_sp, a[0], b);
  const uint32_t dst_addr = res(dst_sp, a[1], b);
  (void)coh;
  const uint32_t n0 = a[2] & 0xFFFFu, n1 = (a[2] >> 16) & 0xFFFFu;
  const uint32_t n2 = a[3] & 0xFFFFu, row_b = a[4];
  const int32_t rs0 = int32_t(a[5]), ws0 = int32_t(a[6]);
  const int32_t rs1 = int32_t(a[7]), ws1 = int32_t(a[8]);
  const int32_t rs2 = int32_t(a[9]), ws2 = int32_t(a[10]);

  if (dst_sp == CDP_SPACE_ROWSTK && n0 && n1 && n2)
    CD_COH(ensureDramSized(dst_addr, (n2 - 1u) * uint32_t(ws2) + (n1 - 1u) * uint32_t(ws1) +
                                     (n0 - 1u) * uint32_t(ws0) + row_b));

  if (src_sp != CDP_SPACE_LOCAL && dst_sp != CDP_SPACE_LOCAL && !cd_is_gvu_bank(src_addr)) {
    return opgenDesc(0u, src_addr, dst_addr, n0, n1, n2, row_b,
                     rs0, ws0, rs1, ws1, rs2, ws2, 0u, 0u, 0u, 0u, 0u, 0u);
  }
#ifdef NEON_FX1_FPGA
  if (src_sp == CDP_SPACE_LOCAL && cd_is_gvu_bank(src_addr)) {
    if (gvu_active_) { uart_puts("[CpuDirect] ERROR GVU-bank COPY3 while the GVU runs\r\n"); return -8; }
    if (dst_sp != CDP_SPACE_LOCAL && row_b <= CD_GVU_READ_CAP())
      return opgenDesc(0u, src_addr, dst_addr, n0, n1, n2, row_b,
                       rs0, ws0, rs1, ws1, rs2, ws2, 0u, 0u, 0u, 0u, 0u, 0u);
  }
#endif

  for (uint32_t i2 = 0; i2 < n2; ++i2) {
    for (uint32_t i1 = 0; i1 < n1; ++i1) {
      for (uint32_t i0 = 0; i0 < n0; ++i0) {
        const uint32_t s = src_addr + uint32_t(int32_t(i2) * rs2 + int32_t(i1) * rs1 + int32_t(i0) * rs0);
        const uint32_t d = dst_addr + uint32_t(int32_t(i2) * ws2 + int32_t(i1) * ws1 + int32_t(i0) * ws0);
        if (cd_dma1d(s, d, row_b, 0, &stats_)) return -1;
      }
    }
  }
  return 0;
}

__attribute__((optimize("Os")))
int CpuDirectExecutor::upsample(uint8_t src_sp, uint8_t dst_sp, uint8_t scale, const uint32_t *a,
                                const Bases &b, CpuDirectCoherence *coh) {
  const uint32_t src_addr = res(src_sp, a[0], b);
  const uint32_t dst_addr = res(dst_sp, a[1], b);
  (void)coh;
  const uint32_t C = a[2], H = a[3], W = a[4];
  if (scale < 1u || scale > 15u || C == 0u || H == 0u || W == 0u) return -1;
  if (src_sp != CDP_SPACE_LOCAL && dst_sp != CDP_SPACE_LOCAL && !cd_is_gvu_bank(src_addr)) {
    const uint32_t ow = W * scale, oh = H * scale;
#if defined(NEON_FX1_FPGA) && !defined(NEON_FPGA_NO_UPSAMPLE_STREAM)
    // Q6 default: INT8 streaming descriptor (HW §3.5C, TDMA_OP[27:26]: 01 packed-plane with 128-B row cache when
    // ry == 1 || W <= 128, 11 per-output-row otherwise). FPGA_DEFS=-DNEON_FPGA_NO_UPSAMPLE_STREAM forces fallback;
    // setUpsampleMode() also allows runtime selection after silicon A/B benchmarking.
    if (upsample_mode_ == UPSAMPLE_STREAM &&
        C <= 0xFFFFu && H <= 0xFFFFu && W <= 0xFFFFu && uint64_t(W) * H * scale * scale <= 0xFFFFFFFFull)
      return upsampleStream(src_addr, dst_addr, C, H, W, scale, scale);
#endif
#if defined(NEON_FX1_FPGA) && !defined(NEON_FPGA_UPSAMPLE_FULL)
    if (scale > 1u && H <= 0xFFFFu && C <= 0xFFFFu) {
      const uint32_t plane_in = H * W;
      const uint32_t plane_half = H * ow;
      /* Tier 1: Zero-wait-state DATA BRAM 2x horizontal expand + strided burst vertical COPY.
       * Replaces 409,600 1-byte PL DDR4 accesses with 128-bit bursts + 32-bit BRAM ALU ops! */
      if (upsample_mode_ <= UPSAMPLE_BRAM &&
          scale == 2u && (W & 3u) == 0u && bram_work_ != nullptr && bram_work_bytes_ >= 81920u &&
          plane_in <= 26624u && plane_half <= 55296u) {
        constexpr uint32_t kInCap = 26624u;
        constexpr uint32_t kOutCap = 55296u;
        sramc_cache_[0].valid = false;
        sramc_cache_[1].valid = false;
        const uint32_t c_chunk = std::min(C, std::min(kInCap / plane_in, kOutCap / plane_half));
        const uint32_t in_bus = cd_bus_addr(bram_work_);
        const uint32_t out_bus = in_bus + kInCap;
        const uint32_t *in_w = reinterpret_cast<const uint32_t *>(bram_work_);
        uint32_t *out_w = reinterpret_cast<uint32_t *>(bram_work_ + kInCap);
        for (uint32_t c0 = 0u; c0 < C; c0 += c_chunk) {
          const uint32_t cc = std::min(c_chunk, C - c0);
          const uint32_t n_in = cc * plane_in;
          cd_wr32(CD_DMA + 0x0Cu, 0x3u, nullptr);
          if (cd_dma1d(src_addr + c0 * plane_in, in_bus, n_in, 0, &stats_)) return -1;
          fx1_npu_mmio_fence();
          const uint32_t n_words = n_in >> 2;
          for (uint32_t k = 0u; k < n_words; ++k) {
            const uint32_t v = in_w[k];
            const uint32_t b0 = v & 0xFFu;
            const uint32_t b1 = (v >> 8) & 0xFFu;
            const uint32_t b2 = (v >> 16) & 0xFFu;
            const uint32_t b3 = v >> 24;
            out_w[2u * k]      = b0 | (b0 << 8) | (b1 << 16) | (b1 << 24);
            out_w[2u * k + 1u] = b2 | (b2 << 8) | (b3 << 16) | (b3 << 24);
          }
          fx1_npu_mmio_fence();
          for (uint32_t r = 0u; r < 2u; ++r) {
            if (opgenDesc(0u, out_bus, dst_addr + (c0 * oh + r) * ow,
                          H, cc, 1u, ow,
                          int32_t(ow), int32_t(2u * ow),
                          int32_t(plane_half), int32_t(oh * ow),
                          0, 0, 0u, 0u, 0u, 0u, 0u, 0u)) return -1;
          }
        }
        return 0;
      }
      /* Tier 2: 100% on-chip NPU SRAM_A -> SRAM_B horizontal upsample + strided burst vertical COPY.
       * Eliminates all 1-byte PL DDR4 reads/writes and eliminates PL DDR4 readback for odd rows! */
      if (upsample_mode_ <= UPSAMPLE_SRAM && plane_in <= 98304u && plane_half <= 65536u) {
        const uint32_t c_chunk = std::min(C, std::min(98304u / plane_in, 65536u / plane_half));
        for (uint32_t c0 = 0u; c0 < C; c0 += c_chunk) {
          const uint32_t cc = std::min(c_chunk, C - c0);
          cd_wr32(CD_DMA + 0x0Cu, 0x3u, nullptr);
          if (cd_dma1d(src_addr + c0 * plane_in, 0x00000000u, cc * plane_in, 0, &stats_)) return -1;
          if (opgenDesc(3u, 0x00000000u, 0x00040000u, W, H, cc, W,
                        0, 0, int32_t(W), int32_t(ow), int32_t(plane_in), int32_t(plane_half),
                        0u, 0u, 0u, 0u, 0u, 0u, /*grp=*/1u, /*rep0=*/scale, /*rep1=*/1u)) return -1;
          for (uint32_t r = 0u; r < scale; ++r) {
            if (opgenDesc(0u, 0x00040000u, dst_addr + (c0 * oh + r) * ow,
                          H, cc, 1u, ow,
                          int32_t(ow), int32_t(scale * ow),
                          int32_t(plane_half), int32_t(oh * ow),
                          0, 0, 0u, 0u, 0u, 0u, 0u, 0u)) return -1;
          }
        }
        return 0;
      }
      /* Tier 3: Direct PL DDR4 split fallback when a single channel exceeds on-chip SRAM. */
      if (opgenDesc(3u, src_addr, dst_addr, W, H, C, W, 0, 0, int32_t(W), int32_t(scale * ow), int32_t(H * W),
                    int32_t(oh * ow), 0u, 0u, 0u, 0u, 0u, 0u, /*grp=*/1u, /*rep0=*/scale, /*rep1=*/1u)) return -1;
      for (uint32_t r = 1; r < scale; ++r) {
        if (opgenDesc(0u, dst_addr, dst_addr + r * ow, H, C, 1u, ow, int32_t(scale * ow), int32_t(scale * ow),
                      int32_t(oh * ow), int32_t(oh * ow), 0, 0, 0u, 0u, 0u, 0u, 0u, 0u)) return -1;
      }
      return 0;
    }
#endif
    return opgenDesc(3u, src_addr, dst_addr, W, H, C, W,
                     0, 0, int32_t(W), int32_t(ow), int32_t(H * W), int32_t(oh * ow),
                     0u, 0u, 0u, 0u, 0u, 0u, /*grp=*/1u, /*rep0=*/scale, /*rep1=*/scale);
  }
  uart_puts("[CpuDirect] ERROR UPSAMPLE needs DRAM source and destination\r\n");
  return -1;
}

#ifdef NEON_FX1_FPGA
void CpuDirectExecutor::gvuWr32(uint32_t off, uint32_t val) {
  if (((off & 3u) == 0u) && (off == 0x04u || (off >= 0x0Cu && off <= 0x40u))) {
    const uint32_t idx = off >> 2;
    const uint32_t bit = 1u << idx;
    if ((gvu_shadow_mask_ & bit) && gvu_shadow_[idx] == val) return;
    cd_wr32(CD_GVU + off, val, &stats_);
    gvu_shadow_[idx] = val;
    gvu_shadow_mask_ |= bit;
    return;
  }
  cd_wr32(CD_GVU + off, val, &stats_);
}

int CpuDirectExecutor::upsampleStream(uint32_t src, uint32_t dst, uint32_t C, uint32_t H, uint32_t W, uint32_t rx,
                                      uint32_t ry) {
  tdma_shadow_valid_ = false;
  const bool packed = (ry == 1u || W <= VP1902_UPS_ROW_CACHE);
  const uint32_t ow = W * rx, Bq = CD_DMA + 0x80u;
  cd_wr32(Bq + 0x04u, 3u | ((rx & 0xFu) << 18) | ((ry & 0xFu) << 22) | ((packed ? 1u : 3u) << 26), &stats_);
  cd_wr32(Bq + 0x08u, src, &stats_);
  cd_wr32(Bq + 0x0Cu, dst, &stats_);
  cd_wr32(Bq + 0x10u, W | (H << 16), &stats_);
  cd_wr32(Bq + 0x14u, C, &stats_);
  cd_wr32(Bq + 0x18u, 1u, &stats_);
  cd_wr32(Bq + 0x1Cu, W, &stats_);
  cd_wr32(Bq + 0x20u, packed ? W * H : W, &stats_);
  cd_wr32(Bq + 0x24u, packed ? W * H * rx * ry : ow, &stats_);
  cd_wr32(Bq + 0x28u, W, &stats_);
  cd_wr32(Bq + 0x2Cu, ow, &stats_);
  cd_wr32(Bq + 0x30u, H * W, &stats_);
  cd_wr32(Bq + 0x34u, H * ry * ow, &stats_);
  cd_wr32(Bq + 0x38u, 0u, &stats_);
  cd_wr32(Bq + 0x3Cu, 0u, &stats_);
  cd_wr32(Bq + 0x40u, 0u, &stats_);
  cd_wr32(Bq + 0x00u, 0x1u, &stats_);
  if (cd_poll(Bq + 0x00u, 0x4u, 0x4u, &stats_)) return -1;
  cd_wr32(Bq + 0x00u, 0x2u, &stats_);
  ++stats_.opgen_cmds;
  return 0;
}

// GVU-bank read cap in force (CpuDirectMmio.h CD_GVU_READ_CAP): errata 1 until gvuLongReadSelfTest passes.
uint32_t g_cd_gvu_read_max = CD_GVU_BANK_READ_MAX;

namespace {
// DFC shadow words (word i at DFC 0x010 + 4 i) that set the length of one GVU-bank read of a job:
// DF_OPCODE (0 = GEMM_FUSED), V2_BTT (RESIDUAL / MAXPOOL / LUT_DIRECT VBANK2 -> OUT repetition), GVU 0x0C (bit 7 =
// OPGEN COPY write-back of GEMM_FUSED) and OPGEN TDMA_ROW_BYTES (that write-back's segment).
constexpr uint32_t kDfcRdWord[4] = {(0xB0u - 0x10u) / 4u, (0x88u - 0x10u) / 4u, (0x124u + 0x0Cu - 0x10u) / 4u,
                                    (0xECu + 0x9Cu - 0x10u) / 4u};   // 40, 30, 72, 94
inline uint32_t dfcReadBytes(const uint32_t w[4]) {
  if (w[0] != 0u) return w[1];
  return (w[2] & 0x80u) ? w[3] : 0u;
}
} // namespace

// Q7 long GVU-bank read self-test: a 16 KiB pattern goes BRAM -> VBANK2, then 16 rounds of single DMAs
// VBANK2 -> BRAM and VBANK2 -> DDR (16 KiB at offset 0 and 4,112 B at offset 16) are compared byte for byte.
__attribute__((optimize("Os")))
uint32_t CpuDirectExecutor::gvuLongReadSelfTest(uint32_t scratch, uint32_t ddr) {
  constexpr uint32_t kN = 16384u, kV2 = 0x00140000u;
  if (fx1_npu_mmio_read32(CD_GVU) & 1u) return CD_GVU_BANK_READ_MAX;
  cd_wr32(CD_DMA + 0x04u, 0x3u, &stats_);
  uint8_t *pat = cd_host_ptr(scratch);
  for (uint32_t i = 0; i < kN; ++i) pat[i] = uint8_t((i * 73u + 11u) ^ (i >> 8));
  fx1_npu_mmio_fence();
  const uint32_t saved = g_cd_gvu_read_max;
  g_cd_gvu_read_max = VP1902_GVU_BANK_HALF;
  bool ok = cd_dma1d(scratch, kV2, kN, 0, &stats_) == 0;
  const uint32_t dst[2] = {scratch + kN, ddr};
  for (uint32_t round = 0; ok && round < 16u; ++round) {
    const uint32_t d = dst[round & 1u], off = (round & 2u) ? 16u : 0u, n = (round & 2u) ? 4112u : kN;
    if (d == 0u) continue;
    uint8_t *out = cd_host_ptr(d);
    std::memset(out, 0xA5, n);
    fx1_npu_mmio_fence();
    ok = cd_dma1d(kV2 + off, d, n, 0, &stats_) == 0;
    fx1_npu_mmio_fence();
    ok = ok && std::memcmp(out, pat + off, n) == 0;
  }
  g_cd_gvu_read_max = saved;
  return ok ? VP1902_GVU_BANK_HALF : CD_GVU_BANK_READ_MAX;
}

__attribute__((optimize("Os")))
int CpuDirectExecutor::gvuBankRead(uint32_t src, uint32_t dst, uint32_t n) {
  if (gvu_active_) { uart_puts("[CpuDirect] ERROR GVU-bank read while the GVU runs\r\n"); return -8; }
  const uint32_t n0 = n / kGvuSeqSeg, done = n0 * kGvuSeqSeg;
  if (n0 == 0u || n0 > 0xFFFFu) return cd_dma1d(src, dst, n, 0, &stats_);
  if (opgenDesc(0u, src, dst, n0, 1u, 1u, kGvuSeqSeg, int32_t(kGvuSeqSeg), int32_t(kGvuSeqSeg), 0, 0, 0, 0,
                0u, 0u, 0u, 0u, 0u, 0u)) return -1;
  return (n > done) ? cd_dma1d(src + done, dst + done, n - done, 0, &stats_) : 0;
}

int CpuDirectExecutor::dfcLoad(uint32_t n_relocs, uint32_t n, uint32_t mode, const uint32_t *a, const Bases &b) {
  // Q7 guard: refuse (-10) any DFC job whose GVU-bank read segment exceeds the verified runtime cap.
  uint32_t rd[4] = {dfc_rd_[0], dfc_rd_[1], dfc_rd_[2], dfc_rd_[3]};
  for (uint32_t q = 0; q < 4u; ++q) {
    if (mode == 0u) {
      rd[q] = kDfcRdWord[q] < n ? a[n_relocs + kDfcRdWord[q]] : 0u;
    } else {
      for (uint32_t k = 0; k < n; ++k)
        if ((a[2u * k] & 0xFFu) == kDfcRdWord[q]) rd[q] = a[2u * k + 1u];
    }
  }
  if (dfcReadBytes(rd) > CD_GVU_READ_CAP()) {
    uart_puts("[CpuDirect] ERROR DFC job reads a GVU bank in segments longer than this runtime verified\r\n");
    return -10;
  }
  for (uint32_t q = 0; q < 4u; ++q) dfc_rd_[q] = rd[q];
  if (mode != 0u) {
    for (uint32_t k = 0; k < n; ++k)
      cd_wr32(CD_DFC + 0x10u + 4u * (a[2u * k] & 0xFFu), res(uint8_t((a[2u * k] >> 8) & 0xFFu), a[2u * k + 1u], b),
              &stats_);
    return 0;
  }
  const uint32_t *img = a + n_relocs;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t v = img[i];
    for (uint32_t r = 0; r < n_relocs; ++r)
      if ((a[r] & 0xFFu) == i) v = res(uint8_t((a[r] >> 8) & 0xFFu), v, b);
    cd_wr32(CD_DFC + 0x10u + 4u * i, v, &stats_);
  }
  return 0;
}

int CpuDirectExecutor::dfcStart() {
  if (gvu_active_) { uart_puts("[CpuDirect] ERROR DFC start inside a GVU enable\r\n"); return -9; }
  cd_wr32(CD_DFC + 0x08u, 0x0u, &stats_);
  cd_wr32(CD_DFC + 0x00u, 0x2u, &stats_);
  cd_wr32(CD_DFC + 0x0Cu, 0x1u, &stats_);
  cd_wr32(CD_DFC + 0x00u, 0x1u, &stats_);
  return 0;
}

int CpuDirectExecutor::dfcWait(const GraphHooks *hooks) {
  int rc = -1;
  for (uint32_t k = 0u; k < CD_POLL_LIMIT; ++k) {
    ++stats_.polls;
    if ((fx1_npu_mmio_read32(CD_DFC + 0x00u) & 0x2u) == 0x2u) {
      rc = 0;
      break;
    }
    if ((k & 255u) == 255u) {
#if defined(__riscv)
      uart_tx_drain();
#endif
      if (hooks && hooks->on_poll) hooks->on_poll(hooks->user);
    }
  }
  cd_wr32(CD_DFC + 0x00u, 0x2u, &stats_);
  cd_wr32(CD_DFC + 0x0Cu, 0x1u, &stats_);
  cd_wr32(CD_DMA + 0x0Cu, 0x3u, &stats_);
  cd_wr32(CD_DMA + 0x80u, 0x2u, &stats_);
  cd_wr32(CD_SAURIA + 0x0Cu, 0x1u, &stats_);
  cd_wr32(CD_SAURIA + 0x00u, 0x2u, &stats_);
  cd_wr32(CD_GVU + 0x00u, 0x4u, &stats_);
  resetLutCache();
  dfc_running_ = false;
  resetHwShadow();
  if (rc) uart_puts("[CpuDirect] ERROR DFC job did not complete (reset the board)\r\n");
  return rc;
}
#endif

__attribute__((optimize("Os")))
int CpuDirectExecutor::cdHostKernel(uint8_t kind, const uint32_t *a, const Bases &b,
                                    CpuDirectCoherence *coh) {
#ifdef NEON_FX1_FPGA
  if (kind == CD_HOST_LUT8) {
    uint8_t lut[256];
    const uint8_t *t = cd_host_ptr(b.sp[CDP_SPACE_CONST] + a[3]);
    for (uint32_t k = 0u; k < 256u; ++k) lut[k] = t[k ^ 0x80u];
    const uint32_t in = b.sp[CDP_SPACE_IN0] + a[0], out = b.sp[CDP_SPACE_OUT] + a[1], n = a[2];
    if (((in | out | n) & 3u) == 0u) {
      const uint32_t *s = reinterpret_cast<const uint32_t *>(cd_host_ptr(in));
      uint32_t *d = reinterpret_cast<uint32_t *>(cd_host_ptr(out));
      for (uint32_t w = 0u; w < n / 4u; ++w) {
        const uint32_t v = s[w];
        d[w] = uint32_t(lut[v & 0xFFu]) | (uint32_t(lut[(v >> 8) & 0xFFu]) << 8) |
               (uint32_t(lut[(v >> 16) & 0xFFu]) << 16) | (uint32_t(lut[v >> 24]) << 24);
      }
    } else {
      const uint8_t *s = cd_host_ptr(in);
      uint8_t *d = cd_host_ptr(out);
      for (uint32_t i = 0u; i < n; ++i) d[i] = lut[s[i]];
    }
    return 0;
  }
#if !defined(FX1_VP1902_PROFILE_UNIFIED)
  if (kind == CD_HOST_PP_YOLOV8) {
    return pp_yolov8_run(PpYoloArgs{b.sp[CDP_SPACE_IN0] + a[0], b.sp[CDP_SPACE_IN1] + a[1],
                                    b.sp[CDP_SPACE_OUT] + a[2], b.sp[CDP_SPACE_CONST] + a[3],
                                    b.sp[CDP_SPACE_STAGE] + a[4]});
  }
#endif
#endif
  if (kind == CD_HOST_ROWSTACK) {
    const uint32_t C    = a[0];
    const uint32_t H    = a[1];
    const uint32_t W    = a[2];
    const uint32_t pt   = a[3];
    const uint32_t pl   = a[4];
    const uint32_t s    = a[5];
    const uint32_t rp   = a[6];
    const uint32_t J    = a[7];
    const uint32_t Hq   = a[8];
    const uint32_t Wp   = a[9];
    const uint32_t rlen = a[10];
    const int izp       = int(int32_t(a[11]));
    CD_COH(ensureSysValid(b.sp[CDP_SPACE_IN0], C * H * W));
    fx1_stage_rowstack(reinterpret_cast<int8_t *>(b.sp[CDP_SPACE_ROWSTK]),
                       reinterpret_cast<const int8_t *>(b.sp[CDP_SPACE_IN0]),
                       C, H, W, pt, pl, s, rp, J, Hq, Wp, rlen, izp);
    const uint32_t rbytes = C * J * rlen;
    cd_sync(b.sp[CDP_SPACE_ROWSTK], rbytes, 1u, &stats_);
    CD_COH(ensureDramSized(b.sp[CDP_SPACE_ROWSTK], rbytes));
    return 0;
  }
  return -1;
}

#ifdef NEON_FX1_FPGA
__attribute__((optimize("Os")))
int CpuDirectExecutor::validateProgram(const NeonCdProgramInstr &ins, const uint32_t *prog) const {
  if (cdKindVp1902(ins.kind) && ins.prog_bytes >= 16u && (prog[3] & 0xFFu) != VP1902_CDP_PLATFORM_ID) {
    uart_put_u32("[CpuDirect] ERROR kind ", ins.kind, " program not compiled for VP1902 (NEON_CD_PLATFORM=VP1902)\r\n");
    return -6;
  }
  if (const uint32_t bad = cdCheckStructure(prog, ins.prog_bytes / 4u)) {
    uart_put_u32("[CpuDirect] ERROR GEMM_FUSED enable structure at word ", bad - 1u,
                 " (needs exactly one final-Cin launch per GVU_GEMM_GO..GVU_WAIT, no closing call)\r\n");
    return -7;
  }
  if (const uint32_t bad = cdCheckDfc(prog, ins.prog_bytes / 4u, dfc_words_)) {
    uart_put_u32("[CpuDirect] ERROR DFC record at word ", bad - 1u, " (order, or image not of");
    uart_put_u32(" this bitstream's ", dfc_words_, " shadow words)\r\n");
    return -9;
  }
  return 0;
}
#endif

int CpuDirectExecutor::run(const NeonCdProgramInstr &ins, const uint32_t *prog,
                           const Bases &b_in, CpuDirectCoherence *coh,
                           bool skip_structure_check,
                           const GraphHooks *hooks) {
  if (!opgen_) return -9;
#ifdef NEON_FX1_FPGA
  Bases b = b_in;
  uint8_t kind = ins.kind;
  uint32_t step_idx = 0u;
  if (!boot_ok_) { uart_puts("[CpuDirect] ERROR boot identity\r\n"); return -1; }
  if (!skip_structure_check) {
    const int vrc = validateProgram(ins, prog);
    if (vrc != 0) return vrc;
  }
  for (auto &bank : sbank_cache_) for (auto &slot : bank) slot.valid = false;
  sramc_cache_[0].valid = false;
  sramc_cache_[1].valid = false;
  sramc_mru_ = 0u;
  dfc_running_ = false;
  bool bram_work_touched = false;
  const bool have_prog_win = (bram_prog_win_ != nullptr && bram_prog_words_ >= 256u);
  const uint32_t prog_bus_base = have_prog_win ? cd_bus_addr(prog) : 0u;
  const bool use_prog_win = (have_prog_win && prog_bus_base >= 0xD0000000u);
  const uint32_t prog_win_bus = use_prog_win ? cd_bus_addr(bram_prog_win_) : 0u;
  uint32_t win_start = 0u, win_end = 0u;
#else
  const Bases &b = b_in;
  (void)skip_structure_check;
  (void)hooks;
#endif
  const uint32_t n_words = ins.prog_bytes / 4u;
  uint32_t i = 0;
  while (i < n_words) {
    const uint32_t *cur = prog + i;
#ifdef NEON_FX1_FPGA
    if (use_prog_win) {
      if (!dfc_running_) {
        const uint32_t need = (n_words - i) < 256u ? (n_words - i) : 256u;
        if (i < win_start || (win_end - i) < need) {
          const uint32_t aligned_start = i & ~3u;
          const uint32_t avail = n_words - aligned_start;
          const uint32_t refill_w = avail < bram_prog_words_ ? avail : bram_prog_words_;
          if (cd_dma1d(prog_bus_base + aligned_start * 4u, prog_win_bus, refill_w * 4u, 0, nullptr) == 0) {
            fx1_npu_mmio_fence();
            win_start = aligned_start;
            win_end = aligned_start + refill_w;
            ++bram_prog_refills_;
          } else {
            win_start = 0u;
            win_end = 0u;
          }
        }
      }
      if (i >= win_start && i < win_end) {
        cur = bram_prog_win_ + (i - win_start);
      }
    }
#endif
    const uint32_t h  = cur[0];
    const uint8_t  op = uint8_t(h & 0xFFu);
    const uint8_t  b1 = uint8_t((h >> 8) & 0xFFu);
    const uint8_t  b2 = uint8_t((h >> 16) & 0xFFu);
    const uint8_t  b3 = uint8_t((h >> 24) & 0xFFu);
    const uint32_t wlen = recordWordLen(h);
    if (wlen == 0 || i + wlen > n_words) {
      uart_put_u32("[CpuDirect] ERROR invalid record at word ", i, "\r\n");
      return -1;
    }
#ifdef NEON_FX1_FPGA
    if (cur != prog + i && i + wlen > win_end) {
      cur = prog + i;
    }
#endif
    const uint32_t *a = cur + 1;
    bool consumed_next = false;
    int rc = 0;

    switch (op) {
    case CDP_HEADER:
      if (a[0] != NEON_CDP_MAGIC) rc = -1;
#ifdef NEON_FX1_FPGA
      else if (cdKindVp1902(kind) && (a[2] & 0xFFu) != VP1902_CDP_PLATFORM_ID) rc = -6;
#endif
      break;
    case CDP_SAURIA_CFG:
      rc = sauriaStart(a, b1);
      break;
    case CDP_SAURIA_WAIT:
      rc = sauriaWait();
      break;
    case CDP_SAURIA_CLOSE:
#ifdef NEON_FX1_FPGA
      break;
#else
      rc = sauriaStart(kClosingWords, 0x7u);
      if (!rc) rc = sauriaWait();
      break;
#endif
    case CDP_DMA_1D:
#ifdef NEON_FX1_FPGA
      if (kind == 0u && b1 == CDP_SPACE_CONST && b2 == CDP_SPACE_LOCAL &&
          a[1] >= 0x120000u && a[1] < 0x140000u && (b3 & 1u) == 0u && !lut_pending_) {
        break;
      }
      if (b1 == CDP_SPACE_CONST && b2 == CDP_SPACE_LOCAL &&
          a[1] >= 0x180000u && (b3 & 1u) == 0u) {
        const uint32_t s_addr = res(b1, a[0], b);
        const int slot = (a[1] == 0x180000u) ? 0 : 1;
        SbankSlot &c = sbank_cache_[sbank_sel_][slot];
        if (c.valid && c.src == s_addr && c.dst == a[1] && c.len == a[2]) {
          break;
        }
        rc = cd_dma1d(s_addr, a[1], a[2], 0, &stats_);
        if (rc == 0) c = {s_addr, a[1], a[2], true};
        break;
      }
      if (bram_work_ != nullptr && bram_work_bytes_ >= 81920u &&
          b1 == CDP_SPACE_CONST && b2 == CDP_SPACE_LOCAL &&
          a[1] >= 0x80000u && a[1] < 0x100000u && (b3 & 1u) == 0u &&
          a[2] > 0u && a[2] <= 65536u) {
        if (!bram_work_touched) {
          if (hooks && hooks->on_dfc_busy) hooks->on_dfc_busy(hooks->user, 0xFFFFFFFFu);
          bram_work_touched = true;
        }
        const uint32_t s_addr = res(b1, a[0], b);
        const uint32_t len = a[2];
        const uint32_t base_bus = cd_bus_addr(bram_work_);
        const uint32_t slot_cap = (bram_work_bytes_ >= 131072u) ? 65536u : 40960u;
        if (len <= slot_cap) {
          int hit = -1;
          for (int s = 0; s < 2; ++s) {
            if (sramc_cache_[s].valid && sramc_cache_[s].src == s_addr && sramc_cache_[s].len == len) {
              hit = s;
              break;
            }
          }
          if (hit >= 0) {
            sramc_mru_ = static_cast<uint8_t>(hit);
            ++bram_sramc_hits_;
            rc = cd_dma1d(base_bus + uint32_t(hit) * slot_cap, a[1], len, 0, &stats_);
          } else {
            const int victim = 1 - int(sramc_mru_);
            if (victim == 1 && sramc_cache_[0].valid && sramc_cache_[0].len > slot_cap) {
              sramc_cache_[0].valid = false;
            }
            const uint32_t slot_bus = base_bus + uint32_t(victim) * slot_cap;
            rc = cd_dma1d(s_addr, slot_bus, len, 0, nullptr);
            if (rc == 0) {
              sramc_cache_[victim] = {s_addr, len, true};
              sramc_mru_ = static_cast<uint8_t>(victim);
              rc = cd_dma1d(slot_bus, a[1], len, 0, &stats_);
            }
          }
        } else {
          /* 64 KiB SRAM_C on 80 KiB BRAM buffer: use full 0..len window as single slot. */
          if (sramc_cache_[0].valid && sramc_cache_[0].src == s_addr && sramc_cache_[0].len == len) {
            sramc_mru_ = 0u;
            ++bram_sramc_hits_;
            rc = cd_dma1d(base_bus, a[1], len, 0, &stats_);
          } else {
            sramc_cache_[1].valid = false;
            rc = cd_dma1d(s_addr, base_bus, len, 0, nullptr);
            if (rc == 0) {
              sramc_cache_[0] = {s_addr, len, true};
              sramc_mru_ = 0u;
              rc = cd_dma1d(base_bus, a[1], len, 0, &stats_);
            }
          }
        }
        break;
      }
#endif
#if defined(NEON_FX1_FPGA) && !defined(NEON_FPGA_NO_GVU_SEQ_READ)
      if ((b3 & 1u) == 0u && b1 == CDP_SPACE_LOCAL && b2 != CDP_SPACE_LOCAL && cd_is_gvu_bank(a[0]) && a[2] >= kGvuSeqMin &&
          CD_GVU_READ_CAP() <= CD_GVU_BANK_READ_MAX) {
        rc = gvuBankRead(a[0], res(b2, a[1], b), a[2]);
      } else
#endif
      {
        rc = cd_dma1d(res(b1, a[0], b), res(b2, a[1], b), a[2], (b3 & 1u) != 0, &stats_);
      }
      break;
    case CDP_PAD2D: {
      const uint32_t *next_rec = nullptr;
      if (i + wlen < n_words) {
#ifdef NEON_FX1_FPGA
        const uint32_t ni = i + wlen;
        next_rec = (cur != prog + i && ni + 4u <= win_end)
                     ? (bram_prog_win_ + (ni - win_start))
                     : (prog + ni);
#else
        next_rec = prog + i + wlen;
#endif
      }
      rc = pad2d(b1, b2, b3, a, b, next_rec, &consumed_next, coh);
      break;
    }
    case CDP_COPY3:
      rc = copy3(b1, b2, a, b, coh);
      break;
    case CDP_UPSAMPLE:
#ifdef NEON_FX1_FPGA
      if (upsample_mode_ == UPSAMPLE_BRAM && !bram_work_touched) {
        if (hooks && hooks->on_dfc_busy) hooks->on_dfc_busy(hooks->user, 0xFFFFFFFFu);
        bram_work_touched = true;
      }
#endif
      rc = upsample(b1, b2, b3, a, b, coh);
      break;
    case CDP_GVU_LUT_RST: {
      const uint64_t lh = uint64_t(a[0]) | (uint64_t(a[1]) << 32);
#ifdef NEON_FX1_FPGA
      if (lut_hash_ != lh) lut_pending_ = true;
#else
      if (lut_hash_ != 0 && lut_hash_ != lh) {
        cd_wr32(CD_GVU + 0x08u, 0x1u, &stats_);
      }
#endif
      lut_hash_ = lh;
      break;
    }
    case CDP_GVU_GEMM_GO:
#ifdef NEON_FX1_FPGA
      gvuWr32(0x34u, VP1902_AGU_LINEAR_DIM0);
      gvuWr32(0x38u, VP1902_AGU_LINEAR_DIM1);
      gvuWr32(0x3Cu, 0u);
      gvuWr32(0x40u, 0u);
      if (lut_pending_) { cd_wr32(CD_GVU + 0x08u, 0x1u, &stats_); lut_pending_ = false; }
      gvu_active_ = true;
      final_in_enable_ = 0u;
      gvuWr32(0x0Cu, (uint32_t(b2) << 8) | uint32_t(b1));
      gvuWr32(0x04u, 2u);
      cd_wr32(CD_GVU + 0x00u, 1u, &stats_);
      sbank_sel_ ^= 1u;
#else
      cd_wr32(CD_GVU + 0x0Cu, (uint32_t(b2) << 8) | uint32_t(b1), &stats_);
      cd_wr32(CD_GVU + 0x04u, 2u, &stats_);
      cd_wr32(CD_GVU + 0x00u, 1u, &stats_);
#endif
      break;
    case CDP_GVU_WAIT:
      rc = cd_poll(CD_GVU + 0x00u, 0x2u, 0x2u, &stats_);
      cd_wr32(CD_GVU + 0x00u, 0xCu, &stats_);
#ifdef NEON_FX1_FPGA
      gvu_active_ = false;
      sbank_sel_ ^= 1u;
#endif
      break;
    case CDP_GVU_REGS:
      for (uint8_t k = 0; k < b1; ++k) {
#ifdef NEON_FX1_FPGA
        gvuWr32(a[2u * k], a[2u * k + 1u]);
        if (a[2u * k] == 0u && (a[2u * k + 1u] & 1u)) gvu_active_ = true;
        if (a[2u * k] == 0x08u && (a[2u * k + 1u] & 1u)) lut_pending_ = false;
        if (a[2u * k] == 0u && (a[2u * k + 1u] & 0x9u)) sbank_sel_ ^= 1u;
#else
        cd_wr32(CD_GVU + a[2u * k], a[2u * k + 1u], &stats_);
#endif
      }
      if (b2 != 0) {
        rc = cd_poll(CD_GVU + 0x00u, 0x2u, 0x2u, &stats_);
        cd_wr32(CD_GVU + 0x00u, 0xCu, &stats_);
#ifdef NEON_FX1_FPGA
        gvu_active_ = false;
        sbank_sel_ ^= 1u;
#endif
      }
      break;
    case CDP_HOST_FALLBACK:
      rc = cdHostKernel(b1, a, b, coh);
      break;
#ifdef NEON_FX1_FPGA
    case CDP_DFC_LOAD:
      rc = dfcLoad(b1, b2, b3, a, b);
      break;
    case CDP_DFC_START:
      rc = dfcStart();
      if (rc == 0) dfc_running_ = true;
      break;
    case CDP_DFC_WAIT:
      if (hooks && hooks->on_dfc_busy && !bram_work_touched) {
        hooks->on_dfc_busy(hooks->user, step_idx);
      }
      rc = dfcWait(hooks);
      dfc_running_ = false;
      break;
    case CDP_BASES: {
      if (gvu_active_) { uart_puts("[CpuDirect] ERROR step boundary inside a GVU enable\r\n"); rc = -10; break; }
      uint32_t k = 0u;
      for (uint32_t s = 1u; s < 7u; ++s)
        if ((b1 >> s) & 1u) b.sp[s] = a[k++];
      kind = b2;
      if (hooks && hooks->on_step) {
        hooks->on_step(hooks->user, step_idx, kind, b1, &b);
      }
      ++step_idx;
      break;
    }
    case CDP_TRACE:
      cd_graph_trace(a[2], res(b1, a[0], b), a[1]);
      break;
#endif
    case CDP_END:
      return 0;
    default:
      rc = -1;
      break;
    }

    if (rc) {
      uart_put_u32("[CpuDirect] ERROR record ", i, "\r\n");
      return rc;
    }
#ifdef NEON_FX1_FPGA
    if (hooks && hooks->on_poll &&
        (op == CDP_SAURIA_WAIT || op == CDP_GVU_WAIT || op == CDP_COPY3 ||
         op == CDP_PAD2D || op == CDP_UPSAMPLE || (op == CDP_GVU_REGS && b2 != 0u))) {
      hooks->on_poll(hooks->user);
    }
#endif
    i += wlen;
    if (consumed_next) {
#ifdef NEON_FX1_FPGA
      const uint32_t nw = (use_prog_win && i >= win_start && i < win_end)
                            ? bram_prog_win_[i - win_start]
                            : prog[i];
      i += recordWordLen(nw);
#else
      i += recordWordLen(prog[i]);
#endif
    }
  }
  return 0;
}
