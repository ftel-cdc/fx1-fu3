# Video codec drivers. encode/ is the h264enc driver for the SISLAB H.264 2.4.0 encoder, copied
# unchanged from the FX1 H.264 SDK (sdk/video/encode) plus the Neon FX1 HAL
# (h264enc_hal_neon_fx1.c); decode/ is a placeholder. neon_video.h is the Neon driver API over them
# (last block below). See README.md.
#
# Like the FTEL ISP component, h264enc is an OS-independent library of its own, enabled by Kconfig
# and linked by the application:
#   target_link_libraries(app PRIVATE neon_mdf::h264enc)
# Its headers keep the SDK names: #include "h264enc.h", "h264enc_workaround.h",
# "h264enc_hal_neon_fx1.h".
if(CONFIG_NEON_MDF_H264ENC)
  if(NOT NEON_MDF_TARGET_${NEON_MDF_TARGET}_FAMILY STREQUAL "FX1")
    message(FATAL_ERROR "components/driver/video: h264enc currently requires the FX1 platform")
  endif()
  set(_h264enc_dir ${CMAKE_CURRENT_SOURCE_DIR}/encode)
  add_library(neon_mdf_h264enc STATIC
    ${_h264enc_dir}/h264enc.c
    ${_h264enc_dir}/h264enc_workaround.c
    # Neon: WA1 in place (zero copy) for RTP: chunk -> NAL units pointing into the output buffer
    # (port of fx1_v2_fpga camera_bringup/fw/net_rtp/fx1_nal.c).
    ${_h264enc_dir}/h264enc_split.c
    # FX1 FPGA H.264 image HAL (SYSRAM/DDR4 windows, mcycle) and the Neon BSP HAL; unused ones are
    # dropped by --gc-sections. h264enc_hal_linux_uio.c needs POSIX and is not built here.
    ${_h264enc_dir}/h264enc_hal_fx1.c
    ${_h264enc_dir}/h264enc_hal_neon_fx1.c
  )
  add_library(neon_mdf::h264enc ALIAS neon_mdf_h264enc)
  if(CONFIG_NEON_MDF_H264ENC_DEBUG)
    target_sources(neon_mdf_h264enc PRIVATE ${_h264enc_dir}/h264enc_debug.c)
  else()
    # h264enc_debug.h then provides inline stubs (h264enc_strerror still works).
    target_compile_definitions(neon_mdf_h264enc PUBLIC H264ENC_DEBUG=0)
  endif()
  target_include_directories(neon_mdf_h264enc PUBLIC ${_h264enc_dir})
  target_link_libraries(neon_mdf_h264enc PUBLIC ${NEON_MDF_DEVICE_TARGET} neon_mdf_kconfig)
  target_compile_features(neon_mdf_h264enc PUBLIC c_std_11)
  # The SDK is -Wall -Wextra -Werror clean with riscv-none-elf-gcc 14.2; keep the warnings visible.
  target_compile_options(neon_mdf_h264enc PRIVATE -Wall -Wextra)
endif()

# Neon video driver (video/neon_video.h, CONFIG_NEON_MDF_DRIVER_VIDEO, which selects h264enc). Like the
# other drivers it is compiled into neon_mdf_driver from platform/<family>/neon_video.c; the FX1 backend
# wraps h264enc, so neon_mdf_driver links it (PRIVATE: the public header does not expose h264enc).
#   #include "video/neon_video.h"
if(CONFIG_NEON_MDF_DRIVER_VIDEO)
  if(NOT TARGET neon_mdf_h264enc)
    message(FATAL_ERROR "components/driver/video: NEON_MDF_DRIVER_VIDEO needs NEON_MDF_H264ENC")
  endif()
  neon_mdf_driver_select_family_source(
    REQUIRED TARGET neon_mdf_driver PERIPHERAL video
    SOURCES FX1 ${CMAKE_CURRENT_LIST_DIR}/platform/fx1/neon_video.c)
  target_link_libraries(neon_mdf_driver PRIVATE neon_mdf_h264enc)
endif()
