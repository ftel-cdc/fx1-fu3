get_filename_component(_vp1902_npu_root "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)
get_filename_component(_vp1902_arch_root "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1_VP1902" ABSOLUTE)

add_library(neon_mdf_runtime_npu_vp1902 STATIC
  "${_vp1902_npu_root}/CpuDirectExecutor.cpp"
  "${_vp1902_npu_root}/PostProcYolov8.cpp"
  "${_vp1902_npu_root}/Vp1902YoloPostproc.c")
add_library(neon_mdf::runtime_npu_vp1902 ALIAS neon_mdf_runtime_npu_vp1902)
target_include_directories(neon_mdf_runtime_npu_vp1902 PUBLIC
  "${_vp1902_npu_root}"
  "${_vp1902_npu_root}/core"
  "${_vp1902_npu_root}/hal"
  "${_vp1902_arch_root}/Include")
target_compile_features(neon_mdf_runtime_npu_vp1902 PUBLIC cxx_std_17)
option(FX1_VP1902_GVU_LONG_READ "Enable Q7 GVU long-read boot self-test (32 KiB cap)" ON)
target_compile_definitions(neon_mdf_runtime_npu_vp1902 PUBLIC
  NEON_FX1_FPGA=1
  NEON_CD_SHARED_DRAM=1
  $<$<BOOL:${FX1_VP1902_GVU_LONG_READ}>:NEON_FPGA_GVU_LONG_READ=1>
  $<$<STREQUAL:${FX1_VP1902_PROFILE},UNIFIED>:FX1_VP1902_PROFILE_UNIFIED=1>)
target_compile_options(neon_mdf_runtime_npu_vp1902 PRIVATE
  -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax
  -Os -fmerge-all-constants -msave-restore -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0
  -ffunction-sections -fdata-sections
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit>)
if(NOT (DEFINED FX1_VP1902_PROFILE AND FX1_VP1902_PROFILE STREQUAL "ISRAM_48K"))
  set_source_files_properties(
    "${_vp1902_npu_root}/CpuDirectExecutor.cpp"
    "${_vp1902_npu_root}/Vp1902YoloPostproc.c"
    PROPERTIES COMPILE_OPTIONS "-O2")
endif()
