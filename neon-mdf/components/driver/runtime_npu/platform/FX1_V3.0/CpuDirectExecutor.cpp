// CpuDirectExecutor.cpp -- Firmware interpreter for CpuDirect CD_PROGRAM (0x0B)
#include "CpuDirectExecutor.h"
#include "CpuDirectCoherence.h"
#include "hal/StageRowStack.h"
#include <algorithm>
#include <cstring>

extern "C" {
#include "uart.h"
}

namespace {

// 29 core words for the closing call: 1 context, oc_tile_last=1, cin_last=1, stream=1.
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
  case CDP_HOST_FALLBACK:
    switch (b1) {
    case CD_HOST_ADD2:       return 14u;
    case CD_HOST_UPSAMPLE2X: return 6u;
    case CD_HOST_ROWSTACK:   return 13u;
    default:                 return 0u;
    }
  default:
    return 0u;
  }
}

} // namespace

void CpuDirectExecutor::boot() {
  stats_ = {};
  lut_hash_ = 0;
  cached_fill_valid_ = false;
  cd_wr32(CD_DMA + 0x04u, 0x3u, &stats_);
  cd_wr32(CD_SAURIA + 0x04u, 0x1u, &stats_);
  cd_wr32(CD_SAURIA + 0x08u, 0x1u, &stats_);

#ifdef NEON_CD_FORCE_DMA1D
  opgen_ = false;
#else
  cd_wr32(CD_DMA + 0x88u, 0x5A5A0000u, &stats_);
  const uint32_t rb = fx1_npu_mmio_read32(CD_DMA + 0x88u);
  opgen_ = (rb == 0x5A5A0000u);
  cd_wr32(CD_DMA + 0x88u, 0u, &stats_);
#endif
  uart_puts("[CpuDirect] boot: tensor DMA ");
  uart_puts(opgen_ ? "opgen\r\n" : "dma1d\r\n");
}

