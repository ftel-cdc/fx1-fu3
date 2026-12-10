cmake_minimum_required(VERSION 3.25)
project(net_rtp_raw C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  message(FATAL_ERROR "NET_RTP_RAW runs on the FPGA board (cmake --preset FX1_FPGA)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_rtp.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_net()
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_rtp()

neon_mdf_add_executable(net_rtp_raw Src/main.c)
target_link_libraries(net_rtp_raw PRIVATE neon_mdf::rtp neon_mdf::net neon_mdf::freertos)
target_compile_options(net_rtp_raw PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
# Upload through the fx1_v2_fpga UART monitor and capture the run; the port defaults to $FX1_FPGA_UART
# or the board's CP2102N (tools/fx1_fpga/fx1_fpga_uart.py).
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:net_rtp_raw> --until "FX1 APP EXIT" --timeout-s 3600
  DEPENDS net_rtp_raw
  USES_TERMINAL VERBATIM
)
