# VP_FX1_V2.0 compiler backend — a neon-toolkit plug-in, discovered by
# neon_discover_toolkit_backends() (toolkit/mlir/cmake/NeonToolkitBackend.cmake).
# Nothing outside this directory names this library.

set(LLVM_TARGET_DEFINITIONS mlir/Passes.td)
mlir_tablegen(VPFX1V2Passes.h.inc -gen-pass-decls -name VPFX1V2)
add_public_tablegen_target(VPFX1V2PassIncGen)
# Generated VPFX1V2Passes.h.inc is private to this backend.
include_directories(${CMAKE_CURRENT_BINARY_DIR})
add_definitions(-DNEON_VPFX1V2_HW_CONFIG_DIR="${CMAKE_CURRENT_SOURCE_DIR}/hw_config")

# See mlir/LegacyNativeConv.h. OFF = every CONV2D runs on the V4.7 HasNpuTop.
option(NEON_LEGACY_NATIVE_CONV2D "Re-enable the legacy V4.7 native CONV2D stream" OFF)
if(NEON_LEGACY_NATIVE_CONV2D)
  add_definitions(-DNEON_LEGACY_NATIVE_CONV2D=1)
endif()

add_mlir_conversion_library(NeonBackendVPFX1V2
  VPFX1V2Backend.cpp
  VPFX1V2Config.cpp
  mlir/PassRegistration.cpp
  mlir/AccelToNSMPass.cpp
  mlir/FX1Utils.cpp
  mlir/LinalgGenericToFX1.cpp
  mlir/OpParamSerializer.cpp
  mlir/emit/Conv2DEmitter.cpp
  mlir/emit/CPUFallbackEmitter.cpp
  mlir/emit/DWConvEmitter.cpp
  mlir/emit/HasConvEmitter.cpp
  mlir/emit/MaxPoolEmitter.cpp
  mlir/emit/SoftmaxEmitter.cpp
  mlir/emit/LayerNormEmitter.cpp
  mlir/emit/AttentionEmitter.cpp
  mlir/emit/EmbeddingEmitter.cpp
  mlir/emit/DWRichGemmEmitter.cpp
  mlir/emit/ElemwiseEmitter.cpp
  mlir/emit/FCEmitter.cpp
  mlir/emit/RichGemmEmitter.cpp
  mlir/emit/SumEmitter.cpp
  mlir/emit/TransposeEmitter.cpp
  mlir/emit/CpuDirectConvEmitter.cpp
  mlir/emit/CpuDirectElemEmitter.cpp
  mlir/cpudirect/CdConvPlanner.cpp
  mlir/cpudirect/CdProgramWriter.cpp
  mlir/tiling/AttachHWConfigPass.cpp
  mlir/tiling/AttachHWMapPass.cpp
  mlir/tiling/ComputeTileSizesPass.cpp
  mlir/sim/AccelToFX1.cpp
  mlir/sim/DoubleBufferingFX1Recv.cpp
  mlir/sim/HoistFX1Recv.cpp
  mlir/sim/MatmulToFX1.cpp
  mlir/sim/StaticPadGemmOp.cpp

  DEPENDS
  VPFX1V2PassIncGen
  NpuMlirConversionPassIncGen

  LINK_COMPONENTS
  Core
  Support

  LINK_LIBS PUBLIC
  NeonToolkitTarget
  neon_toolkit_codegen
  NPUMLIRAccel
  NPUMLIRSupport
  NPUMLIRTopToLinalg
  MLIRArithDialect
  MLIRLinalgDialect
  MLIRLLVMDialect
  MLIRMemRefDialect
  MLIRParser
  MLIRPass
  MLIRTransforms
  )

target_include_directories(NeonBackendVPFX1V2 PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
target_include_directories(NeonBackendVPFX1V2 PRIVATE
  ${CMAKE_SOURCE_DIR}/../../third_party/CDC-VP/components/npu_tlm/models/v4.7_model)

neon_add_toolkit_backend(NeonBackendVPFX1V2 SYMBOL neonRegisterToolkitBackend_VP_FX1_V2_0)
