set(VP1902_ISP_PROFILE_CSRW
  "${CMAKE_CURRENT_SOURCE_DIR}/../FX1_MIPI_ISP_UART/config/profile.csrw"
  CACHE FILEPATH "Board-proven ISP IQ CSRW profile for VP1902 UNIFIED build")

if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  set(_vp1902_exec_profile "${FX1_VP1902_UNIFIED_EXEC_PROFILE}")
else()
  set(_vp1902_exec_profile "${FX1_VP1902_PROFILE}")
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

add_subdirectory("${NEON_MDF_PATH}/components/driver/runtime_npu"
                 "${CMAKE_CURRENT_BINARY_DIR}/runtime_npu")

set(_vp1902_app_sources vp1902/main.cpp)
set(_vp1902_extra_includes
  "${CMAKE_CURRENT_SOURCE_DIR}/vp1902"
  "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1_VP1902/Include"
  "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1/Include"
  "${NEON_MDF_PATH}/components/driver"
  "${NEON_MDF_PATH}/components/driver/runtime_npu/platform/FX1_VP1902")

if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  set(_vp1902_iq_header "${CMAKE_CURRENT_BINARY_DIR}/vp1902_iq_tables.h")
  set(_vp1902_iq_gen "${CMAKE_CURRENT_SOURCE_DIR}/../FX1_ISP_FPGA_UART/tools/generate_iq.py")
  add_custom_command(
    OUTPUT "${_vp1902_iq_header}"
    COMMAND "${Python3_EXECUTABLE}" -E -B "${_vp1902_iq_gen}"
      "${VP1902_ISP_PROFILE_CSRW}" "${_vp1902_iq_header}"
    DEPENDS "${_vp1902_iq_gen}" "${VP1902_ISP_PROFILE_CSRW}"
    COMMENT "Generating VP1902 ISP IQ header from ${VP1902_ISP_PROFILE_CSRW}")
  set(_vp1902_isp_dir "${NEON_MDF_PATH}/components/driver/isp/platform/fx1")
  set(_vp1902_3a_dir "${NEON_MDF_PATH}/components/neon_camera_runtime/algorithms/isp_3a")
  set(_vp1902_tuning_dir "${NEON_MDF_PATH}/components/neon_camera_runtime/tuning/imx274")
  set(_vp1902_mipi_src_dir "${CMAKE_CURRENT_SOURCE_DIR}/../FX1_MIPI_ISP_UART/src")
  list(APPEND _vp1902_app_sources
    "${_vp1902_iq_header}"
    vp1902/Vp1902IspBridge.c
    vp1902/Vp1902Isp3a.c
    vp1902/vp1902_native_bins.S
    vp1902/Vp1902MipiCsi.c
    vp1902/Vp1902Preprocess.c
    vp1902/Vp1902OutputRing.c
    vp1902/Vp1902GraphRunner.cpp
    "${_vp1902_mipi_src_dir}/imx274_control.c"
    "${_vp1902_isp_dir}/fx1_isp_backend.c"
    "${_vp1902_isp_dir}/fx1_isp_irq.c"
    "${_vp1902_isp_dir}/fx1_isp_profile_txn.c"
    "${_vp1902_isp_dir}/fx1_isp_stats.c"
    "${_vp1902_isp_dir}/fx1_isp_iq_loader.c"
    "${_vp1902_isp_dir}/fx1_isp_iq_tables.c")
  list(APPEND _vp1902_extra_includes
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${_vp1902_3a_dir}/include"
    "${_vp1902_mipi_src_dir}")
  set_source_files_properties(
    vp1902/vp1902_native_bins.S
    PROPERTIES
      COMPILE_OPTIONS "-I${_vp1902_tuning_dir}"
      OBJECT_DEPENDS "${_vp1902_tuning_dir}/fpt.sensormodule.sony_imx274.bin;${_vp1902_tuning_dir}/fpt.tuned.sony_imx274.bin")
  set_source_files_properties(
    vp1902/main.cpp
    vp1902/Vp1902GraphRunner.cpp
    vp1902/Vp1902OutputRing.c
    vp1902/Vp1902Preprocess.c
    vp1902/Vp1902IspBridge.c
    vp1902/Vp1902Isp3a.c
    vp1902/Vp1902MipiCsi.c
    "${_vp1902_mipi_src_dir}/imx274_control.c"
    "${_vp1902_isp_dir}/fx1_isp_backend.c"
    "${_vp1902_isp_dir}/fx1_isp_irq.c"
    "${_vp1902_isp_dir}/fx1_isp_profile_txn.c"
    "${_vp1902_isp_dir}/fx1_isp_stats.c"
    "${_vp1902_isp_dir}/fx1_isp_iq_loader.c"
    "${_vp1902_isp_dir}/fx1_isp_iq_tables.c"
    PROPERTIES COMPILE_OPTIONS "-Os")
