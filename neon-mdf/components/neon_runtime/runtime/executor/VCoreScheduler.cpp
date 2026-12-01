#include "VCoreScheduler.h"
#include "VCoreKernelRegistry.h"
#include "../support/NeonLog.h"
#include <cstdlib>
#include <cstring>

#ifndef NEON_VCORE_MODE_DEFAULT
#define NEON_VCORE_MODE_DEFAULT 1   // overlap default after Step 5 verification
#endif

// Compile-time default, environment override on hosted builds only (bare-metal newlib has no
// meaningful environment).
VCoreMode defaultVCoreMode() {
    VCoreMode m = NEON_VCORE_MODE_DEFAULT ? VCoreMode::Overlap : VCoreMode::Serial;
#if defined(__linux__) || defined(__APPLE__)
    if (const char* e = std::getenv("NEON_VCORE_MODE")) {
        if (std::strcmp(e, "serial") == 0) m = VCoreMode::Serial;
        else if (std::strcmp(e, "overlap") == 0) m = VCoreMode::Overlap;
    }
#endif
    return m;
}

void VCoreScheduler::reset(const NPUModel* model) {
    model_ = model;
    head_ = count_ = 0;
    std::memset(events_, 0, sizeof(events_));
    stats_ = VCoreStats{};
    error_ = NPUDriverStatus::OK;
    bool hasLaunch = false;
    if (model)
        for (const RuntimeOp& op : model->ops)
            if (op.opcode == NeonOpcode::VCORE_LAUNCH) { hasLaunch = true; break; }
    if (hasLaunch && queue_.size() < kMaxQueued) queue_.resize(kMaxQueued);
}

NPUDriverStatus VCoreScheduler::fail(NPUDriverStatus st, const char* what, uint32_t op_index) {
    if (error_ == NPUDriverStatus::OK) {
        uart_put_u32("[VCORE] ERROR op ", op_index, ": ");
        uart_puts(what);
        uart_puts("\r\n");
        error_ = st;
    }
    return error_;
}

NPUDriverStatus VCoreScheduler::launch(const RuntimeOp& op) {
    using S = NPUDriverStatus;
    if (error_ != S::OK) return error_;
    if (!model_ || !op.instr_ptr || op.instr_size < sizeof(NeonVCoreLaunchInstr))
        return fail(S::ERROR_UNSUPPORTED_OP, "VCORE_LAUNCH record too small", op.index);

    NeonVCoreLaunchInstr L;
    std::memcpy(&L, op.instr_ptr, sizeof(L));
    if (L.num_buffers == 0 || L.num_buffers > kMaxBuffers || L.num_args > kMaxArgs ||
        op.instr_size != neon_vcore_launch_size(L.num_buffers, L.num_args))
        return fail(S::ERROR_UNSUPPORTED_OP, "malformed VCORE_LAUNCH (counts vs record size)", op.index);
    if (L.kernels_abi != 0)
        return fail(S::ERROR_UNSUPPORTED_OP, "kernels_abi != 0: no vector-core kernel library is defined", op.index);
    if (L.event_id != NEON_VCORE_NO_EVENT) {
        if (L.event_id >= NEON_VCORE_MAX_EVENTS)
            return fail(S::ERROR_UNSUPPORTED_OP, "event id >= NEON_VCORE_MAX_EVENTS", op.index);
        if (events_[L.event_id] != EventState::Idle)
            return fail(S::ERROR_UNSUPPORTED_OP, "launch on an event that was not waited yet", op.index);
    }
    NeonVCoreKernelFn fn = VCoreKernelRegistry::get().lookup(L.kernel_id);
    if (!fn) {
        uart_put_u32("[VCORE] kernel_id ", L.kernel_id, " is not registered\r\n");
        return fail(S::ERROR_UNSUPPORTED_OP, "unknown kernel: link the model's .vcore.o into the runner", op.index);
    }

    Task t{};
    t.fn = fn;
    t.op_index = op.index;
    t.event = L.event_id;
    t.num_args = L.num_args;
    const uint8_t* p = static_cast<const uint8_t*>(op.instr_ptr) + sizeof(L);
    for (uint16_t i = 0; i < L.num_buffers; ++i, p += sizeof(NeonVCoreBuffer)) {
        NeonVCoreBuffer b;
        std::memcpy(&b, p, sizeof(b));
        uint8_t* base = nullptr;
        size_t limit = 0;
        if (b.space == NEON_VCORE_SPACE_TENSOR) {
            if (b.index >= model_->tensors.size())
                return fail(S::ERROR_INVALID_ADDR, "buffer tensor index out of range", op.index);
            base = static_cast<uint8_t*>(model_->tensors[b.index].data);
            limit = model_->tensors[b.index].size_bytes;
        } else if (b.space == NEON_VCORE_SPACE_WEIGHT) {
            base = static_cast<uint8_t*>(model_->weight_buffer);
            limit = model_->weight_buffer_size;
        } else {
            return fail(S::ERROR_UNSUPPORTED_OP, "unknown buffer space", op.index);
        }
        if (!base || b.access == 0 || (b.access & ~(NEON_VCORE_ACCESS_READ | NEON_VCORE_ACCESS_WRITE)) ||
            b.byte_offset > limit || b.size_bytes > limit - b.byte_offset)
            return fail(S::ERROR_INVALID_ADDR, "buffer outside its tensor / weight section", op.index);
        t.bufs[i] = base + b.byte_offset;
    }
    if (L.num_args) std::memcpy(t.args, p, L.num_args * sizeof(int64_t));

    ++stats_.launches;
    if (L.event_id != NEON_VCORE_NO_EVENT) events_[L.event_id] = EventState::Pending;
    if (mode_ == VCoreMode::Serial) return runTask(t, /*during_hw_wait=*/false);
    if (count_ == queue_.size())
        return fail(S::ERROR_DEVICE_BUSY, "vector-core queue overflow", op.index);
    queue_[(head_ + count_) % queue_.size()] = t;
    ++count_;
    return S::OK;
}

