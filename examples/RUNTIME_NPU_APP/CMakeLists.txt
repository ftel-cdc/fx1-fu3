cmake_minimum_required(VERSION 3.25)
project(runtime_npu_app C CXX ASM)

get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include("${NEON_MDF_PATH}/tools/cmake/project.cmake")
if(NOT NEON_MDF_TARGET STREQUAL "FX1")
  message(FATAL_ERROR "RUNTIME_NPU_APP requires the FX1 target preset")
endif()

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
set(RUNTIME_INPUT_RGB "/home/balv/workspace/vp_neon/result/runtime_input_rgb888.bin"
    CACHE FILEPATH "ISP-produced RGB888 640x640 frame embedded at CDC_RAW_IN0")

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")

set(_model_asm "${_generated_dir}/model_blob.S")
add_custom_command(OUTPUT "${_model_asm}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_model.py"
    --model "${NEON_MODEL_NSM}" --output "${_model_asm}"
  DEPENDS "${NEON_MODEL_NSM}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_model.py"
  VERBATIM)

set(_input_rgb_asm "${_generated_dir}/runtime_input_rgb.S")
add_custom_command(OUTPUT "${_input_rgb_asm}"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_input.py"
    --input-rgb "${RUNTIME_INPUT_RGB}" --output "${_input_rgb_asm}"
  DEPENDS "${RUNTIME_INPUT_RGB}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_runtime_input.py"
  VERBATIM)

neon_mdf_add_executable(runtime_npu_app
  main.cpp
  src/RuntimePreprocess.cpp
  src/Fx1V3UartCompat.cpp
  "${_model_asm}"
  "${_input_rgb_asm}")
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
  NEON_RUNTIME_EXPLICIT_CPU_FALLBACK_REGISTRATION=1)
target_link_libraries(runtime_npu_app PRIVATE
  neon_mdf::freertos
  neon_mdf::neon_runtime
  neon_mdf::neon_fallbacks
  neon_mdf::runtime_npu)
set(_fx1_v3_vp_include
  "${CMAKE_CURRENT_SOURCE_DIR}/platform/virtual_platform/fx1/sw/bootloader/sources/VP_FX1_V3.0/include")
# The V3 NPU runtime gets its NPU aperture from the bundled VP's V3 memory map.
# Keep this ahead of the generic SDK FX1 map so FX1V47Regs.h resolves the V3 map.
target_include_directories(neon_mdf_runtime_npu BEFORE PUBLIC
  "${_fx1_v3_vp_include}")
target_include_directories(neon_mdf_runtime_npu PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_options(runtime_npu_app PRIVATE
  "-T${CMAKE_CURRENT_SOURCE_DIR}/runtime_model_blob.ld")
set_property(TARGET runtime_npu_app APPEND PROPERTY LINK_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime_model_blob.ld")

add_custom_target(run
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/run_vp.py"
    --firmware "$<TARGET_FILE:runtime_npu_app>"
    --model "${NEON_MODEL_NSM}"
    --input-rgb "${RUNTIME_INPUT_RGB}"
  DEPENDS runtime_npu_app
  USES_TERMINAL
  COMMENT "Running runtime_npu_app on VP_FX1_V3.0")
