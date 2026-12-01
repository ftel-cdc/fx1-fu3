#pragma once
// ============================================================
// CpuOpEmitHook — stage-10 extension point of the HasNpuTop compiler family for targets whose host
// CPU has a code-generating vector core (VCORE_* opcodes, core/NPU_ISA.h ISA 1.23).
// convert-accel-to-nsm calls it instead of emitting a blocking CPU_FALLBACK record for an op the
// tile planner marked for the vector core. Device-neutral: VP_FX1_V2.0 installs none; the
// implementation lives with the device (device/VP_FX1_C910/toolkit/C910VCoreEmitter.h).
// ============================================================
#include "core/NPU_ISA.h"
#include "mlir/IR/Operation.h"
#include "mlir/Support/LogicalResult.h"
#include <cstdint>

class BinaryEmitter;

namespace npu_mlir {

/// One quantized depthwise layer, described exactly as the CPU_FALLBACK DWCONV_Q path would emit it.
/// The weight blocks are already in the emitter's weight section at the offsets in `instr`.
struct DWConvQRequest {
  NeonCPUFallbackDWConvQInstr instr;  // shapes, quantization, weight / bias / multiplier offsets
  uint64_t shift_offset;              // int32[channels] per-channel shifts (rounding 1); UINT64_MAX otherwise
  uint32_t input_tensor_idx;
  uint32_t output_tensor_idx;
};

class CpuOpEmitHook {
public:
  virtual ~CpuOpEmitHook() = default;

  /// Emits the instruction records of `req` into `emitter` (weights are in place already).
  /// `anchor` is the op diagnostics attach to.
  virtual mlir::LogicalResult emitDWConvQ(const DWConvQRequest &req, BinaryEmitter &emitter,
                                          mlir::Operation *anchor) = 0;

  /// Called once after the last op and before the .nsm is serialized (e.g. to build the object
  /// and append the closing VCORE_WAIT records).
  virtual mlir::LogicalResult finalize(BinaryEmitter &emitter, mlir::Operation *anchor) = 0;
};

}  // namespace npu_mlir
