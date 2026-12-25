# Bare-metal CVA6 profiles for Huins MFP-VP1902-S. These are intentionally
# separate from the VP_FX1_V3.0 FreeRTOS BSP.
set(FX1_VP1902_PROFILE "ISRAM_48K" CACHE STRING
    "VP1902 image profile: BRAM_200K, ISRAM_48K, or UNIFIED")
set_property(CACHE FX1_VP1902_PROFILE PROPERTY STRINGS BRAM_200K ISRAM_48K UNIFIED)
option(FX1_VP1902_UNIFIED_PDI "A combined ISP+NPU VP1902 PDI is available for this build" OFF)
set(FX1_VP1902_UNIFIED_PDI_FILE
    "/home/shared/fx1_fpga/runs/profile2_ddr3_2412/m_fpt_fx1_camera_board_top.pdi"
    CACHE FILEPATH "FPGA-server path to the combined ISP+NPU VP1902 PDI")
set(FX1_VP1902_UNIFIED_EXEC_PROFILE "BRAM_200K" CACHE STRING
    "Executable region for a confirmed unified PDI")
set_property(CACHE FX1_VP1902_UNIFIED_EXEC_PROFILE PROPERTY STRINGS BRAM_200K ISRAM_48K)

# VP_MIRROR (default): 1-to-1 mirror of VP_FX1_V3.0 0x80000000..0x8FFFFFFF mapped onto
# PL DDR4 0xD0000000..0xDFFFFFFF (+0x50000000). ISP_EX and COMPACT retained for compatibility.
set(VP1902_CH2_LAYOUT "VP_MIRROR" CACHE STRING "VP1902 PL DDR4 layout: VP_MIRROR, ISP_EX, or COMPACT")
set_property(CACHE VP1902_CH2_LAYOUT PROPERTY STRINGS VP_MIRROR ISP_EX COMPACT)
if(VP1902_CH2_LAYOUT STREQUAL "VP_MIRROR")
  set(_vp1902_work_default      0xD1500000)
  set(_vp1902_ch2_default       0xD1000000)
  set(_vp1902_ch2_stride_default 0x0012C000)
  set(_vp1902_rgb_arch_default  0xD1600000)
  set(_vp1902_nchw_default      0xD1800000)
  set(_vp1902_out_default       0xD2000000)
  set(_vp1902_out_len_default   0x02000000)
  set(_vp1902_npu_work_default  0xD8000000)
  set(_vp1902_npu_work_len      0x04000000)
  set(_vp1902_model_default     0xDC000000)
  set(_vp1902_model_len_default 0x03000000)
  set(_vp1902_arena_default     0xDF000000)
  set(_vp1902_arena_len_default 0x01000000)
elseif(VP1902_CH2_LAYOUT STREQUAL "ISP_EX")
  set(_vp1902_work_default      0xD1000000)
  set(_vp1902_ch2_default       0xD3400000)
  set(_vp1902_ch2_stride_default 0x00200000)
  set(_vp1902_rgb_arch_default  0xD3C00000)
  set(_vp1902_nchw_default      0xD4000000)
  set(_vp1902_out_default       0xD5000000)
  set(_vp1902_out_len_default   0x02000000)
  set(_vp1902_npu_work_default  0xD8000000)
  set(_vp1902_npu_work_len      0x04000000)
  set(_vp1902_model_default     0xDC000000)
  set(_vp1902_model_len_default 0x03000000)
  set(_vp1902_arena_default     0xDF000000)
  set(_vp1902_arena_len_default 0x01000000)
