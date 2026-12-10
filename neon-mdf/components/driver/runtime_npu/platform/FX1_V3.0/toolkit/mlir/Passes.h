//===- Passes.h - VP_FX1_V2.0 backend pass entry points ---------*- C++ -*-===//
//
// Constructors of every pass in mlir/Passes.td plus the backend's registration
// entry point. Deliberately does NOT include the generated .inc, so code outside
// this backend never needs the backend's binary dir on its include path.
//===----------------------------------------------------------------------===//
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Pass/Pass.h"

#include "device/VP_FX1_V2.0/toolkit/mlir/LinalgGenericToFX1.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/AccelToFX1.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/DoubleBufferingFX1Recv.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/HoistFX1Recv.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/MatmulToFX1.h"

namespace npu_mlir {
// mlir/tiling/ — FX1 memory hierarchy annotation and tiling.
std::unique_ptr<mlir::Pass> createAttachHWConfigPass();
std::unique_ptr<mlir::Pass> createAttachHWConfigPass(int64_t tileSize, int64_t aBufferSize,
                                                     int64_t bBufferSize, int64_t numberOfCaches);
std::unique_ptr<mlir::Pass> createAttachHWConfigPass(int64_t tileSize, int64_t aBufferSize,
                                                     int64_t bBufferSize, int64_t cBufferSize,
                                                     int64_t aBankSize, int64_t bBankSize,
                                                     int64_t numberOfCaches);
std::unique_ptr<mlir::Pass> createAttachHWMapPass();
std::unique_ptr<mlir::Pass> createAttachHWMapPass(const std::string &hwMapStr);
std::unique_ptr<mlir::Pass> createComputeTileSizesPass();
} // namespace npu_mlir

namespace vp_fx1_v2 {
/// Registers every pass of this backend (mlir/Passes.td + convert-accel-to-nsm).
/// Idempotent (mlir::registerPass accepts re-registration of the same pass).
void registerPasses();
} // namespace vp_fx1_v2
