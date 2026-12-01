#pragma once
#include "NPUGraph.h"

#ifdef __cplusplus
extern "C++" {

// Runtime dependency map of the model buffer (PLAN_RUNTIME_WEIGHT_RELEASE.md).
// Splits the buffer into payload blocks and finds, for each one, the LAST fragment that reads it:
//   PROGRAM  fragment f's embedded .nsm (its weights, bias, multipliers, shifts and LUTs live here).
//            Read by every fragment whose [nsm_offset, nsm_offset + nsm_size) overlaps it, so a
//            linker that deduplicates identical programs stays correct (overlaps merge, latest
//            reader wins).
//   CONST    a CONST tensor's data. Read by every fragment that has the tensor, or a view (ALIAS)
//            of it, among its inputs. The tensor table's last_consumer is NOT used: the linker does
//            not extend it for views of a CONST parent (graph_linker.elide_views).
//   META     everything before the first payload (header, tables, I/O lists). GraphLoader copied
//            it into NPUGraph; nothing reads it again, so it is dead before fragment 0.
// Writes NPUGraph::model_base / payloads / release_first / payload_bytes. Called by GraphLoader
// on a validated graph; pure bookkeeping, cannot fail. All vectors are reserved up front so the
// bump allocator of the bare-metal firmware does not leak regrowth buffers.
class PayloadPlan {
public:
    static void build(NPUGraph& graph, const uint8_t* base, size_t file_bytes);
};

} // extern "C++"
#endif
