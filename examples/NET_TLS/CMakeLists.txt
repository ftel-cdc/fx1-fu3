cmake_minimum_required(VERSION 3.25)
project(net_tls C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
  message(FATAL_ERROR "NET_TLS requires FX1 (cmake --preset FX1)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_tls.cmake)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  # FreeRTOS: tcpip thread + Ethernet interrupt (FPGA: FU3 timer tick, FU3 PLIC).
  include(${NEON_MDF_PATH}/cmake/freertos.cmake)
  neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
endif()
neon_mdf_add_net()
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_tls()                       # lwIP altcp TLS on mbedTLS 3.6

neon_mdf_add_executable(net_tls Src/main.c Src/test_pki.c)
target_include_directories(net_tls PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
target_link_libraries(net_tls PRIVATE neon_mdf::net neon_mdf::tls)
if(NOT CONFIG_NEON_MDF_NET_NO_SYS)
  target_link_libraries(net_tls PRIVATE neon_mdf::freertos)
endif()
target_compile_options(net_tls PRIVATE -Wall -Wextra)

if(CONFIG_NET_TLS_REMOTE)
  # The CA bundle of the remote servers, embedded as a NUL-terminated PEM string.
  set(_ca "${CMAKE_CURRENT_SOURCE_DIR}/${CONFIG_NET_TLS_CA_FILE}")
  if(NOT EXISTS "${_ca}")
    message(FATAL_ERROR "CONFIG_NET_TLS_CA_FILE: ${_ca} not found")
  endif()
  file(READ "${_ca}" _ca_text)
  string(REPLACE "\\" "\\\\" _ca_text "${_ca_text}")
  string(REPLACE "\"" "\\\"" _ca_text "${_ca_text}")
  string(REPLACE "\n" "\\n\"\n    \"" _ca_text "${_ca_text}")
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/net_tls_ca.h"
    "/* Generated from ${CONFIG_NET_TLS_CA_FILE}; do not edit. */\n"
    "#include <stddef.h>\n"
    "static const char net_tls_ca_pem[] =\n    \"${_ca_text}\";\n"
    "static const size_t net_tls_ca_pem_size = sizeof(net_tls_ca_pem);\n")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ca}")
  target_include_directories(net_tls PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
if(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM")
  # Camera image Profile 1 (crypto engines, CONFIG_NEON_MDF_TLS_HW_CRYPTO in sdkconfig.FX1_FPGA_CAM): the
  # image fits the monitor's 200 KiB window and is loaded directly, like the camera examples.
  add_custom_target(run-fpga
    COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
      --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
      run $<TARGET_FILE:net_tls> --until "FX1 APP EXIT" --timeout-s 900
    DEPENDS net_tls
    USES_TERMINAL VERBATIM
  )
elseif(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  # FX1_FPGA: one image in the monitor's 200 KiB window; FX1_FPGA_SYSRAM: .text in the window,
  # .rodata/.data above it, through the stage-2 loader. Port: $FX1_FPGA_UART or the board's CP2102N.
  add_custom_target(run-fpga
    COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
      --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
      run $<TARGET_FILE:net_tls> --loader $<TARGET_FILE:fx1_fpga_loader>
      --until "FX1 APP EXIT" --timeout-s 900
    DEPENDS net_tls fx1_fpga_loader
    USES_TERMINAL VERBATIM
  )
else()
  include(${NEON_MDF_PATH}/cmake/runners/fx1-vp.cmake)
  add_custom_target(run-vp
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_vp.py
      --vp "${NEON_FX1_VP_EXECUTABLE}"
      --elf $<TARGET_FILE:net_tls>
      --output ${CMAKE_CURRENT_BINARY_DIR}/vp
    DEPENDS net_tls
    USES_TERMINAL VERBATIM
  )
endif()