elseif(VP1902_CH2_LAYOUT STREQUAL "COMPACT")
  set(_vp1902_work_default      0xD1000000)
  set(_vp1902_ch2_default       0xD4000000)
  set(_vp1902_ch2_stride_default 0x0012C000)
  set(_vp1902_rgb_arch_default  0xD4600000)
  set(_vp1902_nchw_default      0xD4800000)
  set(_vp1902_out_default       0xD5000000)
  set(_vp1902_out_len_default   0x02000000)
  set(_vp1902_npu_work_default  0xD8000000)
  set(_vp1902_npu_work_len      0x04000000)
  set(_vp1902_model_default     0xDC000000)
  set(_vp1902_model_len_default 0x03000000)
  set(_vp1902_arena_default     0xDF000000)
  set(_vp1902_arena_len_default 0x01000000)
else()
  message(FATAL_ERROR "VP1902_CH2_LAYOUT must be VP_MIRROR, ISP_EX, or COMPACT")
endif()

set(VP1902_CH2_BASE_OVERRIDE "" CACHE STRING "Optional VP1902 CH2 RGB base override")
set(VP1902_CH2_STRIDE_OVERRIDE "" CACHE STRING "Optional VP1902 CH2 slot-stride override")
set(VP1902_NCHW_BASE_OVERRIDE "" CACHE STRING "Optional VP1902 NCHW base override")
set(VP1902_MODEL_BASE "" CACHE STRING "Optional VP1902 model package base override (default 0xDC000000)")

set(VP1902_WORK_BASE_LD "${_vp1902_work_default}")
set(VP1902_CH2_BASE_LD "${_vp1902_ch2_default}")
set(VP1902_CH2_STRIDE_LD "${_vp1902_ch2_stride_default}")
set(VP1902_RGB_ARCH_BASE_LD "${_vp1902_rgb_arch_default}")
set(VP1902_NCHW_BASE_LD "${_vp1902_nchw_default}")
set(VP1902_OUT_BASE_LD "${_vp1902_out_default}")
set(VP1902_OUT_LENGTH_LD "${_vp1902_out_len_default}")
set(VP1902_NPU_WORK_BASE_LD "${_vp1902_npu_work_default}")
set(VP1902_NPU_WORK_LENGTH_LD "${_vp1902_npu_work_len}")
set(VP1902_MODEL_BASE_LD "${_vp1902_model_default}")
set(VP1902_MODEL_LENGTH_LD "${_vp1902_model_len_default}")
set(VP1902_ARENA_BASE_LD "${_vp1902_arena_default}")
set(VP1902_ARENA_LENGTH_LD "${_vp1902_arena_len_default}")

if(VP1902_CH2_BASE_OVERRIDE)
  set(VP1902_CH2_BASE_LD "${VP1902_CH2_BASE_OVERRIDE}")
endif()
if(VP1902_CH2_STRIDE_OVERRIDE)
  set(VP1902_CH2_STRIDE_LD "${VP1902_CH2_STRIDE_OVERRIDE}")
endif()
if(VP1902_NCHW_BASE_OVERRIDE)
  set(VP1902_NCHW_BASE_LD "${VP1902_NCHW_BASE_OVERRIDE}")
endif()
if(VP1902_MODEL_BASE)
  set(VP1902_MODEL_BASE_LD "${VP1902_MODEL_BASE}")
endif()

math(EXPR _vp1902_ch2_end "${VP1902_CH2_BASE_LD} + 4 * ${VP1902_CH2_STRIDE_LD}")
math(EXPR _vp1902_ch2_bytes "0x0012C000")
math(EXPR _vp1902_ch2_align "${VP1902_CH2_BASE_LD} % 16")
if(VP1902_CH2_STRIDE_LD LESS _vp1902_ch2_bytes)
  message(FATAL_ERROR "VP1902 CH2 stride must fit the 640x640 RGB888 payload (0x12C000 bytes)")
endif()
if(NOT _vp1902_ch2_align EQUAL 0)
  message(FATAL_ERROR "VP1902 CH2 base must be 16-byte aligned")
endif()
if(NOT VP1902_CH2_BASE_LD LESS VP1902_NCHW_BASE_LD OR
   NOT _vp1902_ch2_end LESS_EQUAL VP1902_NCHW_BASE_LD)
  message(FATAL_ERROR "VP1902 CH2 slots must fit before the configured NCHW region")
