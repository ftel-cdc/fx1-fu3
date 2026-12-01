#include "VCoreValidate.h"
#include "../../core/NPU_ISA.h"
#include <cstring>

namespace {
// Writes "VCORE op <index>: <what>" into *error (when given) and returns false.
bool bad(std::string* error, uint32_t op, const char* what) {
    if (error) *error = "VCORE op " + std::to_string(op) + ": " + what;
    return false;
}
}  // namespace

bool neonValidateVCoreOps(const NPUModel& model, std::string* error) {
    bool pending[NEON_VCORE_MAX_EVENTS] = {};
    int loopDepth = 0;
    for (const RuntimeOp& op : model.ops) {
        const auto* p = static_cast<const uint8_t*>(op.instr_ptr);
        switch (op.opcode) {
        case NeonOpcode::LOOP_BEGIN: ++loopDepth; break;
        case NeonOpcode::LOOP_END: if (loopDepth > 0) --loopDepth; break;
        case NeonOpcode::VCORE_LAUNCH: {
            if (loopDepth) return bad(error, op.index, "VCORE_LAUNCH inside a loop body");
            if (!p || op.instr_size < sizeof(NeonVCoreLaunchInstr)) return bad(error, op.index, "VCORE_LAUNCH too small");
            NeonVCoreLaunchInstr L;
            std::memcpy(&L, p, sizeof(L));
            if (L.num_buffers == 0) return bad(error, op.index, "VCORE_LAUNCH without buffers");
            if (op.instr_size != neon_vcore_launch_size(L.num_buffers, L.num_args))
                return bad(error, op.index, "VCORE_LAUNCH size != 16 + 24*num_buffers + 8*num_args");
            for (uint16_t i = 0; i < L.num_buffers; ++i) {
                NeonVCoreBuffer b;
                std::memcpy(&b, p + sizeof(L) + i * sizeof(b), sizeof(b));
                if (b.space > NEON_VCORE_SPACE_WEIGHT) return bad(error, op.index, "unknown buffer space");
                if (b.access == 0 || (b.access & ~(NEON_VCORE_ACCESS_READ | NEON_VCORE_ACCESS_WRITE)))
                    return bad(error, op.index, "invalid buffer access mask");
                if (b.space == NEON_VCORE_SPACE_TENSOR && b.index >= model.tensors.size())
                    return bad(error, op.index, "buffer tensor index out of range");
            }
            if (L.event_id != NEON_VCORE_NO_EVENT) {
                if (L.event_id >= NEON_VCORE_MAX_EVENTS) return bad(error, op.index, "event id out of range");
                if (pending[L.event_id]) return bad(error, op.index, "event launched again before it was waited");
                pending[L.event_id] = true;
            }
            break;
        }
        case NeonOpcode::VCORE_WAIT: {
            if (loopDepth) return bad(error, op.index, "VCORE_WAIT inside a loop body");
            if (!p || op.instr_size != sizeof(NeonVCoreWaitInstr)) return bad(error, op.index, "malformed VCORE_WAIT");
            NeonVCoreWaitInstr w;
            std::memcpy(&w, p, sizeof(w));
            if (w.event_id >= NEON_VCORE_MAX_EVENTS || !pending[w.event_id])
                return bad(error, op.index, "VCORE_WAIT on an event that is not pending");
            pending[w.event_id] = false;
            break;
        }
        case NeonOpcode::VCORE_BARRIER:
            if (loopDepth) return bad(error, op.index, "VCORE_BARRIER inside a loop body");
            if (!p || op.instr_size != sizeof(NeonVCoreBarrierInstr)) return bad(error, op.index, "malformed VCORE_BARRIER");
            std::memset(pending, 0, sizeof(pending));
            break;
        default:
            break;
        }
    }
    for (uint32_t e = 0; e < NEON_VCORE_MAX_EVENTS; ++e)
        if (pending[e]) {
            if (error) *error = "VCORE event " + std::to_string(e) + " is launched but never waited";
            return false;
        }
    return true;
}
