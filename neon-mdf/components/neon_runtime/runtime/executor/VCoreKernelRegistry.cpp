#include "VCoreKernelRegistry.h"
#include <cstdio>

// Same duplicate rules as CompiledKernelRegistry::add(): re-registering the same function is
// harmless (an object linked twice), a different function under the same id is an error.
bool VCoreKernelRegistry::add(uint32_t id, NeonVCoreKernelFn fn) {
    for (size_t i = 0; i < count_; ++i) {
        if (entries_[i].id != id) continue;
        if (entries_[i].fn == fn) return true;
        fprintf(stderr, "[ERROR] VCoreKernelRegistry: kernel id 0x%08x registered twice with different code\n", id);
        return false;
    }
    if (count_ == kMaxKernels) {
        fprintf(stderr, "[ERROR] VCoreKernelRegistry: more than %zu vector-core kernels\n", kMaxKernels);
        return false;
    }
    entries_[count_++] = Entry{id, fn};
    return true;
}

// Linear search: a model links a few dozen kernels at most.
NeonVCoreKernelFn VCoreKernelRegistry::lookup(uint32_t id) const {
    for (size_t i = 0; i < count_; ++i)
        if (entries_[i].id == id) return entries_[i].fn;
    return nullptr;
}

// C entry point called by the generated constructors (device/VP_FX1_C910/toolkit/C910VCoreLowering.cpp).
extern "C" void neon_register_vcore_kernel(uint64_t kernel_id, NeonVCoreKernelFn fn) {
    (void)VCoreKernelRegistry::get().add(static_cast<uint32_t>(kernel_id), fn);
}