int CpuDirectExecutor::sauriaStart(const uint32_t *words, uint32_t keep_mask) {
  static constexpr uint16_t kBase[4] = {0x200u, 0x400u, 0x600u, 0x800u};
  static constexpr uint8_t  kCnt[4]  = {2u, 17u, 5u, 5u};
  for (int r = 0, q = 0; r < 4; ++r) {
    for (int j = 0; j < kCnt[r]; ++j) {
      cd_wr32(CD_SAURIA + kBase[r] + 4u * uint32_t(j), words[q++], &stats_);
    }
  }
  if (cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_)) return -1;
  if (stats_.starts > 0) {
    cd_wr32(CD_SAURIA, 0x00800000u, &stats_);
    ++stats_.soft_resets;
    if (cd_poll(CD_SAURIA, 0x8u, 0x8u, &stats_)) return -1;
  }
  cd_wr32(CD_SAURIA, 0x1u | ((keep_mask & 0x7u) << 17), &stats_);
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
                                 uint32_t full, uint32_t pt, uint32_t pb, uint8_t fill) {
  const uint32_t Bq = CD_DMA + 0x80u;
  const uint32_t opw = (op & 3u) | ((pt & 0xFFu) << 2) | ((pb & 0xFFu) << 10) | (uint32_t(fill) << 24);
  cd_wr32(Bq + 0x04u, opw, &stats_);
  cd_wr32(Bq + 0x08u, raddr, &stats_);
  cd_wr32(Bq + 0x0Cu, waddr, &stats_);
  cd_wr32(Bq + 0x10u, (n0 & 0xFFFFu) | ((n1 & 0xFFFFu) << 16), &stats_);
  cd_wr32(Bq + 0x14u, n2 & 0xFFFFu, &stats_);
  cd_wr32(Bq + 0x18u, 0u, &stats_);
  cd_wr32(Bq + 0x1Cu, row, &stats_);
  cd_wr32(Bq + 0x20u, uint32_t(rs0), &stats_);
  cd_wr32(Bq + 0x24u, uint32_t(ws0), &stats_);
  cd_wr32(Bq + 0x28u, uint32_t(rs1), &stats_);
  cd_wr32(Bq + 0x2Cu, uint32_t(ws1), &stats_);
  cd_wr32(Bq + 0x30u, uint32_t(rs2), &stats_);
  cd_wr32(Bq + 0x34u, uint32_t(ws2), &stats_);
  cd_wr32(Bq + 0x38u, padl, &stats_);
  cd_wr32(Bq + 0x3Cu, padr, &stats_);
  cd_wr32(Bq + 0x40u, full, &stats_);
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
  const uint32_t n0 = a[2] & 0xFFFFu, n1 = (a[2] >> 16) & 0xFFFFu;
  const uint32_t n2 = a[3] & 0xFFFFu, row_b = (a[3] >> 16) & 0xFFFFu;
  const int32_t rs1 = int32_t(a[4]), ws1 = int32_t(a[5]);
  const int32_t rs2 = int32_t(a[6]), ws2 = int32_t(a[7]);
  const uint8_t pad_l = uint8_t(a[8] & 0xFFu);
  const uint8_t pad_r = uint8_t((a[8] >> 8) & 0xFFu);
  const uint8_t pad_t = uint8_t((a[8] >> 16) & 0xFFu);
  const uint8_t pad_b = uint8_t((a[8] >> 24) & 0xFFu);
  const uint32_t full_row = a[9];

  if (opgen_) {
    return opgenDesc(2u, src_addr, dst_addr, n0, n1, n2, row_b,
                     0, 0, rs1, ws1, rs2, ws2, pad_l, pad_r, full_row, pad_t, pad_b, fill);
  }

  // Fallback for !opgen_: expand directly to 1-D DMAs to local SRAM if followed by DMA(STAGE->LOCAL).
  if (dst_sp == CDP_SPACE_STAGE && next_rec &&
      (next_rec[0] & 0xFFu) == CDP_DMA_1D &&
      ((next_rec[0] >> 8) & 0xFFu) == CDP_SPACE_STAGE &&
      ((next_rec[0] >> 16) & 0xFFu) == CDP_SPACE_LOCAL) {
    const uint32_t local_dst = next_rec[2];
    const uint32_t total_b   = next_rec[3];
    *consumed_next = true;

    if (fill == 0) {
      if (cd_dma1d(0u, local_dst, total_b, 1, &stats_)) return -1;
    } else {
      const uint32_t fill_buf = b.sp[CDP_SPACE_STAGE];
      if (!(cached_fill_valid_ && cached_fill_ == fill && total_b <= cached_fill_len_)) {
        std::memset(reinterpret_cast<void *>(fill_buf), fill, total_b);
        cd_sync(fill_buf, total_b, 1u, &stats_);
        if (coh) coh->ensureDramSized(fill_buf, total_b);
        cached_fill_ = fill;
        cached_fill_len_ = total_b;
        cached_fill_valid_ = true;
      }
      if (cd_dma1d(fill_buf, local_dst, total_b, 0, &stats_)) return -1;
    }

    uint32_t cur_s = 0, cur_d = 0, cur_len = 0;
    for (uint32_t i2 = 0; i2 < n2; ++i2) {
      for (uint32_t i1 = 0; i1 < n1; ++i1) {
        const uint32_t s = src_addr + uint32_t(int32_t(i2) * rs2 + int32_t(i1) * rs1);
        const uint32_t d = uint32_t(int32_t(i2) * ws2 + int32_t(pad_t + i1) * ws1) + pad_l;
        if (cur_len > 0 && cur_s + cur_len == s && cur_d + cur_len == d) {
          cur_len += row_b;
        } else {
          if (cur_len > 0 && cd_dma1d(cur_s, local_dst + cur_d, cur_len, 0, &stats_)) return -1;
          cur_s = s; cur_d = d; cur_len = row_b;
        }
      }
    }
    if (cur_len > 0 && cd_dma1d(cur_s, local_dst + cur_d, cur_len, 0, &stats_)) return -1;
    return 0;
  }

  return -1;
}

