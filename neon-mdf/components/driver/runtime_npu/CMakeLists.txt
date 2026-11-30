# FX1 V3.0 VP NPU adapter. This component is explicit: only the runtime app
# links it, and it uses the SDK FX1 map plus the V3 VP wrapper ABI.
if(NOT NEON_MDF_TARGET STREQUAL "FX1" AND NOT NEON_MDF_TARGET STREQUAL "FX1_VP")
  message(FATAL_ERROR "runtime_npu platform/FX1_V3.0 requires an FX1 target")
endif()
if(NOT CMAKE_CXX_COMPILER_LOADED OR NOT CMAKE_C_COMPILER_LOADED)
  message(FATAL_ERROR "runtime_npu requires C and C++ compilers")
endif()
if(NOT TARGET neon_mdf::freertos)
  message(FATAL_ERROR "Call neon_mdf_add_freertos() before runtime_npu")
endif()

get_filename_component(_neon_npu_root "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
set(_neon_npu_v3 "${_neon_npu_root}/platform/FX1_V3.0")
get_filename_component(_neon_runtime "${_neon_npu_root}/../../neon_runtime" ABSOLUTE)

add_library(neon_mdf_runtime_npu STATIC
  "${_neon_npu_v3}/NPUV4Runtime.cpp"
  "${_neon_npu_v3}/NPUV4Relocator.cpp"
  "${_neon_npu_v3}/SoftwareRequantFallback.cpp"
  "${_neon_npu_v3}/bsp_ext/npu_v4_native_cfg.c"
  "${_neon_npu_v3}/bsp_ext/npu_v4_native_driver.c"
  "${_neon_npu_v3}/fx1_npu/fx1_npu.c")
add_library(neon_mdf::runtime_npu ALIAS neon_mdf_runtime_npu)

target_include_directories(neon_mdf_runtime_npu
  PUBLIC
    "${_neon_npu_root}"
    "${_neon_npu_v3}"
    "${_neon_runtime}"
    "${_neon_runtime}/runtime/include"
    "${_neon_runtime}/third_party/dlpack/include"
    "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1/Include"
  PRIVATE
    "${_neon_npu_v3}/bsp_ext"
    "${_neon_npu_v3}/hal"
    "${NEON_MDF_PATH}/rtos/FreeRTOS-Kernel/include"
    "${NEON_MDF_PATH}/rtos/FreeRTOS-Kernel/portable/GCC/RISC-V"
    "${NEON_MDF_PATH}/rtos/port/fx1")
target_compile_features(neon_mdf_runtime_npu PUBLIC cxx_std_17)
target_compile_definitions(neon_mdf_runtime_npu PRIVATE
  NEON_RUNTIME_NO_FILESYSTEM=1
  NEON_RUNTIME_EXPLICIT_CPU_FALLBACK_REGISTRATION=1)
target_link_libraries(neon_mdf_runtime_npu PUBLIC
  neon_mdf::freertos
  "${NEON_MDF_DEVICE_TARGET}")
if(TARGET neon_mdf_neon_runtime)
  target_link_libraries(neon_mdf_runtime_npu PUBLIC neon_mdf_neon_runtime)
endif()
if(TARGET neon_mdf_neon_fallbacks)
  target_link_libraries(neon_mdf_runtime_npu PUBLIC neon_mdf_neon_fallbacks)
endif()
