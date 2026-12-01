//===- PassRegistration.cpp - register the VP_FX1_V2.0 backend passes -----===//
#include "device/VP_FX1_V2.0/toolkit/mlir/Passes.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/AccelToNSMPass.h"

#include "mlir/Pass/PassRegistry.h"

namespace vp_fx1_v2 {
namespace generated {
#define GEN_PASS_REGISTRATION
#include "VPFX1V2Passes.h.inc"
} // namespace generated

void registerPasses() {
  generated::registerVPFX1V2Passes();
  // convert-accel-to-nsm is a PassWrapper (not TableGen) — register by hand.
  mlir::registerPass([]() -> std::unique_ptr<mlir::Pass> {
    return npu_mlir::createConvertAccelToNSMPass();
  });
}
} // namespace vp_fx1_v2
