#include "PayloadPlan.h"
#include <algorithm>

namespace {

uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// Release group: 0 = before fragment 0 (NEON_GRAPH_NO_FRAGMENT wraps to 0), f + 1 = after fragment f.
uint32_t group(uint32_t last_reader) { return last_reader + 1u; }

uint32_t rootOf(const NPUGraph& g, uint32_t tid) {
    if (tid == NEON_GRAPH_NO_TENSOR || tid >= g.tensors.size()) return NEON_GRAPH_NO_TENSOR;
    const GraphTensor& t = g.tensors[tid];
    return t.kind == NEON_GRAPH_TENSOR_ALIAS ? t.alias_of : tid;   // the loader rejects nested views
}

} // namespace

void PayloadPlan::build(NPUGraph& g, const uint8_t* base, size_t file_bytes) {
    const uint32_t nf = static_cast<uint32_t>(g.fragments.size());
    g.model_base = base;
    g.payloads.clear();
    g.payload_bytes = 0;

    size_t n_const = 0;
    for (const GraphTensor& t : g.tensors) n_const += (t.kind == NEON_GRAPH_TENSOR_CONST && t.data) ? 1 : 0;
    std::vector<GraphPayload> raw;
    raw.reserve(nf + n_const);

    auto extent = [&](uint64_t off, uint64_t size) {      // own padding belongs to the block
        return std::min<uint64_t>(alignUp(off + size, NEON_GRAPH_ALIGN), file_bytes) - off;
    };

    // 1) Programs. last_reader = own index; the merge below takes the max over overlapping ranges.
    for (uint32_t f = 0; f < nf; ++f) {
        GraphPayload p;
        p.offset      = static_cast<uint64_t>(g.fragments[f].nsm - base);
        p.size        = extent(p.offset, g.fragments[f].nsm_size);
        p.last_reader = f;
        p.kind        = NEON_GRAPH_PAYLOAD_PROGRAM;
        raw.push_back(p);
    }
    // 2) Constants: the last fragment that reads the tensor or one of its views.
    for (uint32_t t = 0; t < g.tensors.size(); ++t) {
        const GraphTensor& gt = g.tensors[t];
        if (gt.kind != NEON_GRAPH_TENSOR_CONST || !gt.data) continue;
        GraphPayload p;
        p.offset = static_cast<uint64_t>(gt.data - base);
        p.size   = extent(p.offset, gt.size_bytes);
        p.kind   = NEON_GRAPH_PAYLOAD_CONST;
        for (uint32_t f = 0; f < nf; ++f)                      // ascending f: the last hit is the max
            for (uint32_t k = 0; k < g.fragments[f].num_inputs; ++k)
                if (rootOf(g, g.fragments[f].input_tensors[k]) == t) p.last_reader = f;
        raw.push_back(p);                                       // never read: stays NO_FRAGMENT
    }

    // 3) Merge overlapping ranges into one block: the latest reader wins, PROGRAM wins over CONST.
    std::sort(raw.begin(), raw.end(),
              [](const GraphPayload& a, const GraphPayload& b) { return a.offset < b.offset; });
    g.payloads.reserve(raw.size() + 1);
    g.payloads.push_back(GraphPayload());                      // slot for META, erased if unused
    for (const GraphPayload& p : raw) {
        if (p.size == 0) continue;
        GraphPayload& q = g.payloads.back();
        if (g.payloads.size() > 1 && p.offset < q.offset + q.size) {
            q.size = std::max(q.offset + q.size, p.offset + p.size) - q.offset;
            if (group(p.last_reader) > group(q.last_reader)) q.last_reader = p.last_reader;
            if (p.kind == NEON_GRAPH_PAYLOAD_PROGRAM) q.kind = NEON_GRAPH_PAYLOAD_PROGRAM;
        } else {
            g.payloads.push_back(p);
        }
    }

    // 4) META = [0, first payload). A single program starts at 0 and has none.
    const uint64_t first = g.payloads.size() > 1 ? g.payloads[1].offset : file_bytes;
    if (first > 0) {
        g.payloads[0].offset      = 0;
        g.payloads[0].size        = first;
        g.payloads[0].last_reader = NEON_GRAPH_NO_FRAGMENT;
        g.payloads[0].kind        = NEON_GRAPH_PAYLOAD_META;
    } else {
        g.payloads.erase(g.payloads.begin());
    }

    // 5) Release order: by group, then by offset (stable: the vector is offset-sorted already).
    std::stable_sort(g.payloads.begin(), g.payloads.end(),
                     [](const GraphPayload& a, const GraphPayload& b) {
                         return group(a.last_reader) < group(b.last_reader);
                     });
    g.release_first.assign(nf + 2u, 0u);
    for (const GraphPayload& p : g.payloads) {
        ++g.release_first[group(p.last_reader) + 1u];
        g.payload_bytes += p.size;
    }
    for (uint32_t i = 1; i < nf + 2u; ++i) g.release_first[i] += g.release_first[i - 1];
}