int CpuDirectExecutor::copy3(uint8_t src_sp, uint8_t dst_sp, const uint32_t *a, const Bases &b) {
  const uint32_t src_addr = res(src_sp, a[0], b);
  const uint32_t dst_addr = res(dst_sp, a[1], b);
  const uint32_t n0 = a[2] & 0xFFFFu, n1 = (a[2] >> 16) & 0xFFFFu;
  const uint32_t n2 = a[3] & 0xFFFFu, row_b = a[4];
  const int32_t rs0 = int32_t(a[5]), ws0 = int32_t(a[6]);
  const int32_t rs1 = int32_t(a[7]), ws1 = int32_t(a[8]);
  const int32_t rs2 = int32_t(a[9]), ws2 = int32_t(a[10]);

  if (opgen_ && src_sp != CDP_SPACE_LOCAL && dst_sp != CDP_SPACE_LOCAL) {
    return opgenDesc(0u, src_addr, dst_addr, n0, n1, n2, row_b,
                     rs0, ws0, rs1, ws1, rs2, ws2, 0u, 0u, 0u, 0u, 0u, 0u);
  }

  for (uint32_t i2 = 0; i2 < n2; ++i2) {
    for (uint32_t i1 = 0; i1 < n1; ++i1) {
      for (uint32_t i0 = 0; i0 < n0; ++i0) {
        const uint32_t s = src_addr + uint32_t(int32_t(i2) * rs2 + int32_t(i1) * rs1 + int32_t(i0) * rs0);
        const uint32_t d = dst_addr + uint32_t(int32_t(i2) * ws2 + int32_t(i1) * ws1 + int32_t(i0) * ws0);
        if (src_sp == CDP_SPACE_STAGE) {
          // Paired with skipped vbank2 -> STAGE DMA: read directly from vbank2 (0x00140000).
          const uint32_t v2_src = 0x00140000u + (s - b.sp[CDP_SPACE_STAGE]);
          if (cd_dma1d(v2_src, d, row_b, 0, &stats_)) return -1;
        } else if (src_sp != CDP_SPACE_LOCAL && dst_sp != CDP_SPACE_LOCAL) {
          // DRAM -> DRAM without opgen: bounce through vbank2 in <= 16 KiB chunks.
          uint32_t off = 0;
          while (off < row_b) {
            const uint32_t chunk = std::min<uint32_t>(16384u, row_b - off);
            if (cd_dma1d(s + off, 0x00140000u, chunk, 0, &stats_)) return -1;
            if (cd_dma1d(0x00140000u, d + off, chunk, 0, &stats_)) return -1;
            off += chunk;
          }
        } else {
          if (cd_dma1d(s, d, row_b, 0, &stats_)) return -1;
        }
      }
    }
  }
  return 0;
}

int CpuDirectExecutor::cdHostKernel(uint8_t kind, const uint32_t *a, const Bases &b,
                                    CpuDirectCoherence *coh) {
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
    if (coh) coh->ensureSysValid(b.sp[CDP_SPACE_IN0], C * H * W);
    fx1_stage_rowstack(reinterpret_cast<int8_t *>(b.sp[CDP_SPACE_ROWSTK]),
                       reinterpret_cast<const int8_t *>(b.sp[CDP_SPACE_IN0]),
                       C, H, W, pt, pl, s, rp, J, Hq, Wp, rlen, izp);
    const uint32_t rbytes = C * J * rlen;
    cd_sync(b.sp[CDP_SPACE_ROWSTK], rbytes, 1u, &stats_);
    if (coh) coh->ensureDramSized(b.sp[CDP_SPACE_ROWSTK], rbytes);
    return 0;
  }
  return -1;
}