endif()

add_executable(runtime_npu_app ${_vp1902_app_sources})
target_include_directories(runtime_npu_app PRIVATE ${_vp1902_extra_includes})
if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  target_compile_options(runtime_npu_app PRIVATE -Os -fmerge-all-constants -msave-restore)
elseif(NOT _vp1902_exec_profile STREQUAL "ISRAM_48K")
  target_compile_options(runtime_npu_app PRIVATE -O2)
endif()
if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  target_link_libraries(runtime_npu_app PRIVATE
    neon_mdf::runtime_npu_vp1902
    neon_mdf_device_FX1_VP1902
    -Wl,--start-group
    "${_vp1902_3a_dir}/lib/fx1/libisp_sdk.a"
    "${_vp1902_3a_dir}/lib/fx1/libisp_3a.a"
    "${_vp1902_3a_dir}/lib/fx1/libisp_iq.a"
    -Wl,--end-group)
else()
  target_link_libraries(runtime_npu_app PRIVATE
    neon_mdf::runtime_npu_vp1902
    neon_mdf_device_FX1_VP1902)
endif()
target_link_options(runtime_npu_app PRIVATE
  "-Wl,-Map=$<TARGET_FILE:runtime_npu_app>.map")
set_property(TARGET runtime_npu_app APPEND PROPERTY LINK_DEPENDS
  "${NEON_MDF_LINKER_SCRIPT}")

set(_vp1902_bin_alias "${CMAKE_CURRENT_BINARY_DIR}/runtime_npu_fpga_unified.bin")
if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  add_custom_command(TARGET runtime_npu_app POST_BUILD
    COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:runtime_npu_app>" "$<TARGET_FILE:runtime_npu_app>.bin"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:runtime_npu_app>.bin" "${_vp1902_bin_alias}"
    COMMAND "${CMAKE_SIZE}" "$<TARGET_FILE:runtime_npu_app>"
    COMMENT "VP1902 UNIFIED FPGA runtime: ELF/BIN/size -> runtime_npu_fpga_unified.bin")
else()
  add_custom_command(TARGET runtime_npu_app POST_BUILD
    COMMAND "${CMAKE_OBJCOPY}" -O binary "$<TARGET_FILE:runtime_npu_app>" "$<TARGET_FILE:runtime_npu_app>.bin"
    COMMAND "${CMAKE_SIZE}" "$<TARGET_FILE:runtime_npu_app>"
    COMMENT "VP1902 runtime probe: ELF/BIN/size")
endif()

add_custom_target(audit_runtime_npu_app
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/audit_vp1902_elf.py"
    --elf "$<TARGET_FILE:runtime_npu_app>"
    --bin "$<TARGET_FILE:runtime_npu_app>.bin"
    --profile "${_vp1902_exec_profile}"
    --work-base "${VP1902_WORK_BASE_RESOLVED}"
    --readelf "${CMAKE_READELF}"
    --objdump "${CMAKE_OBJDUMP}"
  DEPENDS runtime_npu_app
  USES_TERMINAL)
