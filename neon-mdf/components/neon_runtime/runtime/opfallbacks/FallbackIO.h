#pragma once

// ============================================================
// Pointer resolution for CPU-fallback src/dst fields.
//
// Contract (core/NPU_ISA.h + runtime/binder/OperandBinder): a NON-ZERO field
// is an absolute host address (already rebased by OperandBinder or by the
// device's NPUDriver::relocateInstruction); ZERO means "this op's own
// input/output tensor" from the dispatch entry. Returns nullptr if neither is
// available — the caller must fail the op. Never substitute a device address.
// ============================================================

#include "../loader/NPUModel.h"
#include <stdint.h>

namespace neon_fb {

inline void* tensorData(const NPUModel& m, uint32_t idx) {
    return idx < m.tensors.size() ? m.tensors[idx].data : nullptr;
}

template <typename T>
inline T* srcPtr(const RuntimeOp& op, const NPUModel& m, uint64_t field) {
    return field ? reinterpret_cast<T*>(static_cast<uintptr_t>(field))
                 : static_cast<T*>(tensorData(m, op.input_tensor_idx));
}

template <typename T>
inline T* dstPtr(const RuntimeOp& op, const NPUModel& m, uint64_t field) {
    return field ? reinterpret_cast<T*>(static_cast<uintptr_t>(field))
                 : static_cast<T*>(tensorData(m, op.output_tensor_idx));
}

inline int32_t multiplyByQuantizedMultiplier(int32_t x, int32_t multiplier, int shift) {
    int64_t total_mult = static_cast<int64_t>(x) * static_cast<int64_t>(multiplier);
    int64_t nudge = total_mult >= 0 ? (1LL << 30) : (1LL - (1LL << 30));
    int64_t hi = total_mult + nudge;
    hi = hi >= 0 ? (hi >> 31) : -((-hi) >> 31);
    if (shift < 0) {
        int r = -shift;
        int64_t mask = (1LL << r) - 1;
        int64_t rem = hi & mask;
        int64_t thr = (mask >> 1) + (hi < 0 ? 1 : 0);
        hi = (hi >> r) + (rem > thr ? 1 : 0);
    } else if (shift > 0) {
        hi <<= shift;
    }
    return static_cast<int32_t>(hi);
}

} // namespace neon_fb

using neon_fb::multiplyByQuantizedMultiplier;