int CpuDirectExecutor::run(const NeonCdProgramInstr &ins, const uint32_t *prog,
                           const Bases &b, CpuDirectCoherence *coh) {
  const uint32_t n_words = ins.prog_bytes / 4u;
  uint32_t i = 0;
  while (i < n_words) {
    const uint32_t h  = prog[i];
    const uint8_t  op = uint8_t(h & 0xFFu);
    const uint8_t  b1 = uint8_t((h >> 8) & 0xFFu);
    const uint8_t  b2 = uint8_t((h >> 16) & 0xFFu);
    const uint8_t  b3 = uint8_t((h >> 24) & 0xFFu);
    const uint32_t wlen = recordWordLen(h);
    if (wlen == 0 || i + wlen > n_words) {
      uart_put_u32("[CpuDirect] ERROR invalid record at word ", i, "\r\n");
      return -1;
    }
    const uint32_t *a = prog + i + 1;
    bool consumed_next = false;
    int rc = 0;

    switch (op) {
    case CDP_HEADER:
      if (a[0] != NEON_CDP_MAGIC) rc = -1;
      break;
    case CDP_SAURIA_CFG:
      rc = sauriaStart(a, b1);
      break;
    case CDP_SAURIA_WAIT:
      rc = sauriaWait();
      break;
    case CDP_SAURIA_CLOSE:
      rc = sauriaStart(kClosingWords, 0x7u);
      if (!rc) rc = sauriaWait();
      break;
    case CDP_DMA_1D:
      if (!opgen_ && b1 == CDP_SPACE_LOCAL && b2 == CDP_SPACE_STAGE &&
          (i + wlen < n_words) && ((prog[i + wlen] & 0xFFu) == CDP_COPY3) &&
          (((prog[i + wlen] >> 8) & 0xFFu) == CDP_SPACE_STAGE)) {
        // Skip vbank2 -> STAGE dump; CDP_COPY3 reads directly from vbank2 in !opgen_ mode.
      } else {
        rc = cd_dma1d(res(b1, a[0], b), res(b2, a[1], b), a[2], (b3 & 1u) != 0, &stats_);
      }
      break;
    case CDP_PAD2D: {
      const uint32_t *next_rec = (i + wlen < n_words) ? (prog + i + wlen) : nullptr;
      rc = pad2d(b1, b2, b3, a, b, next_rec, &consumed_next, coh);
      break;
    }
    case CDP_COPY3:
      rc = copy3(b1, b2, a, b);
      break;
    case CDP_GVU_LUT_RST: {
      const uint64_t lh = uint64_t(a[0]) | (uint64_t(a[1]) << 32);
      if (lut_hash_ != 0 && lut_hash_ != lh) {
        cd_wr32(CD_GVU + 0x08u, 0x1u, &stats_);
      }
      lut_hash_ = lh;
      break;
    }
    case CDP_GVU_GEMM_GO:
      cd_wr32(CD_GVU + 0x0Cu, (uint32_t(b2) << 8) | uint32_t(b1), &stats_);
      cd_wr32(CD_GVU + 0x04u, 2u, &stats_);
      cd_wr32(CD_GVU + 0x00u, 1u, &stats_);
      break;
    case CDP_GVU_WAIT:
      rc = cd_poll(CD_GVU + 0x00u, 0x2u, 0x2u, &stats_);
      cd_wr32(CD_GVU + 0x00u, 0xCu, &stats_);
      break;
    case CDP_GVU_REGS:
      for (uint8_t k = 0; k < b1; ++k) {
        cd_wr32(CD_GVU + a[2u * k], a[2u * k + 1u], &stats_);
      }
      if (b2 != 0) {
        rc = cd_poll(CD_GVU + 0x00u, 0x2u, 0x2u, &stats_);
        cd_wr32(CD_GVU + 0x00u, 0xCu, &stats_);
      }
      break;
    case CDP_HOST_FALLBACK:
      rc = cdHostKernel(b1, a, b, coh);
      break;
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
    i += wlen;
    if (consumed_next) {
      i += recordWordLen(prog[i]);
    }
  }
  return 0;
}
