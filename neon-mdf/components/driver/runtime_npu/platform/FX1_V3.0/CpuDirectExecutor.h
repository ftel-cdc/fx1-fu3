// CpuDirectExecutor.h -- Firmware interpreter for CpuDirect CD_PROGRAM (0x0B)
#pragma once
#include <cstdint>
#include "core/CpuDirectProgram.h"
#include "hal/CpuDirectMmio.h"

class CpuDirectCoherence;

class CpuDirectExecutor {
public:
  struct Bases {
    uint32_t sp[7];
  };

  void boot();
  int run(const NeonCdProgramInstr &ins, const uint32_t *prog, const Bases &b,
          CpuDirectCoherence *coh);

  bool opgen() const { return opgen_; }
  uint32_t starts() const { return static_cast<uint32_t>(stats_.starts); }
  const CdMmioStats &stats() const { return stats_; }
  CdMmioStats *statsPtr() { return &stats_; }

private:
  uint32_t res(uint8_t space, uint32_t off, const Bases &b) const {
    return (space == CDP_SPACE_LOCAL) ? off : (b.sp[space] + off);
  }
  int sauriaStart(const uint32_t *words, uint32_t keep_mask);
  int sauriaWait();
  int pad2d(uint8_t src_sp, uint8_t dst_sp, uint8_t fill, const uint32_t *a,
            const Bases &b, const uint32_t *next_rec, bool *consumed_next,
            CpuDirectCoherence *coh);
  int copy3(uint8_t src_sp, uint8_t dst_sp, const uint32_t *a, const Bases &b);
  int opgenDesc(uint32_t op, uint32_t raddr, uint32_t waddr,
                uint32_t n0, uint32_t n1, uint32_t n2, uint32_t row,
                int32_t rs0, int32_t ws0, int32_t rs1, int32_t ws1,
                int32_t rs2, int32_t ws2, uint32_t padl, uint32_t padr,
                uint32_t full, uint32_t pt, uint32_t pb, uint8_t fill);
  int cdHostKernel(uint8_t kind, const uint32_t *a, const Bases &b, CpuDirectCoherence *coh);

  bool opgen_ = false;
  uint64_t lut_hash_ = 0;
  uint8_t cached_fill_ = 0;
  uint32_t cached_fill_len_ = 0;
  bool cached_fill_valid_ = false;
  CdMmioStats stats_{};
};