NPUDriverStatus VCoreScheduler::runTask(const Task& t, bool during_hw_wait) {
    const int64_t rc = t.fn(t.bufs, t.num_args ? t.args : nullptr);
    ++stats_.tasks_run;
    if (during_hw_wait) ++stats_.tasks_run_during_hw_wait;
    if (rc != 0) return fail(NPUDriverStatus::ERROR_INVALID_ADDR, "vector-core kernel returned non-zero", t.op_index);
    if (t.event != NEON_VCORE_NO_EVENT) events_[t.event] = EventState::Done;
    return NPUDriverStatus::OK;
}

NPUDriverStatus VCoreScheduler::runOne(bool during_hw_wait) {
    const Task t = queue_[head_];
    head_ = (head_ + 1) % queue_.size();
    --count_;
    return runTask(t, during_hw_wait);
}

NPUDriverStatus VCoreScheduler::wait(const RuntimeOp& op) {
    using S = NPUDriverStatus;
    if (error_ != S::OK) return error_;
    if (!op.instr_ptr || op.instr_size != sizeof(NeonVCoreWaitInstr))
        return fail(S::ERROR_UNSUPPORTED_OP, "malformed VCORE_WAIT", op.index);
    NeonVCoreWaitInstr w;
    std::memcpy(&w, op.instr_ptr, sizeof(w));
    if (w.event_id >= NEON_VCORE_MAX_EVENTS || events_[w.event_id] == EventState::Idle)
        return fail(S::ERROR_UNSUPPORTED_OP, "wait on an event that was never launched (or already waited)", op.index);
    while (events_[w.event_id] == EventState::Pending) {
        if (count_ == 0) return fail(S::ERROR_UNSUPPORTED_OP, "pending event with an empty queue", op.index);
        const S st = runOne(/*during_hw_wait=*/false);
        if (st != S::OK) return st;
    }
    events_[w.event_id] = EventState::Idle;
    ++stats_.waits;
    return S::OK;
}

NPUDriverStatus VCoreScheduler::barrier(const RuntimeOp& op) {
    if (error_ != NPUDriverStatus::OK) return error_;
    if (!op.instr_ptr || op.instr_size != sizeof(NeonVCoreBarrierInstr))
        return fail(NPUDriverStatus::ERROR_UNSUPPORTED_OP, "malformed VCORE_BARRIER", op.index);
    const NPUDriverStatus st = drainAll();
    if (st == NPUDriverStatus::OK) ++stats_.barriers;
    return st;
}

NPUDriverStatus VCoreScheduler::runWhileHardwareBusy() {
    if (error_ != NPUDriverStatus::OK || mode_ == VCoreMode::Serial) return error_;
    while (count_) {
        const NPUDriverStatus st = runOne(/*during_hw_wait=*/true);
        if (st != NPUDriverStatus::OK) return st;
    }
    return NPUDriverStatus::OK;
}

NPUDriverStatus VCoreScheduler::drainAll() {
    if (error_ != NPUDriverStatus::OK) return error_;
    while (count_) {
        const NPUDriverStatus st = runOne(/*during_hw_wait=*/false);
        if (st != NPUDriverStatus::OK) return st;
    }
    for (EventState& e : events_)
        if (e == EventState::Done) e = EventState::Idle;
    return NPUDriverStatus::OK;
}
