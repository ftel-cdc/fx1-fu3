#pragma once
// ============================================================
// VCoreKernelRegistry — kernel_id -> entry point of a compiled vector-core tile kernel
// (VCORE_LAUNCH, core/NPU_ISA.h; ABI: neon/compiled_kernel_abi.h). Filled at program start by the
// global constructors of the linked model objects (<fragment>.vcore.o). Separate from
// CompiledKernelRegistry (whole-fragment kernels, built only with FX1_WITH_COMPILED_KERNELS=1)
// because Executor dispatches VCORE_LAUNCH itself and must link in every build.
// Fixed size, no heap (usable on bare metal).
// ============================================================
#include <neon/compiled_kernel_abi.h>
#include <cstddef>
#include <cstdint>

class VCoreKernelRegistry {
public:
    static constexpr size_t kMaxKernels = 128;

    /// The process-wide table (function-local static: safe from any global constructor).
    static VCoreKernelRegistry& get() {
        static VCoreKernelRegistry instance;
        return instance;
    }

    /// Binds `id` to `fn`. false (and a message on stderr) when the table is full or `id` is
    /// already bound to different code — two objects must never share an id.
    bool add(uint32_t id, NeonVCoreKernelFn fn);

    /// Entry point of `id`, or nullptr when no linked object registered it.
    NeonVCoreKernelFn lookup(uint32_t id) const;

private:
    VCoreKernelRegistry() = default;
    struct Entry { uint32_t id; NeonVCoreKernelFn fn; };
    Entry  entries_[kMaxKernels] = {};
    size_t count_ = 0;
};
