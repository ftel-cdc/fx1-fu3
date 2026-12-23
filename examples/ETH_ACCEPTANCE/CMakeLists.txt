cmake_minimum_required(VERSION 3.25)
project(eth_acceptance C ASM)

# ETH_ACCEPTANCE: acceptance test of the FTEL Ethernet MAC against the "Target Specification 2026" table
# (IEEE 802.3-2022 MAC, RMII, MDIO, host interfaces, 100 Mbps full duplex). Bare metal on the FPGA board:
#   FX1_FPGA_CAM  camera image Profile 1 (PDI profile1_1812, monitor "CAMERA READY")
#   FX1_FPGA      Ethernet image (PDI eth_irq_timer_0912, monitor "eth>")
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET MATCHES "^FX1_FPGA(_CAM)?$")
  message(FATAL_ERROR "ETH_ACCEPTANCE runs on the FPGA board (cmake --preset FX1_FPGA_CAM or FX1_FPGA)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
if(NOT CONFIG_NEON_MDF_DRIVER_ETH)
  message(FATAL_ERROR "ETH_ACCEPTANCE requires CONFIG_NEON_MDF_DRIVER_ETH=y")
endif()

neon_mdf_add_executable(eth_acceptance
  Src/main.c Src/acc_report.c Src/acc_bench.c Src/acc_registers.c Src/acc_loopback.c Src/acc_errors.c Src/acc_line.c)
target_include_directories(eth_acceptance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
target_compile_options(eth_acceptance PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:eth_acceptance> --until "FX1 APP EXIT" --timeout-s 180
  DEPENDS eth_acceptance
  USES_TERMINAL VERBATIM)
