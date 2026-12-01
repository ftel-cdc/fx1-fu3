// CpuDirectCoherence.cpp -- lazy VP SYNC 1/2 coherence across CPU and CpuDirect NPU boundaries
#include "CpuDirectCoherence.h"
#include <algorithm>

void CpuDirectCoherence::reset() {
  model_dirty_.clear();
  model_clean_.clear();
  max_dram_end_ = 0x80000000u;
}

void CpuDirectCoherence::insertMerged(std::vector<Interval> &v, uint32_t lo, uint32_t hi) {
  if (lo >= hi) return;
  v.push_back(Interval{lo, hi});
  std::sort(v.begin(), v.end(), [](const Interval &a, const Interval &b) {
    return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi;
  });
  size_t w = 0;
  for (size_t i = 0; i < v.size(); ++i) {
    if (w == 0 || v[w - 1].hi < v[i].lo) {
      v[w++] = v[i];
    } else if (v[i].hi > v[w - 1].hi) {
      v[w - 1].hi = v[i].hi;
    }
  }
  v.resize(w);
}

void CpuDirectCoherence::subtractRange(std::vector<Interval> &v, uint32_t lo, uint32_t hi) {
  if (lo >= hi || v.empty()) return;
  std::vector<Interval> out;
  out.reserve(v.size() + 1);
  for (const Interval &iv : v) {
    if (iv.hi <= lo || iv.lo >= hi) {
      out.push_back(iv);
    } else {
      if (iv.lo < lo) out.push_back(Interval{iv.lo, lo});
      if (iv.hi > hi) out.push_back(Interval{hi, iv.hi});
    }
  }
  v.swap(out);
}

void CpuDirectCoherence::ensureDramSized(uint32_t addr, uint32_t bytes) {
  if (addr < 0x80000000u || bytes == 0) return;
  const uint32_t end = addr + bytes;
  if (end <= max_dram_end_) return;
  const uint32_t probe_bytes = bytes < 64u ? bytes : 64u;
  const uint32_t probe_addr = end - probe_bytes;
  cd_sync(probe_addr, probe_bytes, 1u, st_);
  max_dram_end_ = end;
}

void CpuDirectCoherence::ensureModelValid(uint32_t addr, uint32_t bytes) {
  if (addr < 0x80000000u || bytes == 0) return;
  const uint32_t lo = addr, hi = addr + bytes;

  // Build list of [lo, hi) sub-ranges not already in model_clean_ or model_dirty_.
  std::vector<Interval> valid = model_clean_;
  for (const auto &d : model_dirty_) insertMerged(valid, d.lo, d.hi);

  uint32_t cur = lo;
  for (const auto &iv : valid) {
    if (iv.hi <= cur) continue;
    if (iv.lo >= hi) break;
    if (iv.lo > cur) {
      const uint32_t seg_hi = std::min(iv.lo, hi);
      cd_sync(cur, seg_hi - cur, 1u, st_);
      if (seg_hi > max_dram_end_) max_dram_end_ = seg_hi;
      insertMerged(model_clean_, cur, seg_hi);
    }
    cur = std::max(cur, std::min(iv.hi, hi));
    if (cur >= hi) break;
  }
  if (cur < hi) {
    cd_sync(cur, hi - cur, 1u, st_);
    if (hi > max_dram_end_) max_dram_end_ = hi;
    insertMerged(model_clean_, cur, hi);
  }
}

void CpuDirectCoherence::ensureConstValid(uint32_t addr, uint32_t bytes) {
  ensureModelValid(addr, bytes);
}

void CpuDirectCoherence::markModelDirty(uint32_t addr, uint32_t bytes) {
  if (addr < 0x80000000u || bytes == 0) return;
  const uint32_t lo = addr, hi = addr + bytes;
  if (hi > max_dram_end_) max_dram_end_ = hi;
  subtractRange(model_clean_, lo, hi);
  insertMerged(model_dirty_, lo, hi);
}

void CpuDirectCoherence::ensureSysValid(uint32_t addr, uint32_t bytes) {
  if (addr < 0x80000000u || bytes == 0 || model_dirty_.empty()) return;
  const uint32_t lo = addr, hi = addr + bytes;
  std::vector<Interval> to_sync;
  for (const auto &iv : model_dirty_) {
    if (iv.hi <= lo || iv.lo >= hi) continue;
    to_sync.push_back(Interval{std::max(lo, iv.lo), std::min(hi, iv.hi)});
  }
  for (const auto &s : to_sync) {
    cd_sync(s.lo, s.hi - s.lo, 2u, st_);
    subtractRange(model_dirty_, s.lo, s.hi);
    insertMerged(model_clean_, s.lo, s.hi);
  }
}

void CpuDirectCoherence::ensureSysValidForInputPtr(uint32_t ptr) {
  if (ptr < 0x80000000u || model_dirty_.empty()) return;
  std::vector<Interval> to_sync;
  bool exact_or_inside = false;
  for (const auto &iv : model_dirty_) {
    if (iv.lo <= ptr && ptr < iv.hi) {
      to_sync.push_back(Interval{ptr, iv.hi});
      exact_or_inside = true;
    }
  }
  if (!exact_or_inside) {
    // Handle view-elided Concat parent buffer whose slices live at offsets >= ptr in the same 16 MiB window.
    for (const auto &iv : model_dirty_) {
      if (iv.lo >= ptr && ((iv.lo ^ ptr) < 0x01000000u)) {
        to_sync.push_back(iv);
      }
    }
  }
  for (const auto &s : to_sync) {
    cd_sync(s.lo, s.hi - s.lo, 2u, st_);
    subtractRange(model_dirty_, s.lo, s.hi);
    insertMerged(model_clean_, s.lo, s.hi);
  }
}

void CpuDirectCoherence::markCpuDirty(uint32_t addr, uint32_t bytes) {
  if (addr < 0x80000000u || bytes == 0) return;
  const uint32_t lo = addr, hi = addr + bytes;
  subtractRange(model_clean_, lo, hi);
  subtractRange(model_dirty_, lo, hi);
}
