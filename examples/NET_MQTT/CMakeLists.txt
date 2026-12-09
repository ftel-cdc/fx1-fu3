cmake_minimum_required(VERSION 3.25)
project(net_mqtt C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
  message(FATAL_ERROR "NET_MQTT requires FX1 (cmake --preset FX1_FPGA for the board)")
endif()
# Same source and Kconfig as examples/NET_TLS, built without TLS (CONFIG_NEON_MDF_TLS=n): MQTT over
# plain TCP (broker.emqx.io:1883).
set(NET_TLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../NET_TLS)
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  # FreeRTOS: tcpip thread + Ethernet interrupt; NET_TLS's FreeRTOSConfig.h.
  include(${NEON_MDF_PATH}/cmake/freertos.cmake)
  neon_mdf_add_freertos(${NEON_MDF_TARGET} ${NET_TLS_DIR}/Inc)
endif()
neon_mdf_add_net()                       # CONFIG_NEON_MDF_NET_MQTT=y
target_include_directories(neon_mdf_lwip PUBLIC ${NET_TLS_DIR}/Inc)

neon_mdf_add_executable(net_mqtt ${NET_TLS_DIR}/Src/main.c)
target_link_libraries(net_mqtt PRIVATE neon_mdf::net)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  target_link_libraries(net_mqtt PRIVATE neon_mdf::freertos)
endif()
target_compile_options(net_mqtt PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  # Port: $FX1_FPGA_UART or the board's CP2102N (tools/fx1_fpga/fx1_fpga_uart.py).
  add_custom_target(run-fpga
    COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
      --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
      run $<TARGET_FILE:net_mqtt> --loader $<TARGET_FILE:fx1_fpga_loader>
      --until "FX1 APP EXIT" --timeout-s 300
    DEPENDS net_mqtt fx1_fpga_loader
    USES_TERMINAL VERBATIM
  )
endif()
