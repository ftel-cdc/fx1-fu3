cmake_minimum_required(VERSION 3.25)
project(net_cam_webrtc C ASM)

# NET_CAM_WEBRTC: live camera to MediaMTX over WebRTC (WHIP), FX1 FPGA camera image Profile 1, FreeRTOS.
# IMX274 -> FOX D-PHY/CSI-2 -> FOX ISP CH0 (IQ profile + AEC/AWB, I420 1920x1072) -> SISLAB H.264 -> neon_webrtc
# (libpeer: ICE, DTLS 1.2, SRTP AEAD_AES_128_GCM on the AES-GCM engine) -> lwIP -> FTEL MAC. See README.md.
get_filename_component(NEON_MDF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../neon-mdf" ABSOLUTE)
# ISRAM (.fast, 48 KiB) for the steady state: the camera owner, 3A, the Ethernet TX path, bignum_core and SHA-256;
# the rest of the mbedTLS public-key code (one DTLS handshake per session) runs from the window
# (Source/gcc/fx1_fpga_fast.ld.inc).
set(NEON_MDF_FX1_LINKER_DEFINES FX1_FPGA_FAST_TLS_PK_IN_WINDOW)
include(${NEON_MDF_PATH}/tools/cmake/project.cmake)
# Camera owner + WebRTC + mbedTLS DTLS + lwIP + H.264 is larger than the monitor's 200 KiB window. Targets (both
# through the stage-2 loader):
#   FX1_FPGA_CAM_DDR (default, PDI profile1_crypto_1712 on): image in the executable DDR4, the handshake-only code
#     (mbedTLS handshake, TCP, ICE/SDP) runs there, the steady state stays in the window and the ISRAM;
#   FX1_FPGA_CAM_SYSRAM: .text in the window (full: needs the trimmed sdkconfig), the rest above it in the SYSRAM;
#     PDI profile1_crypto_1512 needs CONFIG_NEON_MDF_DRIVER_AES_GCM_DMA off (no AES DMA controller there).
if(NOT NEON_MDF_TARGET MATCHES "^FX1_FPGA_CAM_(DDR|SYSRAM)$")
  message(FATAL_ERROR "NET_CAM_WEBRTC runs on the FPGA camera image Profile 1: cmake --preset FX1_FPGA_CAM_DDR")
endif()
include(${CMAKE_BINARY_DIR}/config/sdkconfig.cmake)
if(CONFIG_NEON_MDF_NET_NO_SYS)
  message(FATAL_ERROR "NET_CAM_WEBRTC runs on FreeRTOS: CONFIG_NEON_MDF_NET_NO_SYS must be n")
endif()
include(${NEON_MDF_PATH}/cmake/neon_net.cmake)
include(${NEON_MDF_PATH}/cmake/neon_tls.cmake)
include(${NEON_MDF_PATH}/cmake/neon_webrtc.cmake)
include(${NEON_MDF_PATH}/cmake/freertos.cmake)
neon_mdf_add_freertos(${NEON_MDF_TARGET} ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_net()
# Inc/lwipopts_app.h (lwIP pools) and Inc/neon_tls_mbedtls_config_app.h (mbedTLS trimmed to what WebRTC uses):
# neon_mdf_lwip is linked by the mbedTLS library too.
target_include_directories(neon_mdf_lwip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/Inc)
neon_mdf_add_tls()
neon_mdf_add_webrtc()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Camera owner of examples/NET_CAM_STREAM (cam_isp.c, cam_mipi.c, isp_port.c, console ring cam_log.c), which
# reuses examples/FX1_ISP_FPGA_UART (3A mapping, IMX274 exposure writer, IQ profile generated from its
# config/profile.csrw, tuning binaries, ISP session backend, 3A/IQ archives) and the IMX274 start-up tables of
# examples/FX1_MIPI_ISP_UART. Same list as examples/NET_CAM_H264 without the RTP task.
set(CAM_COMMON ${CMAKE_CURRENT_SOURCE_DIR}/../NET_CAM_STREAM)
set(ISP_APP ${CMAKE_CURRENT_SOURCE_DIR}/../FX1_ISP_FPGA_UART)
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

neon_mdf_add_executable(net_cam_webrtc Src/main.c Src/cam_whip.c
  ${CAM_COMMON}/Src/cam_isp.c ${CAM_COMMON}/Src/cam_mipi.c ${CAM_COMMON}/Src/isp_port.c ${CAM_COMMON}/Src/cam_log.c
  ${ISP_APP}/src/native.c ${MIPI_APP}/src/imx274_control.c ${ISP_APP}/src/profile.c ${ISP_APP}/src/native_bins.S
  ${MIPI_APP}/src/imx274_init.c
  ${ISP_DRV}/fx1_isp_backend.c ${ISP_DRV}/fx1_isp_irq.c ${ISP_DRV}/fx1_isp_profile_txn.c ${ISP_DRV}/fx1_isp_stats.c
  ${ISP_DRV}/fx1_isp_iq_loader.c ${ISP_DRV}/fx1_isp_iq_tables.c
  ${ISP_GENERATED}/iq_tables.h)
target_include_directories(net_cam_webrtc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Inc ${CAM_COMMON}/Inc ${ISP_APP}/src
  ${ISP_GENERATED} ${ISP_3A}/include ${NEON_MDF_PATH}/components/driver ${MIPI_APP}/src) # MIPI_APP last: port.h of ISP_APP
target_compile_definitions(net_cam_webrtc PRIVATE IMX274_TIMING_MODE=0)
# .incbin paths of native_bins.S are relative to the ISP example directory.
set_source_files_properties(${ISP_APP}/src/native_bins.S PROPERTIES COMPILE_OPTIONS "-Wa,-I${ISP_APP}")
# native_owner.inc (included by cam_isp.c) also carries the UART capture helpers of its example.
set_source_files_properties(${CAM_COMMON}/Src/cam_isp.c PROPERTIES COMPILE_OPTIONS -Wno-unused-function)
target_link_libraries(net_cam_webrtc PRIVATE neon_mdf::webrtc neon_mdf::tls neon_mdf::net neon_mdf::h264enc
  neon_mdf::freertos
  -Wl,--start-group ${ISP_3A}/lib/fx1/libisp_sdk.a ${ISP_3A}/lib/fx1/libisp_3a.a ${ISP_3A}/lib/fx1/libisp_iq.a
  -Wl,--end-group)
target_compile_options(net_cam_webrtc PRIVATE -Wall -Wextra)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${ISP_APP}/config/profile.csrw)

# Load through the camera monitor and the stage-2 loader, capture the console; the tool sends a key after
# CAM_WEBRTC_RUN_S seconds of run (cmake -DCAM_WEBRTC_RUN_S=...), which stops the stream and deletes the WHIP
# session.
set(CAM_WEBRTC_RUN_S 120 CACHE STRING "run-fpga: seconds after the application started before the stop key")
add_custom_target(run-fpga
  COMMAND ${Python3_EXECUTABLE} ${NEON_MDF_PATH}/tools/fx1_fpga/fx1_fpga_uart.py
    --log ${CMAKE_CURRENT_BINARY_DIR}/fpga/console.log
    run $<TARGET_FILE:net_cam_webrtc> --loader $<TARGET_FILE:fx1_fpga_loader> --until "FX1 APP EXIT"
    --stop-after-s ${CAM_WEBRTC_RUN_S} --timeout-s 7200
  DEPENDS net_cam_webrtc fx1_fpga_loader
  USES_TERMINAL VERBATIM)
