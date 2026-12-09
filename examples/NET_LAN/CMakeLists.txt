cmake_minimum_required(VERSION 3.25)
project(net_lan C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
  message(FATAL_ERROR "NET_LAN requires FX1 (cmake --preset FX1 for the VP, FX1_FPGA for the board)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  # FreeRTOS: tcpip thread + Ethernet interrupt (FPGA: FU3 timer tick, FU3 PLIC).
  include(${NEON_MDF_PATH}/cmake/freertos.cmake)
  neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
endif()
neon_mdf_add_net()                       # CONFIG_NEON_MDF_NET_NO_SYS=y: bare metal, no FreeRTOS
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)

neon_mdf_add_executable(net_lan Src/main.c)
target_link_libraries(net_lan PRIVATE neon_mdf::net)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  target_link_libraries(net_lan PRIVATE neon_mdf::freertos)
endif()
target_compile_options(net_lan PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  # Upload through the fx1_v2_fpga UART monitor (FX1_FPGA_SYSRAM: through the stage-2 loader) and
  # capture the run (README, "FPGA").
  # The port defaults to $FX1_FPGA_UART or the board's CP2102N (tools/fx1_fpga/fx1_fpga_uart.py).
  add_custom_target(run-fpga
    COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
      --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
      run $<TARGET_FILE:net_lan> --loader $<TARGET_FILE:fx1_fpga_loader>
      --until "FX1 APP EXIT" --timeout-s 900
    DEPENDS net_lan fx1_fpga_loader
    USES_TERMINAL VERBATIM
  )
else()
  include(${NEON_MDF_PATH}/cmake/runners/fx1-vp.cmake)
  add_custom_target(run-vp
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_vp.py
      --vp "${NEON_FX1_VP_EXECUTABLE}"
      --elf $<TARGET_FILE:net_lan>
      --output ${CMAKE_CURRENT_BINARY_DIR}/vp
    DEPENDS net_lan
    USES_TERMINAL VERBATIM
  )
endif()
