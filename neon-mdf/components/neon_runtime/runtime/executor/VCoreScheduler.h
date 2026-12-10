#pragma once
// ============================================================
// VCoreScheduler — runtime side of VCORE_LAUNCH / VCORE_WAIT / VCORE_BARRIER (core/NPU_ISA.h,
// ISA 1.23). One instance per Executor, i.e. per fragment run.
//
// Single host core, cooperative scheduling: "asynchronous" means a launch may be deferred and run
// while the NPU or a DMA channel is busy (between NPUDriver::trigger() and waitDone() / dmaWait()).
// Nothing runs on another thread.
//   Serial  : a launch runs to completion immediately (reference behaviour, Part I R2).
//   Overlap : a launch is queued; the queue drains FIFO, each task to completion, while the
//             hardware is busy, at VCORE_WAIT(e) until e is done, at VCORE_BARRIER, and at the end
//             of Executor::run() (no launch outlives its fragment).
// Errors are sticky: after the first failure every call returns that status.
// ============================================================
#include "../../core/NPU_ISA.h"
#include "../driver/NPUDriver.h"
#include "../loader/NPUModel.h"
#include <neon/compiled_kernel_abi.h>
#include <cstddef>
#include <cstdint>
#include <vector>

enum class VCoreMode : uint8_t { Serial = 0, Overlap = 1 };

/// Counters printed by Executor::run() and read by tests.
struct VCoreStats {
    uint32_t launches = 0;
    uint32_t tasks_run = 0;
    uint32_t tasks_run_during_hw_wait = 0;
    uint32_t waits = 0;
    uint32_t barriers = 0;
};

/// Mode of a new Executor: NEON_VCORE_MODE_DEFAULT (compile time; 0 = serial, 1 = overlap),
/// overridden by the environment variable NEON_VCORE_MODE=serial|overlap where getenv exists
/// (QEMU user mode passes the host environment to the firmware).
VCoreMode defaultVCoreMode();

class VCoreScheduler {
public:
    static constexpr size_t kMaxQueued  = 64;   // outstanding launches (overlap mode)
    static constexpr size_t kMaxBuffers = 16;   // NeonVCoreBuffer per launch
    static constexpr size_t kMaxArgs    = 16;   // int64 args per launch

    /// Start of a run: forget events, queue and stats; bind the model the launches resolve against.
    /// Allocates the queue (once per Executor) only when the model contains a VCORE_LAUNCH, so
    /// models without vector-core ops pay nothing.
    void reset(const NPUModel* model);

    void setMode(VCoreMode m) { mode_ = m; }
    VCoreMode mode() const { return mode_; }

    /// VCORE_LAUNCH: decode and validate the record, resolve every buffer to a host pointer
    /// (bounds-checked), then run the kernel now (serial) or enqueue it (overlap).
    NPUDriverStatus launch(const RuntimeOp& op);

    /// VCORE_WAIT: run queued tasks until the event is signalled, then consume the event.
    NPUDriverStatus wait(const RuntimeOp& op);

    /// VCORE_BARRIER: run every queued task and consume every signalled event.
    NPUDriverStatus barrier(const RuntimeOp& op);

    /// Executor hook between trigger() and waitDone() / dmaWait(): in overlap mode run every queued
    /// task while the hardware works. No-op in serial mode or with an empty queue.
    NPUDriverStatus runWhileHardwareBusy();

    /// End of Executor::run(): implicit barrier.
    NPUDriverStatus drainAll();

    const VCoreStats& stats() const { return stats_; }

private:
    struct Task {
        NeonVCoreKernelFn fn;
        uint32_t op_index;
        uint16_t event;
        uint16_t num_args;
        void*    bufs[kMaxBuffers];
        int64_t  args[kMaxArgs];
    };
    enum class EventState : uint8_t { Idle = 0, Pending, Done };

    /// Records the first error (with a log line naming the op) and returns the sticky status.
    NPUDriverStatus fail(NPUDriverStatus st, const char* what, uint32_t op_index);
    /// Calls one kernel and signals its event.
    NPUDriverStatus runTask(const Task& t, bool during_hw_wait);
    /// Pops the queue head and runs it.
    NPUDriverStatus runOne(bool during_hw_wait);

    const NPUModel*   model_ = nullptr;
    VCoreMode         mode_  = VCoreMode::Serial;
    std::vector<Task> queue_;               // ring buffer, size kMaxQueued once allocated
    size_t            head_  = 0;
    size_t            count_ = 0;
    EventState        events_[NEON_VCORE_MAX_EVENTS] = {};
    VCoreStats        stats_;
    NPUDriverStatus   error_ = NPUDriverStatus::OK;
};