endif()
if(NOT VP1902_NCHW_BASE_LD LESS VP1902_OUT_BASE_LD)
  message(FATAL_ERROR "VP1902 NCHW region must precede the OUT region")
endif()
math(EXPR _vp1902_nchw_available "${VP1902_OUT_BASE_LD} - ${VP1902_NCHW_BASE_LD}")
if(_vp1902_nchw_available LESS _vp1902_ch2_bytes)
  message(FATAL_ERROR "VP1902 NCHW region must fit one 640x640 INT8 tensor (0x12C000 bytes)")
endif()
math(EXPR _vp1902_ch2_len "4 * ${VP1902_CH2_STRIDE_LD}" OUTPUT_FORMAT HEXADECIMAL)
math(EXPR _vp1902_nchw_len "${VP1902_OUT_BASE_LD} - ${VP1902_NCHW_BASE_LD}" OUTPUT_FORMAT HEXADECIMAL)
set(VP1902_CH2_LENGTH_LD "${_vp1902_ch2_len}")
set(VP1902_NCHW_LENGTH_LD "${_vp1902_nchw_len}")

if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  if(NOT FX1_VP1902_UNIFIED_PDI OR NOT FX1_VP1902_UNIFIED_PDI_FILE)
    message(FATAL_ERROR
      "UNIFIED requires -DFX1_VP1902_UNIFIED_PDI=ON and an FPGA-server PDI path")
  endif()
  if(NOT IS_ABSOLUTE "${FX1_VP1902_UNIFIED_PDI_FILE}")
    message(FATAL_ERROR "UNIFIED PDI server path must be absolute: ${FX1_VP1902_UNIFIED_PDI_FILE}")
  endif()
  set(_vp1902_unified_pdi "${FX1_VP1902_UNIFIED_PDI_FILE}")
  message(STATUS "Unified PDI for Vivado server: ${_vp1902_unified_pdi}")
  set(_vp1902_exec_profile "${FX1_VP1902_UNIFIED_EXEC_PROFILE}")
elseif(FX1_VP1902_PROFILE STREQUAL "BRAM_200K" OR FX1_VP1902_PROFILE STREQUAL "ISRAM_48K")
  set(_vp1902_exec_profile "${FX1_VP1902_PROFILE}")
else()
  message(FATAL_ERROR "FX1_VP1902_PROFILE must be BRAM_200K, ISRAM_48K, or UNIFIED")
endif()

