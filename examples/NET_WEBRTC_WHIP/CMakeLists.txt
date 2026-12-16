cmake_minimum_required(VERSION 3.25)
project(net_webrtc_whip C ASM)

# NET_WEBRTC_WHIP: H.264 test pattern published to MediaMTX over WebRTC (WHIP), FX1 FPGA camera Profile 1.
# Stack: neon_net (lwIP), neon_tls (mbedTLS DTLS 1.2 + SRTP AEAD_AES_128_GCM on the AES-GCM engine), neon_webrtc
# (libpeer submodule + patches, WHIP), neon_video (SISLAB H.264). See README.md.
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
# The image (WebRTC + mbedTLS DTLS + lwIP + H.264, about 250 KiB) exceeds the monitor's 200 KiB window: target
# FX1_FPGA_CAM_SYSRAM keeps .text there and loads the rest above it through the stage-2 loader.
if(NOT NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM_SYSRAM")
  message(FATAL_ERROR "NET_WEBRTC_WHIP runs on the FPGA camera image Profile 1: cmake --preset FX1_FPGA_CAM_SYSRAM")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_tls.cmake)
include(${NEON_MDF_PATH}/cmake/neon_webrtc.cmake)
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_net()
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_tls()
neon_mdf_add_webrtc()

neon_mdf_add_executable(net_webrtc_whip Src/main.c)
target_include_directories(net_webrtc_whip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
target_link_libraries(net_webrtc_whip PRIVATE neon_mdf::webrtc neon_mdf::tls neon_mdf::net neon_mdf::h264enc
  neon_mdf::freertos)
target_compile_options(net_webrtc_whip PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:net_webrtc_whip> --loader $<TARGET_FILE:fx1_fpga_loader> --until "FX1 APP EXIT"
    --timeout-s 600
  DEPENDS net_webrtc_whip fx1_fpga_loader
  USES_TERMINAL VERBATIM)
