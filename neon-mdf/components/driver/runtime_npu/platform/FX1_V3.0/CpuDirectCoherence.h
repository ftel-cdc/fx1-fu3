// CpuDirectCoherence.h -- lazy VP SYNC 1/2 coherence across CPU and CpuDirect NPU boundaries
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
#include "hal/CpuDirectMmio.h"

class CpuDirectCoherence {
public:
  struct Interval {
    uint32_t lo;
    uint32_t hi;
  };

  void reset();
  void setStats(CdMmioStats *st) { st_ = st; }

  // Ensure [ptr, ptr+bytes) is in rich_dram (SYNC 1 for any sub-range not in model_clean U model_dirty).
  void ensureModelValid(uint32_t addr, uint32_t bytes);

  // Ensure model constant/weight range [addr, addr+bytes) is synced once to rich_dram.
  void ensureConstValid(uint32_t addr, uint32_t bytes);

  // Ensure rich_dram.size() covers up to addr+bytes without transferring large uninitialized payloads.
  void ensureDramSized(uint32_t addr, uint32_t bytes);

  // Mark [addr, addr+bytes) written by CD_PROGRAM (valid in model DRAM, stale in system RAM).
  void markModelDirty(uint32_t addr, uint32_t bytes);

  // Ensure [addr, addr+bytes) is valid in system RAM (SYNC 2 for any overlap with model_dirty).
  void ensureSysValid(uint32_t addr, uint32_t bytes);

  // Sync any model_dirty range overlapping input pointer `ptr` before a non-CD fragment runs on CPU/DFC.
  void ensureSysValidForInputPtr(uint32_t ptr);

  // Mark [addr, addr+bytes) written by CPU / DFC (valid in system RAM, stale in model DRAM).
  void markCpuDirty(uint32_t addr, uint32_t bytes);

private:
  static void insertMerged(std::vector<Interval> &v, uint32_t lo, uint32_t hi);
  static void subtractRange(std::vector<Interval> &v, uint32_t lo, uint32_t hi);

  std::vector<Interval> model_dirty_;
  std::vector<Interval> model_clean_;
  uint32_t max_dram_end_ = 0x80000000u;
  CdMmioStats *st_ = nullptr;
};
