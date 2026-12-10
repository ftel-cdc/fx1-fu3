#pragma once
#include "NPUGraph.h"
#include "../loader/NPUModel.h"
#include "../driver/NPUDriver.h"
#include "../../core/DeviceTarget.h"
#include "../../core/NPUComponent.h"
#include "../../analyse/MeasuredProfiler.h"
#include "../../analyse/DMAProfiler.h"

#ifdef __cplusplus
extern "C++" {

// Optional per-fragment callbacks (reporting, tracing). The NPUModel is the
// live fragment program: valid only for the duration of the callback.
class GraphObserver {
public:
    virtual ~GraphObserver() = default;
    virtual void onFragmentBegin(uint32_t /*idx*/, const GraphFragment& /*f*/, const NPUModel& /*m*/) {}
    virtual void onFragmentEnd(uint32_t /*idx*/, const GraphFragment& /*f*/, const NPUModel& /*m*/,
                               NPUDriverStatus /*st*/, const uint8_t* /*output*/, size_t /*output_bytes*/) {}
};

// Memory is ALWAYS supplied by the platform — the runtime never picks an
// address. Sizes are checked in prepare().
struct GraphRunConfig {
    uint8_t* arena         = nullptr;   // >= NPUGraph::arena_bytes      (INTERNAL tensors)
    size_t   arena_bytes   = 0;
    uint8_t* scratch       = nullptr;   // >= NPUGraph::max_scratch_bytes (shared; fragments run one at a time)
    size_t   scratch_bytes = 0;
    MeasuredProfiler* profiler     = nullptr;
    DMAProfiler*      dma_profiler = nullptr;
    GraphObserver*    observer     = nullptr;
    // Bump-allocator platforms: called around each fragment's load/unload so
    // the fragment's heap is reclaimed. Leave null on platforms with a real free().
    uintptr_t (*heap_mark)()             = nullptr;
    void      (*heap_release)(uintptr_t) = nullptr;
    // Opt-in weight release (PLAN_RUNTIME_WEIGHT_RELEASE.md). When set, run() hands every payload
    // block of the model buffer (NPUGraph::payloads) to this callback exactly once, as soon as the
    // last fragment that reads it has finished: META before fragment 0, a fragment's program
    // (weights, bias, tables) right after that fragment, a CONST after its last reader. The
    // platform owns those bytes again and may reuse or free them. `after_fragment` is the fragment
    // index, NEON_GRAPH_NO_FRAGMENT for blocks released before fragment 0; `kind` is a
    // NEON_GRAPH_PAYLOAD_* value. A graph that released payloads cannot run again: reload it.
    // Called after heap_release(), so the callback must not allocate from the runtime heap.
    void (*release_payload)(void* user, uint32_t after_fragment, uint32_t kind,
                            const uint8_t* ptr, size_t bytes) = nullptr;
    void* release_user = nullptr;
};

class GraphRunner {
public:
    GraphRunner(const NPUGraph* graph, const DeviceTarget* target,
                const NPUComponent* component, NPUDriver* driver)
        : g_(graph), target_(target), component_(component), driver_(driver) {}

    NPUDriverStatus prepare(const GraphRunConfig& cfg);

    // inputs[i] / outputs[i] follow NPUGraph::inputs / outputs order and
    // must be device-reachable memory of at least inputSize(i)/outputSize(i).
    // Inputs are not copied (zero-copy binding).
    NPUDriverStatus run(const void* const* inputs, uint32_t num_inputs,
                        void* const* outputs, uint32_t num_outputs);

    // Payload release accounting (bytes of NPUGraph::payloads not yet handed back / handed back).
    uint64_t residentPayloadBytes() const { return g_ ? g_->payload_bytes - released_bytes_ : 0; }
    uint64_t releasedPayloadBytes() const { return released_bytes_; }

private:
    uint8_t* tensorAddress(uint32_t tensor_id) const;
    NPUDriverStatus runFragment(uint32_t idx);
    void releaseGroup(uint32_t group, uint32_t after_fragment);

    const NPUGraph*     g_;
    const DeviceTarget* target_;
    const NPUComponent* component_;
    NPUDriver*          driver_;
    GraphRunConfig      cfg_{};
    bool                prepared_ = false;
    const void* const*  inputs_   = nullptr;
    void* const*        outputs_  = nullptr;
    bool                consumed_ = false;   // a run released payloads; the graph must be reloaded
    uint64_t            released_bytes_ = 0;
};

} // extern "C++"
#endif
