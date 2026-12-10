#pragma once

// ============================================================
// NEON STUDIO — NPU GRAPH
// In-memory view of a graph container (or of a single-program .nsm wrapped as
// a 1-fragment graph). Fragment programs are NOT parsed here: GraphRunner
// loads each one on demand with ModelLoader::loadFromMemory so peak heap is
// one fragment, not the whole model.
// ============================================================

#include "../../core/NPU_ISA.h"

#ifdef __cplusplus
extern "C++" {

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Arena placement granularity (runtime choice, not on disk).
#define NEON_GRAPH_ARENA_ALIGN 64u

struct GraphTensor {
    uint64_t size_bytes    = 0;
    uint32_t producer      = NEON_GRAPH_NO_TENSOR;
    uint32_t last_consumer = 0;
    uint8_t  kind          = NEON_GRAPH_TENSOR_INTERNAL;
    uint64_t arena_offset  = 0;     // INTERNAL only; set by ArenaPlanner
    uint32_t alias_of      = NEON_GRAPH_NO_TENSOR;   // ALIAS only: parent tensor (never itself an ALIAS)
    uint64_t alias_offset  = 0;                      // ALIAS only: byte offset inside the parent
    const uint8_t* data    = nullptr;   // CONST only: points into the container buffer
};

struct GraphFragment {
    const uint8_t* nsm           = nullptr;   // points into the caller's (possibly ROM) buffer
    size_t         nsm_size      = 0;
    uint32_t       output_tensor = NEON_GRAPH_NO_TENSOR;
    uint32_t       num_inputs    = 0;
    uint32_t       input_tensors[NEON_GRAPH_MAX_FRAG_INPUTS];
    uint32_t       source_index  = 0;
    size_t         scratch_bytes = 0;         // NeonFileHeader::scratch_buffer_size

    GraphFragment() {
        for (uint32_t k = 0; k < NEON_GRAPH_MAX_FRAG_INPUTS; ++k)
            input_tensors[k] = NEON_GRAPH_NO_TENSOR;
    }
};

// Payload blocks of the model buffer (runtime choice, not on disk). Built by PayloadPlan at load.
#define NEON_GRAPH_PAYLOAD_META    0u           // header + tables + I/O lists: copied into NPUGraph at load
#define NEON_GRAPH_PAYLOAD_PROGRAM 1u           // one fragment .nsm: instructions, weights, bias, multipliers, LUTs
#define NEON_GRAPH_PAYLOAD_CONST   2u           // CONST tensor data
#define NEON_GRAPH_NO_FRAGMENT     0xFFFFFFFFu  // GraphPayload::last_reader of a block that is dead after load

struct GraphPayload {
    uint64_t offset      = 0;                        // from the start of the model buffer
    uint64_t size        = 0;                        // padded to NEON_GRAPH_ALIGN, clamped to the file
    uint32_t last_reader = NEON_GRAPH_NO_FRAGMENT;   // last fragment that reads it
    uint32_t kind        = NEON_GRAPH_PAYLOAD_PROGRAM;
};

struct NPUGraph {
    std::string                target_device;
    bool                       single_program = false;  // wrapped NEONNSM
    std::vector<GraphTensor>   tensors;
    std::vector<GraphFragment> fragments;                // execution order
    std::vector<uint32_t>      inputs;                   // graph tensor ids
    std::vector<uint32_t>      outputs;
    size_t                     max_scratch_bytes = 0;    // largest fragment scratch
    size_t                     arena_bytes       = 0;    // ArenaPlanner high-water mark

    // Runtime dependency map of the model buffer (PayloadPlan). payloads are in release order;
    // the blocks released in group g are payloads[release_first[g] .. release_first[g + 1]),
    // where g = 0 is "before fragment 0" and g = f + 1 is "after fragment f".
    const uint8_t*             model_base    = nullptr;  // buffer handed to GraphLoader
    std::vector<GraphPayload>  payloads;
    std::vector<uint32_t>      release_first;            // fragments.size() + 2 entries
    uint64_t                   payload_bytes = 0;        // sum of payloads[].size

    size_t inputSize(uint32_t i)  const { return i < inputs.size()  ? (size_t)tensors[inputs[i]].size_bytes  : 0; }
    size_t outputSize(uint32_t i) const { return i < outputs.size() ? (size_t)tensors[outputs[i]].size_bytes : 0; }
};

} // extern "C++"
#endif
