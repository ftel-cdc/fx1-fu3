cmake_minimum_required(VERSION 3.25)
project(net_mqtt C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
  message(FATAL_ERROR "NET_MQTT requires FX1 (cmake --preset FX1_FPGA for the board)")
endif()
# Same source and Kconfig as examples/NET_TLS, built without TLS (CONFIG_NEON_MDF_TLS=n): MQTT over
# plain TCP, small enough for the 48 KiB application window of the FX1_FPGA image.
set(NET_TLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../NET_TLS)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
neon_mdf_add_net()                       # CONFIG_NEON_MDF_NET_NO_SYS=y, CONFIG_NEON_MDF_NET_MQTT=y
target_include_directories(neon_mdf_lwip PUBLIC ${NET_TLS_DIR}/Inc)

neon_mdf_add_executable(net_mqtt ${NET_TLS_DIR}/Src/main.c)
target_link_libraries(net_mqtt PRIVATE neon_mdf::net)
target_compile_options(net_mqtt PRIVATE -Wall -Wextra)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  set(NET_MQTT_FPGA_PORT "/dev/ttyUSB0" CACHE STRING "UART0 of the VP1902 board (monitor console)")
  add_custom_target(run-fpga
    COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
      --port ${NET_MQTT_FPGA_PORT} --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
      run $<TARGET_FILE:net_mqtt> --loader $<TARGET_FILE:fx1_fpga_loader>
      --until "FX1 APP EXIT" --timeout-s 300
    DEPENDS net_mqtt fx1_fpga_loader
    USES_TERMINAL VERBATIM
  )
endif()
