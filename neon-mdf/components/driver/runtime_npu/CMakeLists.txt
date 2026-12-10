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
add_subdirectory("${_neon_npu_root}/platform/FX1_V3.0")
