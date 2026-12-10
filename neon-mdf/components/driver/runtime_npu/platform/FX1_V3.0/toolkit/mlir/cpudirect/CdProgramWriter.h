// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdProgramWriter.h
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "CdSauria.h"
#include "core/CpuDirectProgram.h"

namespace npu_mlir::cpudirect {

struct CopyRun {
  uint32_t src_off;
  uint32_t dst_off;
  uint32_t len;
};

struct Copy3Desc {
  uint32_t s0, d0, len;
  uint32_t n0; int32_t rs0, ws0;
  uint32_t n1; int32_t rs1, ws1;
  uint32_t n2; int32_t rs2, ws2;
};

// Merge byte/row segments (src, dst, len) where both sides are contiguous.
std::vector<CopyRun> mergeCopyRuns(const std::vector<CopyRun> &segs);

// Compress sorted CopyRuns into 3-level loop descriptors (port of cd_plan.py::compress).
std::vector<Copy3Desc> compressCopyRuns(const std::vector<CopyRun> &runs, uint32_t cap = 65535);

class CdProgramWriter {
public:
  CdProgramWriter();

  // Content-addressed constant pool (64-B aligned by default).
  uint32_t putConst(const void *data, size_t n, uint32_t align = 64);
  const std::vector<uint8_t> &constArea() const { return const_; }

  void emitSauriaCfg(uint8_t keep_mask, const CoreWords &words);
  void emitSauriaWait();
  void emitSauriaClose();
  void emitDma1d(NeonCdpSpace src_sp, uint32_t src_off,
                 NeonCdpSpace dst_sp, uint32_t dst_off,
                 uint32_t btt, bool write_zero = false);
  void emitPad2d(NeonCdpSpace src_sp, uint32_t src_off,
                 NeonCdpSpace dst_sp, uint32_t dst_off,
                 uint16_t n0, uint16_t n1, uint16_t n2, uint16_t row_bytes,
                 int32_t rs1, int32_t ws1, int32_t rs2, int32_t ws2,
                 uint8_t pad_l, uint8_t pad_r, uint8_t pad_t, uint8_t pad_b,
                 uint32_t full_row, uint8_t fill);
  void emitCopy3(NeonCdpSpace src_sp, NeonCdpSpace dst_sp, const Copy3Desc &d);
  void emitUpsample(NeonCdpSpace src_sp, uint32_t src_off,
                    NeonCdpSpace dst_sp, uint32_t dst_off,
                    uint32_t c, uint32_t h, uint32_t w, uint8_t scale);
  void emitGvuLutReset(uint64_t lut_fnv1a);
  void emitGvuGemmGo(bool bypass_act, int8_t zp_out);
  void emitGvuWait();
  void emitGvuRegs(const std::vector<std::pair<uint16_t, uint32_t>> &regs, bool wait_after);
  void emitHostAdd2(uint32_t in0_off, uint32_t in1_off, uint32_t out_off, uint32_t n,
                    int32_t zpA, int32_t zpB, int32_t zpO,
                    int32_t SA, int32_t SB, int32_t SO,
                    int32_t sA, int32_t sB, int32_t sO);
  void emitHostUpsample2x(uint32_t in0_off, uint32_t out_off,
                          uint32_t c, uint32_t h, uint32_t w);
  void emitHostRowStack(uint32_t c, uint32_t h, uint32_t w,
                        uint32_t pt, uint32_t pl, uint32_t s, uint32_t rp,
                        uint32_t J, uint32_t Hq, uint32_t Wp, uint32_t len, int32_t izp);
  std::vector<uint32_t> finalize(uint8_t header_flags = 0);

private:
  std::vector<uint32_t> words_;
  std::vector<uint8_t>  const_;
  std::unordered_map<std::string, uint32_t> cache_;
};

} // namespace npu_mlir::cpudirect