set(_vp1902_root "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1_VP1902")
if(_vp1902_exec_profile STREQUAL "BRAM_200K")
  set(NEON_MDF_LINKER_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/fx1_vp1902_bram200k.ld")
  configure_file("${_vp1902_root}/Source/gcc/fx1_vp1902_bram200k.ld.in"
    "${NEON_MDF_LINKER_SCRIPT}" @ONLY)
  set(_vp1902_profile_define FX1_VP1902_PROFILE_BRAM_200K=1)
else()
  set(NEON_MDF_LINKER_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/fx1_vp1902_isram48k.ld")
  configure_file("${_vp1902_root}/Source/gcc/fx1_vp1902_isram48k.ld.in"
    "${NEON_MDF_LINKER_SCRIPT}" @ONLY)
  set(_vp1902_profile_define FX1_VP1902_PROFILE_ISRAM_48K=1)
endif()

add_library(neon_mdf_device_FX1_VP1902 STATIC
  "${_vp1902_root}/Source/gcc/startup_FX1_VP1902.S"
  "${_vp1902_root}/Source/fx1_vp1902_fw.c"
  "${_vp1902_root}/Source/fx1_vp1902_libc.c")
target_include_directories(neon_mdf_device_FX1_VP1902 PUBLIC
  "${_vp1902_root}/Include")
target_compile_definitions(neon_mdf_device_FX1_VP1902 PUBLIC
  FX1_VP1902 NEON_MDF_ARCH_RISCV "${_vp1902_profile_define}"
  FX1_ISP_TARGET_COMMON_VER_ID=0x00010008u
  FX1_VP1902_WORK_BASE=${VP1902_WORK_BASE_LD}u
  FX1_VP1902_CH2_RGB_BASE=${VP1902_CH2_BASE_LD}u
  FX1_VP1902_CH2_RGB_STRIDE=${VP1902_CH2_STRIDE_LD}u
  FX1_ISP_CH2_RGB_BASE=${VP1902_CH2_BASE_LD}u
  FX1_ISP_CH2_RGB_SLOT_STRIDE=${VP1902_CH2_STRIDE_LD}u
  FX1_VP1902_RGB_ARCHIVE_BASE=${VP1902_RGB_ARCH_BASE_LD}u
  FX1_VP1902_NCHW_BASE=${VP1902_NCHW_BASE_LD}u
  FX1_VP1902_NCHW_SIZE=${VP1902_NCHW_LENGTH_LD}u
  FX1_VP1902_OUT_BASE=${VP1902_OUT_BASE_LD}u
  FX1_VP1902_OUT_SIZE=${VP1902_OUT_LENGTH_LD}u
  FX1_VP1902_NPU_WORK_BASE=${VP1902_NPU_WORK_BASE_LD}u
  FX1_VP1902_NPU_WORK_SIZE=${VP1902_NPU_WORK_LENGTH_LD}u
  FX1_VP1902_MODEL_DDR_BASE=${VP1902_MODEL_BASE_LD}u
  FX1_VP1902_MODEL_DDR_SIZE=${VP1902_MODEL_LENGTH_LD}u
  FX1_VP1902_ARENA_BASE=${VP1902_ARENA_BASE_LD}u
  FX1_VP1902_ARENA_SIZE=${VP1902_ARENA_LENGTH_LD}u)
if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  target_compile_definitions(neon_mdf_device_FX1_VP1902 PUBLIC FX1_VP1902_PROFILE_UNIFIED=1)
endif()
target_compile_options(neon_mdf_device_FX1_VP1902 PUBLIC
  -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax
  -Os -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0
  -ffunction-sections -fdata-sections)
target_link_options(neon_mdf_device_FX1_VP1902 INTERFACE
  -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax
  -nostdlib -nostartfiles -Wl,--build-id=none -Wl,--no-relax -Wl,-u,_start
  -Wl,--gc-sections "-T${NEON_MDF_LINKER_SCRIPT}")
target_link_libraries(neon_mdf_device_FX1_VP1902 INTERFACE gcc)

set(NEON_MDF_DEVICE_TARGET neon_mdf_device_FX1_VP1902 PARENT_SCOPE)
set(NEON_MDF_LINKER_SCRIPT "${NEON_MDF_LINKER_SCRIPT}" PARENT_SCOPE)
set(NEON_MDF_TARGET_ARCH riscv-rv32imc_zicsr_zifencei PARENT_SCOPE)
set(NEON_MDF_BOOTLOADER_ENABLED OFF PARENT_SCOPE)
set(VP1902_CH2_BASE_RESOLVED "${VP1902_CH2_BASE_LD}" CACHE INTERNAL "Resolved VP1902 CH2 base")
set(VP1902_CH2_STRIDE_RESOLVED "${VP1902_CH2_STRIDE_LD}" CACHE INTERNAL "Resolved VP1902 CH2 stride")
set(VP1902_WORK_BASE_RESOLVED "${VP1902_WORK_BASE_LD}" CACHE INTERNAL "Resolved VP1902 WORK base")
if(FX1_VP1902_PROFILE STREQUAL "UNIFIED")
  set(NEON_MDF_VP1902_UNIFIED_BUILD ON PARENT_SCOPE)
else()
  set(NEON_MDF_VP1902_UNIFIED_BUILD OFF PARENT_SCOPE)
endif()
