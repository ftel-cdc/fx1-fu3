cmake_minimum_required(VERSION 3.25)
project(net_cam_h264 C ASM)
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
if(NOT NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM")
  message(FATAL_ERROR "NET_CAM_H264 runs on the FPGA camera image (cmake --preset FX1_FPGA_CAM)")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_rtp.cmake)
if(CONFIG_NEON_MDF_NET_NO_SYS)
  message(FATAL_ERROR "NET_CAM_H264 runs on FreeRTOS: CONFIG_NEON_MDF_NET_NO_SYS must be n")
endif()
set(CAM_COMMON ${CMAKE_CURRENT_SOURCE_DIR}/../NET_CAM_STREAM)
# FreeRTOS: FU3 timer tick, FU3 PLIC (MAC, encoder, ISP); tcpip thread of neon_net. FreeRTOSConfig.h is the
# camera examples' one (examples/NET_CAM_STREAM/Inc).
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CAM_COMMON}/Inc)
neon_mdf_add_net()
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_rtp()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# The ISP owner (cam_isp.c, isp_port.c, cam_isp.h), the RTP task (cam_tx.c) and the console ring (cam_log.c)
# are the ones of examples/NET_CAM_STREAM; the ISP owner reuses
# examples/FX1_ISP_FPGA_UART (feature/isp_fx1): 3A mapping, IMX274 exposure writer, IQ profile (iq_tables.h
# generated from its config/profile.csrw), tuning binaries, the FX1 ISP session backend and the 3A/IQ
# archives of neon_camera_runtime.
set(ISP_APP ${CMAKE_CURRENT_SOURCE_DIR}/../FX1_ISP_FPGA_UART)
# Live FOX MIPI start-up of examples/FX1_MIPI_ISP_UART: IMX274 reset and Mode 3 tables (imx274_init.c); the
# receiver set-up is NET_CAM_STREAM's cam_mipi.c.
set(MIPI_APP ${CMAKE_CURRENT_SOURCE_DIR}/../FX1_MIPI_ISP_UART)
set(ISP_DRV ${NEON_MDF_PATH}/components/driver/isp/platform/fx1)
set(ISP_3A ${NEON_MDF_PATH}/components/neon_camera_runtime/algorithms/isp_3a)
set(ISP_GENERATED ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_custom_command(OUTPUT ${ISP_GENERATED}/iq_tables.h
  COMMAND ${CMAKE_COMMAND} -E make_directory ${ISP_GENERATED}
  COMMAND ${Python3_EXECUTABLE} -E -B ${ISP_APP}/tools/generate_iq.py ${ISP_APP}/config/profile.csrw
    ${ISP_GENERATED}/iq_tables.h
  WORKING_DIRECTORY ${ISP_APP}
  DEPENDS ${ISP_APP}/tools/generate_iq.py ${ISP_APP}/config/profile.csrw
  VERBATIM)

neon_mdf_add_executable(net_cam_h264 Src/main.c ${CAM_COMMON}/Src/cam_isp.c ${CAM_COMMON}/Src/cam_mipi.c
  ${CAM_COMMON}/Src/cam_tx.c ${CAM_COMMON}/Src/isp_port.c ${CAM_COMMON}/Src/cam_log.c
  ${ISP_APP}/src/native.c ${MIPI_APP}/src/imx274_control.c ${ISP_APP}/src/profile.c ${ISP_APP}/src/native_bins.S
  ${MIPI_APP}/src/imx274_init.c
  ${ISP_DRV}/fx1_isp_backend.c ${ISP_DRV}/fx1_isp_irq.c ${ISP_DRV}/fx1_isp_profile_txn.c ${ISP_DRV}/fx1_isp_stats.c
  ${ISP_DRV}/fx1_isp_iq_loader.c ${ISP_DRV}/fx1_isp_iq_tables.c
  ${ISP_GENERATED}/iq_tables.h)
target_include_directories(net_cam_h264 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc ${CAM_COMMON}/Inc ${ISP_APP}/src
  ${ISP_GENERATED} ${ISP_3A}/include ${NEON_MDF_PATH}/components/driver ${MIPI_APP}/src) # MIPI_APP last: port.h of ISP_APP
target_compile_definitions(net_cam_h264 PRIVATE IMX274_TIMING_MODE=0)
# .incbin paths of native_bins.S are relative to the ISP example directory.
set_source_files_properties(${ISP_APP}/src/native_bins.S PROPERTIES COMPILE_OPTIONS "-Wa,-I${ISP_APP}")
target_link_libraries(net_cam_h264 PRIVATE neon_mdf::rtp neon_mdf::net neon_mdf::h264enc neon_mdf::freertos
  -Wl,--start-group ${ISP_3A}/lib/fx1/libisp_sdk.a ${ISP_3A}/lib/fx1/libisp_3a.a ${ISP_3A}/lib/fx1/libisp_iq.a
  -Wl,--end-group)
target_compile_options(net_cam_h264 PRIVATE -Wall -Wextra)
# native_owner.inc (included by cam_isp.c) also carries the UART capture helpers of its example.
set_source_files_properties(${CAM_COMMON}/Src/cam_isp.c PROPERTIES COMPILE_OPTIONS -Wno-unused-function)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${ISP_APP}/config/profile.csrw)

# Upload through the camera image's UART monitor and capture the run; the port defaults to
# $FX1_FPGA_UART or the board's CP2102N (tools/fx1_fpga/fx1_fpga_uart.py). The tool sends a key after
# CAM_STREAM_RUN_S seconds (cmake -DCAM_STREAM_RUN_S=...), which stops the stream cleanly.
set(CAM_STREAM_RUN_S 120 CACHE STRING "run-fpga: seconds of streaming before the stop key")
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:net_cam_h264> --until "FX1 APP EXIT" --stop-after-s ${CAM_STREAM_RUN_S}
    --timeout-s 7200
  DEPENDS net_cam_h264
  USES_TERMINAL VERBATIM
)
