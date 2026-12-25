cmake_minimum_required(VERSION 3.25)
project(runtime_npu_app C CXX ASM)

get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include("${NEON_MDF_PATH}/tools/cmake/project.cmake")
if(NEON_MDF_TARGET STREQUAL "FX1_VP1902")
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/vp1902_app.cmake")
  return()
endif()
if(NOT NEON_MDF_TARGET STREQUAL "FX1")
  message(FATAL_ERROR "RUNTIME_NPU_APP requires the FX1 target preset")
endif()

set(_runtime_target_definitions
  RUNTIME_TARGET_VP=1
  RUNTIME_ISP_CSR_BASE=0x11000000u
  FX1_ISP_CH2_RGB_BASE=0x81000000u
  RUNTIME_INPUT_ISP_BASE=0x81000000u
  RUNTIME_INPUT_ISP_BYTES=0x00800000u
  RUNTIME_INPUT_PREPROCESS_BASE=0x81800000u
  RUNTIME_INPUT_PREPROCESS_BYTES=0x00800000u)
option(RUNTIME_CONTINUOUS_STREAM
  "Keep acquiring ISP frames and infer continuously until firmware is stopped"
  OFF)
include("${NEON_MDF_PATH}/cmake/freertos.cmake")
neon_mdf_add_freertos(FX1 "${CMAKE_CURRENT_SOURCE_DIR}/Inc")

# This application consumes precompiled .nsm artifacts; it does not invoke the
# host compiler. The model is linked once at BLOB and loaded from its ELF segment.
add_subdirectory("${NEON_MDF_PATH}/components/neon_runtime"
                 "${CMAKE_CURRENT_BINARY_DIR}/neon_runtime")
add_subdirectory("${NEON_MDF_PATH}/components/driver/runtime_npu"
                 "${CMAKE_CURRENT_BINARY_DIR}/runtime_npu")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(NEON_MODEL_NSM "${CMAKE_CURRENT_SOURCE_DIR}/models/yolov8n_full_integer_quant.nsm"
    CACHE FILEPATH "Compiler-produced NEONGRF model")
set(ISP_PROFILE "${NEON_MDF_PATH}/../examples/FX1_ISP_FPGA_UART/config/profile.csrw"
    CACHE FILEPATH "1920x1080 ISP tuning profile used by the MIPI -> ISP CH2 producer")
set(CAMERA_RAW ""
    CACHE FILEPATH "Optional VP --camera-raw file for CCS sensor mode (empty uses MIPI CSI-2 TPG)")
option(RUNTIME_STOP_AFTER_FIRST_FRAGMENT
  "Stop after fragment 0 completes successfully and save the CH2 RGB888 pool"
  OFF)
set(RUNTIME_INFERENCE_COUNT "5" CACHE STRING
  "Number of ISP frames to infer before stopping the VP")
if(NOT RUNTIME_INFERENCE_COUNT MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "RUNTIME_INFERENCE_COUNT must be a positive integer")
endif()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")

set(_model_asm "${_generated_dir}/model_blob.S")
add_custom_command(OUTPUT "${_model_asm}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_model.py"
    --model "${NEON_MODEL_NSM}" --output "${_model_asm}"
  DEPENDS "${NEON_MODEL_NSM}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_model.py"
  VERBATIM)

set(_isp_profile_header "${_generated_dir}/isp_profile_data.h")
add_custom_command(OUTPUT "${_isp_profile_header}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_isp_profile.py"
    --profile "${ISP_PROFILE}" --output "${_isp_profile_header}"
  DEPENDS "${ISP_PROFILE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/generate_isp_profile.py"
  VERBATIM)

neon_mdf_add_executable(runtime_npu_app
  main.cpp
  src/RuntimeInputProvider.cpp
  src/RuntimeIspProducer.c
  src/RuntimeDetectionOutput.cpp
  src/RuntimePreprocess.cpp
  src/Fx1V3UartCompat.cpp
  "${_model_asm}"
  "${_isp_profile_header}")
target_include_directories(runtime_npu_app PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${_generated_dir}")
target_compile_features(runtime_npu_app PRIVATE cxx_std_17)
target_compile_options(runtime_npu_app PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
  $<$<COMPILE_LANGUAGE:CXX>:-fno-use-cxa-atexit>
  $<$<COMPILE_LANGUAGE:CXX>:-Wno-unused-parameter>)
target_compile_definitions(runtime_npu_app PRIVATE
  NEON_RUNTIME_NO_FILESYSTEM=1
  NEON_RUNTIME_EXPLICIT_CPU_FALLBACK_REGISTRATION=1
  RUNTIME_INFERENCE_COUNT=${RUNTIME_INFERENCE_COUNT}
  RUNTIME_CONTINUOUS_STREAM=$<BOOL:${RUNTIME_CONTINUOUS_STREAM}>
  ${_runtime_target_definitions})
if(RUNTIME_STOP_AFTER_FIRST_FRAGMENT)
  target_compile_definitions(runtime_npu_app PRIVATE RUNTIME_STOP_AFTER_FIRST_FRAGMENT=1)
endif()
target_link_libraries(runtime_npu_app PRIVATE
  neon_mdf::freertos
  neon_mdf::camera_session
  neon_mdf::isp_session_fx1
  neon_mdf::neon_runtime
  neon_mdf::neon_fallbacks
  neon_mdf::runtime_npu)
set(_fx1_v3_vp_include
  "${CMAKE_CURRENT_SOURCE_DIR}/platform/virtual_platform/fx1/sw/bootloader/sources/VP_FX1_V3.0/include")
# The V3 NPU runtime gets its NPU aperture from the bundled VP's V3 memory map.
# Keep this ahead of the generic SDK FX1 map on neon_mdf_runtime_npu so FX1V47Regs.h
# resolves the V3 map; runtime_npu_app keeps SDK headers ahead and resolves VP-only
# headers (fx1_csi2_regs.h, fx1_isp_ingress_regs.h, fx1_npu_regs.h) from here.
target_include_directories(neon_mdf_runtime_npu BEFORE PUBLIC
  "${_fx1_v3_vp_include}")
target_include_directories(neon_mdf_runtime_npu PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_options(runtime_npu_app PRIVATE
  "-T${CMAKE_CURRENT_SOURCE_DIR}/runtime_model_blob.ld")
set_property(TARGET runtime_npu_app APPEND PROPERTY LINK_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime_model_blob.ld")

if(NOT RUNTIME_CONTINUOUS_STREAM)
  set(_run_args
    --firmware "$<TARGET_FILE:runtime_npu_app>"
    --model "${NEON_MODEL_NSM}")
  if(CAMERA_RAW)
    list(APPEND _run_args --camera-raw "${CAMERA_RAW}")
  endif()
  if(RUNTIME_STOP_AFTER_FIRST_FRAGMENT)
    list(APPEND _run_args --stop-after-first-fragment)
  endif()
  list(APPEND _run_args --inference-count "${RUNTIME_INFERENCE_COUNT}")

  add_custom_target(run
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_vp.py"
      ${_run_args}
    DEPENDS runtime_npu_app
    USES_TERMINAL
    COMMENT "Running runtime_npu_app on VP_FX1_V3.0 (--camera)")
else()
  message(STATUS "CMake run target disabled for continuous=${RUNTIME_CONTINUOUS_STREAM}")
endif()
