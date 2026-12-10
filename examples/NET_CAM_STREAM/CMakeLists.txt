cmake_minimum_required(VERSION 3.25)
project(net_cam_stream C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM")
  message(FATAL_ERROR "NET_CAM_STREAM runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_rtp.cmake)
neon_mdf_add_net()                       # CONFIG_NEON_MDF_NET_NO_SYS=y: bare metal (no interrupt on this image)
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_rtp()

neon_mdf_add_executable(net_cam_stream Src/main.c Src/cam_isp.c)
target_include_directories(net_cam_stream PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
target_link_libraries(net_cam_stream PRIVATE neon_mdf::rtp neon_mdf::net neon_mdf::h264enc)
target_compile_options(net_cam_stream PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Upload through the camera image's UART monitor and capture the run; the port defaults to
# $FX1_FPGA_UART or the board's CP2102N (tools/fx1_fpga/fx1_fpga_uart.py). The tool sends a key after
# CAM_STREAM_RUN_S seconds (cmake -DCAM_STREAM_RUN_S=...), which stops the stream cleanly.
set(CAM_STREAM_RUN_S 120 CACHE STRING "run-fpga: seconds of streaming before the stop key")
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:net_cam_stream> --until "FX1 APP EXIT" --stop-after-s ${CAM_STREAM_RUN_S}
    --timeout-s 7200
  DEPENDS net_cam_stream
  USES_TERMINAL VERBATIM
)
