#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "mlir/Pass/Pass.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"

// Forward declare BinaryEmitter
class BinaryEmitter;

namespace npu_mlir {

class CpuOpEmitHook;

std::unique_ptr<mlir::Pass> createConvertAccelToNSMPass(BinaryEmitter *emitter = nullptr, const std::string &targetName = "VP_FX1_V2.0", const std::string &binOutputPath = "");

/// In-memory output of convert-accel-to-nsm (no files). `nsm` receives exactly the
/// bytes `output=<file>` would write; `bin` the .bin side file when wantBin.
struct NSMMemorySink {
  std::vector<uint8_t> nsm;
  std::vector<uint8_t> bin;
  bool wantBin = false;
};

std::unique_ptr<mlir::Pass> createConvertAccelToNSMPass(BinaryEmitter *emitter,
                                                        const std::string &targetName,
                                                        const std::string &binOutputPath,
                                                        NSMMemorySink *memorySink,
                                                        bool richMode, bool emitLoops);

/// Same as above, plus the target's vector-core code generator (may be nullptr). The hook is called
/// for ops marked dw_backend = "vcore" and once more (finalize) before the .nsm is serialized.
std::unique_ptr<mlir::Pass> createConvertAccelToNSMPass(BinaryEmitter *emitter,
                                                        const std::string &targetName,
                                                        const std::string &binOutputPath,
                                                        NSMMemorySink *memorySink,
                                                        bool richMode, bool emitLoops,
                                                        CpuOpEmitHook *cpuOpHook);

} // namespace npu_mlir
