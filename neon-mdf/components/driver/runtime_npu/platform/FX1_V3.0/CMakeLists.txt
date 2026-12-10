if(NOT NEON_MDF_TARGET STREQUAL "FX1" AND NOT NEON_MDF_TARGET STREQUAL "FX1_VP")
  message(FATAL_ERROR "runtime_npu platform FX1_V3.0 requires an FX1 target")
endif()
if(NOT CMAKE_CXX_COMPILER_LOADED OR NOT CMAKE_C_COMPILER_LOADED)
  message(FATAL_ERROR "runtime_npu FX1_V3.0 requires C and C++ compilers")
endif()
if(NOT TARGET neon_mdf::freertos)
  message(FATAL_ERROR "Call neon_mdf_add_freertos() before adding runtime_npu")
endif()

get_filename_component(_fx1_v3_root "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_runtime_npu_root "${_fx1_v3_root}/../.." ABSOLUTE)
set(_neon_runtime_root "${NEON_MDF_PATH}/components/neon_runtime")

set(NPU_DISPATCH "native" CACHE STRING "FX1 NPU dispatch: native or rich")
set_property(CACHE NPU_DISPATCH PROPERTY STRINGS native rich)
if(NPU_DISPATCH STREQUAL "native")
  set(_npu_dispatch_definition NPU_DISPATCH_NATIVE)
elseif(NPU_DISPATCH STREQUAL "rich")
  set(_npu_dispatch_definition NPU_DISPATCH_RICH)
else()
  message(FATAL_ERROR "NPU_DISPATCH must be 'native' or 'rich'")
endif()

set(NPU_OBP_MODE "vector" CACHE STRING "FX1 OBP-A mode: vector or lane")
set_property(CACHE NPU_OBP_MODE PROPERTY STRINGS vector lane)
if(NPU_OBP_MODE STREQUAL "vector")
  set(_npu_obp_definition)
elseif(NPU_OBP_MODE STREQUAL "lane")
  set(_npu_obp_definition NPU_OBP_LANE_MODE)
else()
  message(FATAL_ERROR "NPU_OBP_MODE must be 'vector' or 'lane'")
endif()

option(NEON_LEGACY_NATIVE_CONV2D "Enable legacy dense native CONV2D instructions" OFF)
option(NEON_HAS_SW_PAD "Use software padding for HAS_CONV2D input" OFF)
option(NEON_REQUANT_VERIFY "Enable requantization verification path" OFF)

add_library(neon_mdf_runtime_npu STATIC
  NPUV4Runtime.cpp
  NPUV4Relocator.cpp
  SoftwareRequantFallback.cpp
  bsp_ext/npu_v4_native_cfg.c
  bsp_ext/npu_v4_native_driver.c
  fx1_npu/fx1_npu.c)
add_library(neon_mdf::runtime_npu ALIAS neon_mdf_runtime_npu)

target_include_directories(neon_mdf_runtime_npu
  PUBLIC
    "${_runtime_npu_root}"
    "${_fx1_v3_root}"
    "${_neon_runtime_root}"
    "${_neon_runtime_root}/runtime/include"
    "${_neon_runtime_root}/third_party/dlpack/include"
    "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1/Include"
  PRIVATE
    "${_fx1_v3_root}/bsp_ext"
    "${_fx1_v3_root}/hal"
    "${NEON_MDF_PATH}/rtos/FreeRTOS-Kernel/include"
    "${NEON_MDF_PATH}/rtos/FreeRTOS-Kernel/portable/GCC/RISC-V"
    "${NEON_MDF_PATH}/rtos/port/fx1")
target_compile_features(neon_mdf_runtime_npu PUBLIC cxx_std_17)
set(_runtime_npu_definitions
  NEON_RUNTIME_NO_FILESYSTEM=1
  NEON_RUNTIME_EXPLICIT_CPU_FALLBACK_REGISTRATION=1
  "${_npu_dispatch_definition}"
  NEON_LEGACY_NATIVE_CONV2D=$<BOOL:${NEON_LEGACY_NATIVE_CONV2D}>)
if(_npu_obp_definition)
  list(APPEND _runtime_npu_definitions "${_npu_obp_definition}")
endif()
if(NEON_HAS_SW_PAD)
  list(APPEND _runtime_npu_definitions NEON_HAS_SW_PAD)
endif()
if(NEON_REQUANT_VERIFY)
  list(APPEND _runtime_npu_definitions NEON_REQUANT_VERIFY)
endif()
target_compile_definitions(neon_mdf_runtime_npu PRIVATE ${_runtime_npu_definitions})
target_link_libraries(neon_mdf_runtime_npu PUBLIC
  neon_mdf::freertos
  "${NEON_MDF_DEVICE_TARGET}")
if(TARGET neon_mdf_neon_runtime)
  target_link_libraries(neon_mdf_runtime_npu PUBLIC neon_mdf_neon_runtime)
endif()
if(TARGET neon_mdf_neon_fallbacks)
  target_link_libraries(neon_mdf_runtime_npu PUBLIC neon_mdf_neon_fallbacks)
endif()
