cmake_minimum_required(VERSION 3.25)
project(fx1_isp_image C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_LIST_DIR}/../../neon-mdf" ABSOLUTE)
include("${NEON_MDF_PATH}/tools/cmake/project.cmake")
if(NOT NEON_MDF_TARGET STREQUAL "FX1" OR NOT TARGET neon_mdf::isp_session_fx1)
  message(FATAL_ERROR "Use FX1 and enable CAMERA_RUNTIME + CAMERA_FX1_BACKEND")
endif()
include("${NEON_MDF_PATH}/cmake/freertos.cmake")
neon_mdf_add_freertos(${NEON_MDF_TARGET} "${CMAKE_CURRENT_SOURCE_DIR}/Inc")
neon_mdf_add_camera_freertos()

set(FX1_A_REPLAY_ASSETS_DIR "" CACHE PATH "Offline A replay fixture directory; test only")
if(FX1_A_REPLAY_ASSETS_DIR)
  foreach(_asset sensor.bin tuning.bin a_awb_populations.h)
    if(NOT EXISTS "${FX1_A_REPLAY_ASSETS_DIR}/${_asset}")
      message(FATAL_ERROR "Missing offline replay asset ${_asset}")
    endif()
  endforeach()
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/a_replay_bins.S"
    ".section .rodata\n.balign 16\n.global camera_sensor_bin, camera_sensor_bin_end\ncamera_sensor_bin:\n.incbin \"${FX1_A_REPLAY_ASSETS_DIR}/sensor.bin\"\ncamera_sensor_bin_end:\n.balign 16\n.global camera_tuning_bin, camera_tuning_bin_end\ncamera_tuning_bin:\n.incbin \"${FX1_A_REPLAY_ASSETS_DIR}/tuning.bin\"\ncamera_tuning_bin_end:\n")
  set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/a_replay_bins.S" PROPERTIES
    OBJECT_DEPENDS "${FX1_A_REPLAY_ASSETS_DIR}/sensor.bin;${FX1_A_REPLAY_ASSETS_DIR}/tuning.bin")
  neon_mdf_add_executable(fx1_a_algorithm_replay
    "${NEON_MDF_PATH}/tests/camera_hal/fx1_a_algorithm_replay.c"
    "${CMAKE_CURRENT_BINARY_DIR}/a_replay_bins.S")
  target_include_directories(fx1_a_algorithm_replay PRIVATE "${FX1_A_REPLAY_ASSETS_DIR}")
  target_link_libraries(fx1_a_algorithm_replay PRIVATE neon_mdf::camera_freertos)
endif()
neon_mdf_add_executable(fx1_isp_image Src/main.c)
target_link_libraries(fx1_isp_image PRIVATE neon_mdf::camera_freertos)
set(FX1_IMAGE_FRAME_COUNT "8" CACHE STRING "RAW replay frames; four DMA slots rotate")
if(NOT FX1_IMAGE_FRAME_COUNT MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "FX1_IMAGE_FRAME_COUNT must be a positive integer")
endif()
target_compile_definitions(fx1_isp_image PRIVATE FRAME_COUNT=${FX1_IMAGE_FRAME_COUNT})

set(FX1_IMAGE_WIDTH "2688" CACHE STRING "Even replay input width")
set(FX1_IMAGE_HEIGHT "1520" CACHE STRING "Even replay input height")
target_compile_definitions(fx1_isp_image PRIVATE WIDTH=${FX1_IMAGE_WIDTH}u HEIGHT=${FX1_IMAGE_HEIGHT}u)
option(FX1_IMAGE_INPUT_CROP "Use MAS CFA crop instead of input padding for DDR replay" OFF)
if(FX1_IMAGE_INPUT_CROP)
  target_compile_definitions(fx1_isp_image PRIVATE INPUT_CROP=1)
endif()

option(FX1_CAMERA_IRQ_PORT_PROBE "Build the destructive stopped-device IRQ port test (no image)" OFF)
if(FX1_CAMERA_IRQ_PORT_PROBE)
  neon_mdf_add_executable(fx1_camera_irq_port_probe
    "${NEON_MDF_PATH}/tests/camera_hal/fx1_irq_port_probe.c")
  target_link_libraries(fx1_camera_irq_port_probe PRIVATE neon_mdf::isp_session_fx1 neon_mdf::freertos)
endif()

if(FX1_CAMERA_IRQ_PORT_PROBE)
  # Incbin preserves the handed-off bytes. No runtime JSON or SDK binary decoder.
  set(_bins "${NEON_MDF_PATH}/components/neon_camera_runtime/tuning/imx675")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/camera_package_bins.S"
    ".section .rodata\n.balign 16\n.global camera_sensor_bin, camera_sensor_bin_end\ncamera_sensor_bin:\n.incbin \"${_bins}/fpt.sensormodule.sony_imx675.bin\"\ncamera_sensor_bin_end:\n.balign 16\n.global camera_tuning_bin, camera_tuning_bin_end\ncamera_tuning_bin:\n.incbin \"${_bins}/fpt.tuned.sony_imx675.bin\"\ncamera_tuning_bin_end:\n")
  set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/camera_package_bins.S" PROPERTIES
    OBJECT_DEPENDS "${_bins}/fpt.sensormodule.sony_imx675.bin;${_bins}/fpt.tuned.sony_imx675.bin")
  neon_mdf_add_executable(fx1_3a_package_probe
    "${NEON_MDF_PATH}/tests/camera_hal/fx1_3a_package_probe.c"
    "${CMAKE_CURRENT_BINARY_DIR}/camera_package_bins.S")
  target_link_libraries(fx1_3a_package_probe PRIVATE neon_mdf::camera_runtime neon_mdf::isp_session_fx1)
  neon_mdf_add_executable(fx1_iq_loader_probe
    "${NEON_MDF_PATH}/tests/camera_hal/fx1_iq_loader_probe.c"
    "${CMAKE_CURRENT_BINARY_DIR}/camera_package_bins.S")
  target_link_libraries(fx1_iq_loader_probe PRIVATE neon_mdf::camera_freertos)
  set(FX1_IQ_PROBE_FIRST_RESIDENT "" CACHE STRING "Test-only initial resident override: empty, 0, 1, 2")
  if(NOT FX1_IQ_PROBE_FIRST_RESIDENT STREQUAL "")
    if(NOT FX1_IQ_PROBE_FIRST_RESIDENT MATCHES "^[012]$")
      message(FATAL_ERROR "Probe resident must be 0, 1 or 2")
    endif()
    target_compile_definitions(fx1_iq_loader_probe PRIVATE
      FX1_IQ_PROBE_FIRST_RESIDENT=${FX1_IQ_PROBE_FIRST_RESIDENT} FX1_IQ_PROBE_FRAMES=1u)
  endif()
endif()
