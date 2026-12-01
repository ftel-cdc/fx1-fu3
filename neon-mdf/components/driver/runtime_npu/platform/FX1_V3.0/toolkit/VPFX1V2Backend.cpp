//===- VPFX1V2Backend.cpp - neon-toolkit backend for VP_FX1_V2.0 ----------===//
//
// The only place the compiler learns that VP_FX1_V2.0 exists. Owns:
//   * hardware parameters  — hw_config/*.json via VPFX1V2Config
//   * pass registration    — mlir/Passes.td + convert-accel-to-nsm
//   * the TargetCompiler hooks called by toolkit/passes/PipelineSpec.cpp
//
// Every pipeline string below is identical to what
// toolkit/python/fx1_tools/capi/pipeline_spec.py builds, so the C++ and Python
// drivers produce byte-identical .nsm files.
//===----------------------------------------------------------------------===//

#include "device/VP_FX1_V2.0/VPFX1V2NPUTarget.h"
#include "device/VP_FX1_V2.0/toolkit/VPFX1V2Compiler.h"
#include "device/VP_FX1_V2.0/toolkit/VPFX1V2Config.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/AccelToNSMPass.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/Passes.h"
#include "toolkit/target/StudioPaths.h"
#include "toolkit/target/TargetBackendRegistry.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace vp_fx1_v2 {
namespace {

using neon::toolkit::EmitResult;
using neon::toolkit::TargetCompiler;
using neon::toolkit::TargetOptions;

const char *const kOptionHelp[] = {
    "hw-config-dir=<dir>        FX1_acc/FX1_cpu/FX1_hw_map.json (default: built-in hw_config/)",
    "rich=true|false            rich (GEMM_FUSED) dispatch instead of native (default false)",
    "emit-loops=true|false      fold unrolled tile loops into LOOP_BEGIN/LOOP_END (default false)",
    "cap-k-to-bank=true|false   cap accel K at one SRAM bank (default: = rich)",
    "has-cin-split=true|false   FC K x C_in split on HasNpuTop (default true; env NEON_HAS_DISABLE=1); CONV2D always uses HasNpuTop",
    "has-force-tile-cin=<n>     test hook (env NEON_HAS_FORCE_TILE_CIN)",
    "has-y-used=true|false      write Y_USED in HasNpuTop plans (default true; env NEON_HAS_NO_Y_USED=1)",
    "has-flat-1x1=true|false    1x1 HasNpuTop layers as one row, TILING_GUIDE rule 2 (default true; env NEON_HAS_NO_FLAT_1X1=1)",
    "dw-backend=has|native|cpu  depthwise backend (default has; cpu = CPU_FALLBACK DWCONV_Q)",
};

class VPFX1V2Backend final : public neon::toolkit::TargetBackend {
public:
  llvm::StringRef name() const override { return kName; }
  std::vector<std::string> aliases() const override { return {"fx1_vp"}; } // pre-refactor spelling
  llvm::StringRef description() const override { return target_.getDescription(); }
  const DeviceTarget &device() const override { return target_; }
  const NPUComponent &npu() const override { return target_; }
  bool hasLowering() const override { return true; }
  llvm::StringRef preferredLayout() const override { return "NCHW"; }
  std::vector<std::string> optionHelp() const override {
    return {std::begin(kOptionHelp), std::end(kOptionHelp)};
  }
  void registerPasses() const override { vp_fx1_v2::registerPasses(); }

  std::unique_ptr<TargetCompiler> createCompiler(const TargetOptions &in,
                                                 std::string &err) const override {
    Options opts;
    if (!opts.parse(in, err))
      return nullptr;
    HWConfig hw;
    if (!HWConfig::load(opts.hw_config_dir, /*strict=*/!opts.custom_hw_config, hw, err))
      return nullptr;
    auto compiler = std::make_unique<VPFX1V2Compiler>(std::move(hw), std::move(opts), kName);
    if (!compiler->validate(err))
      return nullptr;
    return compiler;
  }

private:
  VPFX1V2NPUTarget target_;
};

} // namespace
} // namespace vp_fx1_v2

/// Listed in NeonToolkitBackends.inc by neon_add_toolkit_backend(); called once
/// by npu_mlir::registerAllTargetBackends().
void neonRegisterToolkitBackend_VP_FX1_V2_0() {
  neon::toolkit::TargetBackendRegistry::get().add(
      std::make_unique<vp_fx1_v2::VPFX1V2Backend>());
}
