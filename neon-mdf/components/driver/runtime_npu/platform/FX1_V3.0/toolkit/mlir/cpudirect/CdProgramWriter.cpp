// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdProgramWriter.cpp
#include "CdProgramWriter.h"
#include <algorithm>

namespace npu_mlir::cpudirect {

std::vector<CopyRun> mergeCopyRuns(const std::vector<CopyRun> &segs) {
  std::vector<CopyRun> out;
  out.reserve(segs.size());
  for (const auto &s : segs) {
    if (s.len == 0) continue;
    if (!out.empty() &&
        out.back().src_off + out.back().len == s.src_off &&
        out.back().dst_off + out.back().len == s.dst_off) {
      out.back().len += s.len;
    } else {
      out.push_back(s);
    }
  }
  return out;
}

std::vector<Copy3Desc> compressCopyRuns(const std::vector<CopyRun> &runs, uint32_t cap) {
  std::vector<Copy3Desc> out;
  const size_t N = runs.size();
  size_t i = 0;
  while (i < N) {
    const uint32_t s0 = runs[i].src_off;
    const uint32_t d0 = runs[i].dst_off;
    const uint32_t n  = runs[i].len;
    uint32_t n0 = 1;
    int32_t rs0 = 0, ws0 = 0;
    if (i + 1 < N && runs[i + 1].len == n) {
      rs0 = int32_t(runs[i + 1].src_off) - int32_t(s0);
      ws0 = int32_t(runs[i + 1].dst_off) - int32_t(d0);
      n0 = 2;
      while (i + n0 < N && n0 < cap &&
             runs[i + n0].len == n &&
             int32_t(runs[i + n0].src_off) - int32_t(runs[i + n0 - 1].src_off) == rs0 &&
             int32_t(runs[i + n0].dst_off) - int32_t(runs[i + n0 - 1].dst_off) == ws0) {
        ++n0;
      }
    }

    auto rep = [&](size_t blk, size_t start) -> std::tuple<uint32_t, int32_t, int32_t> {
      if (start + blk >= N) return {1u, 0, 0};
      const int32_t rs = int32_t(runs[start + blk].src_off) - int32_t(runs[start].src_off);
      const int32_t ws = int32_t(runs[start + blk].dst_off) - int32_t(runs[start].dst_off);
      uint32_t k = 1;
      while (k < cap && start + size_t(k + 1) * blk <= N) {
        bool ok = true;
        for (size_t t = 0; t < blk; ++t) {
          if (runs[start + size_t(k) * blk + t].len != runs[start + t].len ||
              int32_t(runs[start + size_t(k) * blk + t].src_off) - int32_t(runs[start + t].src_off) != int32_t(k) * rs ||
              int32_t(runs[start + size_t(k) * blk + t].dst_off) - int32_t(runs[start + t].dst_off) != int32_t(k) * ws) {
            ok = false;
            break;
          }
        }
        if (!ok) break;
        ++k;
      }
      return {k, rs, ws};
    };

    auto [n1, rs1, ws1] = rep(n0, i);
    auto [n2, rs2, ws2] = rep(size_t(n0) * n1, i);
    if (n1 == 1) { rs1 = 0; ws1 = 0; }
    if (n2 == 1) { rs2 = 0; ws2 = 0; }
    out.push_back(Copy3Desc{s0, d0, n, n0, rs0, ws0, n1, rs1, ws1, n2, rs2, ws2});
    i += size_t(n0) * n1 * n2;
  }
  return out;
}

static inline uint32_t pack4(uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
  return uint32_t(b0) | (uint32_t(b1) << 8) | (uint32_t(b2) << 16) | (uint32_t(b3) << 24);
}

CdProgramWriter::CdProgramWriter() {
  // Reserve 4 words for CDP_HEADER at index 0..3.
  words_.resize(4, 0u);
}

uint32_t CdProgramWriter::putConst(const void *data, size_t n, uint32_t align) {
  if (n == 0) return 0;
  std::string key(reinterpret_cast<const char *>(data), n);
  // Deduplicate only non-weight small tables (<= 16 KiB) or identical blocks
  auto it = cache_.find(key);
  if (it != cache_.end()) return it->second;
  const uint32_t a = std::max<uint32_t>(align, 4u);
  const uint32_t off = (uint32_t(const_.size()) + a - 1u) & ~(a - 1u);
  const_.resize(off + n, 0u);
  std::memcpy(const_.data() + off, data, n);
  cache_.emplace(std::move(key), off);
  return off;
}

void CdProgramWriter::emitSauriaCfg(uint8_t keep_mask, const CoreWords &words) {
  words_.push_back(pack4(CDP_SAURIA_CFG, keep_mask, 0, 0));
  for (uint32_t w : words) words_.push_back(w);
}

void CdProgramWriter::emitSauriaWait() {
  words_.push_back(pack4(CDP_SAURIA_WAIT, 0, 0, 0));
}

void CdProgramWriter::emitSauriaClose() {
  words_.push_back(pack4(CDP_SAURIA_CLOSE, 0, 0, 0));
}

void CdProgramWriter::emitDma1d(NeonCdpSpace src_sp, uint32_t src_off,
                                NeonCdpSpace dst_sp, uint32_t dst_off,
                                uint32_t btt, bool write_zero) {
  if (btt == 0) return;
  words_.push_back(pack4(CDP_DMA_1D, uint8_t(src_sp), uint8_t(dst_sp), write_zero ? 1u : 0u));
  words_.push_back(src_off);
  words_.push_back(dst_off);
  words_.push_back(btt);
}

void CdProgramWriter::emitPad2d(NeonCdpSpace src_sp, uint32_t src_off,
                                NeonCdpSpace dst_sp, uint32_t dst_off,
                                uint16_t n0, uint16_t n1, uint16_t n2, uint16_t row_bytes,
                                int32_t rs1, int32_t ws1, int32_t rs2, int32_t ws2,
                                uint8_t pad_l, uint8_t pad_r, uint8_t pad_t, uint8_t pad_b,
                                uint32_t full_row, uint8_t fill) {
  words_.push_back(pack4(CDP_PAD2D, uint8_t(src_sp), uint8_t(dst_sp), fill));
  words_.push_back(src_off);
  words_.push_back(dst_off);
  words_.push_back(uint32_t(n0) | (uint32_t(n1) << 16));
  words_.push_back(uint32_t(n2) | (uint32_t(row_bytes) << 16));
  words_.push_back(uint32_t(rs1));
  words_.push_back(uint32_t(ws1));
  words_.push_back(uint32_t(rs2));
  words_.push_back(uint32_t(ws2));
  words_.push_back(pack4(pad_l, pad_r, pad_t, pad_b));
  words_.push_back(full_row);
}

void CdProgramWriter::emitCopy3(NeonCdpSpace src_sp, NeonCdpSpace dst_sp, const Copy3Desc &d) {
  words_.push_back(pack4(CDP_COPY3, uint8_t(src_sp), uint8_t(dst_sp), 0));
  words_.push_back(d.s0);
  words_.push_back(d.d0);
  words_.push_back((d.n0 & 0xFFFFu) | ((d.n1 & 0xFFFFu) << 16));
  words_.push_back(d.n2 & 0xFFFFu);
  words_.push_back(d.len);
  words_.push_back(uint32_t(d.rs0));
  words_.push_back(uint32_t(d.ws0));
  words_.push_back(uint32_t(d.rs1));
  words_.push_back(uint32_t(d.ws1));
  words_.push_back(uint32_t(d.rs2));
  words_.push_back(uint32_t(d.ws2));
}

void CdProgramWriter::emitUpsample(NeonCdpSpace src_sp, uint32_t src_off,
                                   NeonCdpSpace dst_sp, uint32_t dst_off,
                                   uint32_t c, uint32_t h, uint32_t w, uint8_t scale) {
  words_.push_back(pack4(CDP_UPSAMPLE, uint8_t(src_sp), uint8_t(dst_sp), scale));
  words_.push_back(src_off);
  words_.push_back(dst_off);
  words_.push_back(c);
  words_.push_back(h);
  words_.push_back(w);
}

void CdProgramWriter::emitGvuLutReset(uint64_t lut_fnv1a) {
  words_.push_back(pack4(CDP_GVU_LUT_RST, 0, 0, 0));
  words_.push_back(uint32_t(lut_fnv1a & 0xFFFFFFFFull));
  words_.push_back(uint32_t(lut_fnv1a >> 32));
}

void CdProgramWriter::emitGvuGemmGo(bool bypass_act, int8_t zp_out) {
  words_.push_back(pack4(CDP_GVU_GEMM_GO, bypass_act ? 1u : 0u, uint8_t(zp_out), 0));
}

void CdProgramWriter::emitGvuWait() {
  words_.push_back(pack4(CDP_GVU_WAIT, 0, 0, 0));
}

void CdProgramWriter::emitGvuRegs(const std::vector<std::pair<uint16_t, uint32_t>> &regs,
                                  bool wait_after) {
  std::vector<std::pair<uint16_t, uint32_t>> clean;
  clean.reserve(regs.size());
  for (const auto &kv : regs) {
    if (kv.first < 0x38u) clean.push_back(kv);
  }
  words_.push_back(pack4(CDP_GVU_REGS, uint8_t(clean.size()), wait_after ? 1u : 0u, 0));
  for (const auto &kv : clean) {
    words_.push_back(uint32_t(kv.first));
    words_.push_back(kv.second);
  }
}

void CdProgramWriter::emitHostAdd2(uint32_t in0_off, uint32_t in1_off, uint32_t out_off, uint32_t n,
                                   int32_t zpA, int32_t zpB, int32_t zpO,
                                   int32_t SA, int32_t SB, int32_t SO,
                                   int32_t sA, int32_t sB, int32_t sO) {
  words_.push_back(pack4(CDP_HOST_FALLBACK, CD_HOST_ADD2, 0, 0));
  words_.push_back(in0_off);
  words_.push_back(in1_off);
  words_.push_back(out_off);
  words_.push_back(n);
  words_.push_back(uint32_t(zpA));
  words_.push_back(uint32_t(zpB));
  words_.push_back(uint32_t(zpO));
  words_.push_back(uint32_t(SA));
  words_.push_back(uint32_t(SB));
  words_.push_back(uint32_t(SO));
  words_.push_back(uint32_t(sA));
  words_.push_back(uint32_t(sB));
  words_.push_back(uint32_t(sO));
}

void CdProgramWriter::emitHostUpsample2x(uint32_t in0_off, uint32_t out_off,
                                         uint32_t c, uint32_t h, uint32_t w) {
  words_.push_back(pack4(CDP_HOST_FALLBACK, CD_HOST_UPSAMPLE2X, 0, 0));
  words_.push_back(in0_off);
  words_.push_back(out_off);
  words_.push_back(c);
  words_.push_back(h);
  words_.push_back(w);
}

void CdProgramWriter::emitHostRowStack(uint32_t c, uint32_t h, uint32_t w,
                                       uint32_t pt, uint32_t pl, uint32_t s, uint32_t rp,
                                       uint32_t J, uint32_t Hq, uint32_t Wp, uint32_t len,
                                       int32_t izp) {
  words_.push_back(pack4(CDP_HOST_FALLBACK, CD_HOST_ROWSTACK, 0, 0));
  words_.push_back(c);
  words_.push_back(h);
  words_.push_back(w);
  words_.push_back(pt);
  words_.push_back(pl);
  words_.push_back(s);
  words_.push_back(rp);
  words_.push_back(J);
  words_.push_back(Hq);
  words_.push_back(Wp);
  words_.push_back(len);
  words_.push_back(uint32_t(izp));
}

std::vector<uint32_t> CdProgramWriter::finalize(uint8_t header_flags) {
  words_.push_back(pack4(CDP_END, 0, 0, 0));
  words_[0] = pack4(CDP_HEADER, 1u, header_flags, 0u);
  words_[1] = NEON_CDP_MAGIC;
  words_[2] = uint32_t(words_.size());
  words_[3] = 0u;
  return words_;
}

} // namespace npu_mlir::cpudirect
