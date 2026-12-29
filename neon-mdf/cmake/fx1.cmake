# Self-contained BSP snapshot; no external VP path or runtime dependency.
set(_fx1_root "${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1")
find_program(NEON_MDF_PYTHON3 NAMES python3 python REQUIRED)
execute_process(COMMAND "${NEON_MDF_PYTHON3}"
  "${NEON_MDF_PATH}/mcu-description/tools/generate.py" --device FX1
  RESULT_VARIABLE _fx1_gen_result OUTPUT_VARIABLE _fx1_gen_out ERROR_VARIABLE _fx1_gen_err)
if(NOT _fx1_gen_result EQUAL 0)
  message(FATAL_ERROR "FX1 YAML: ${_fx1_gen_out}${_fx1_gen_err}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${NEON_MDF_PATH}/mcu-description/devices/FX1.yaml"
  "${NEON_MDF_PATH}/mcu-description/tools/generate.py"
  "${NEON_MDF_PATH}/mcu-description/tools/mcu_desc/model.py"
  "${NEON_MDF_PATH}/mcu-description/tools/mcu_desc/loader.py"
  "${NEON_MDF_PATH}/mcu-description/tools/backends/riscv/gen_fx1_bsp.py"
  "${NEON_MDF_PATH}/mcu-description/tools/backends/riscv/gen_fx1_registers.py")
# Targets FX1_FPGA, FX1_FPGA_SYSRAM, FX1_FPGA_CAM: same BSP for the fx1_v2_fpga Ethernet
# bring-up image (fx1/fx1_platform_fpga.h): RV32IMC without FPU/atomics, FU3
# PLIC + FU3 timer interrupts, mcycle time base. FX1_FPGA: one image in the
# executable SYSRAM window (200 KiB) loaded by the UART monitor.
# FX1_FPGA_SYSRAM: .text in that window, .rodata/.data above it, loaded by the
# stage-2 loader below. FX1_FPGA_CAM: the camera image (FOX ISP, H.264, MAC), linked like FX1_FPGA.
if(NEON_MDF_TARGET STREQUAL "FX1_FPGA")
  set(_fx1_platform_defs FX1_PLATFORM_FPGA)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  # Code size first: the image must fit the monitor's 200 KiB window. Shared prologue/epilogue
  # routines of libgcc instead of inline register saves.
  set(_fx1_extra_flags -msave-restore)
elseif(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM")
  # Camera image Profile 1 (fx1/fx1_platform_fpga_camera.h): same CPU, monitor window, FU3 PLIC and
  # timer, DDR4 at 0x80000000 holding the MAC DMA memory.
  set(_fx1_platform_defs FX1_PLATFORM_FPGA FX1_FPGA_PROFILE_CAMERA)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  set(_fx1_extra_flags -msave-restore)
elseif(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM_SYSRAM")
  # Camera image Profile 1 with the FX1_FPGA_SYSRAM layout: .text in the 200 KiB executable window,
  # .rodata/.data/.fast load image above it in the SYSRAM, loaded by the stage-2 loader (larger stacks such as
  # WebRTC + mbedTLS DTLS + H.264).
  set(_fx1_platform_defs FX1_PLATFORM_FPGA FX1_FPGA_PROFILE_CAMERA FX1_FPGA_IMAGE_SYSRAM)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga_sysram.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  set(_fx1_extra_flags -msave-restore)
elseif(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM_DDR")
  # Camera image Profile 1 from PDI profile1_crypto_1712 on: the CVA6 also executes from the DDR4 0xB0000000..
  # (fx1_fpga_ddr.ld.S): image there, warm code copied into the 200 KiB window, cold code in place, .rodata/.data
  # copied into the SYSRAM; stage-2 loader. No 200 KiB limit on the image.
  set(_fx1_platform_defs FX1_PLATFORM_FPGA FX1_FPGA_PROFILE_CAMERA FX1_FPGA_IMAGE_DDR)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga_ddr.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  set(_fx1_extra_flags -msave-restore)
elseif(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM_DUAL")
  # Camera image Profile 1 with the dual-core CPU that caches the DDR4 0xB0000000.. (PROFILE1_DUAL_CACHE=ddr):
  # code, data, heap and stacks there, in place (fx1_fpga_ddr_cached.ld.S); DMA memory in the uncached DDR4.
  set(_fx1_platform_defs FX1_PLATFORM_FPGA FX1_FPGA_PROFILE_CAMERA FX1_FPGA_DDR_CACHED)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga_ddr_cached.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  set(_fx1_extra_flags)
elseif(NEON_MDF_TARGET STREQUAL "FX1_FPGA_SYSRAM")
  set(_fx1_platform_defs FX1_PLATFORM_FPGA FX1_FPGA_IMAGE_SYSRAM)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1_fpga_sysram.ld.S")
  set(_fx1_march rv32imc_zicsr_zifencei)
  set(_fx1_mabi ilp32)
  # .text alone must still fit the 200 KiB executable window.
  set(_fx1_extra_flags -msave-restore)
else()
  set(_fx1_extra_flags)
  set(_fx1_platform_defs)
  set(_fx1_linker_source "${_fx1_root}/Source/gcc/fx1.ld.S")
  set(_fx1_march rv32imafc_zicsr_zifencei)
  set(_fx1_mabi ilp32f)
endif()
# clk_sys of the FPGA image: 80 MHz on camera Profile 3 PDIs built with PROFILE3_DUAL_SYS_MHZ=80 (the probe measures it;
# an image built for the other clock stops at start-up).
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  set(NEON_MDF_FX1_SYS_MHZ 100 CACHE STRING "FX1 FPGA targets: clk_sys of the PDI in MHz (100 or 80)")
  list(APPEND _fx1_platform_defs FX1_FPGA_SYS_MHZ=${NEON_MDF_FX1_SYS_MHZ})
endif()
list(TRANSFORM _fx1_platform_defs PREPEND "-D" OUTPUT_VARIABLE _fx1_platform_flags)
# NEON_MDF_FX1_LINKER_DEFINES (optional, set by the application before including project.cmake): extra macros for
# the linker script only, e.g. FX1_FPGA_FAST_TLS_PK_IN_WINDOW (Source/gcc/fx1_fpga_fast.ld.inc).
set(_fx1_linker_flags ${_fx1_platform_flags})
foreach(_fx1_linker_define IN LISTS NEON_MDF_FX1_LINKER_DEFINES)
  list(APPEND _fx1_linker_flags "-D${_fx1_linker_define}")
endforeach()
set(_fx1_linker "${CMAKE_CURRENT_BINARY_DIR}/FX1.ld")
execute_process(COMMAND "${CMAKE_C_COMPILER}" -E -P -x c -DFX1_LINKER_SCRIPT ${_fx1_linker_flags}
  "-I${_fx1_root}/Include" "${_fx1_linker_source}" -o "${_fx1_linker}"
  RESULT_VARIABLE _fx1_result)
if(NOT _fx1_result EQUAL 0)
  message(FATAL_ERROR "Cannot preprocess FX1 linker script")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${_fx1_linker_source}" "${_fx1_root}/Include/fx1/fx1_memory_map.h"
  "${_fx1_root}/Include/fx1/fx1_platform_fpga.h" "${_fx1_root}/Include/fx1/fx1_platform_fpga_camera.h"
  "${_fx1_root}/Source/gcc/fx1_fpga_fast.ld.inc" "${_fx1_root}/Source/gcc/fx1_fpga_ddr.ld.S")
add_library(neon_mdf_device_FX1 STATIC
  "${_fx1_root}/Source/gcc/startup_FX1.S"
  "${_fx1_root}/Source/fx1_fw.c" "${_fx1_root}/Source/fx1_libc.c"
  "${_fx1_root}/Source/sdk_irq_fx1.c")
target_include_directories(neon_mdf_device_FX1 PUBLIC "${_fx1_root}/Include" "${NEON_MDF_PATH}/arch/RISCV/Port/Inc")
target_compile_definitions(neon_mdf_device_FX1 PUBLIC FX1 NEON_MDF_ARCH_RISCV ${_fx1_platform_defs})
target_compile_options(neon_mdf_device_FX1 PUBLIC
  -march=${_fx1_march} -mabi=${_fx1_mabi} -mcmodel=medany -fno-builtin ${_fx1_extra_flags})
# The dual-core CPU (PDIs profile1_dualcpu_ddr4_2212, profile3_ddr4_2512, _2812 and _2912) stops for good when it takes an
# interrupt while bus accesses are under way: FreeRTOS asks for pending interrupts instead
# (rtos/port/fx1/neon_freertos_fx1.c). OFF for a PDI whose CPU is fixed; tools/fx1_fpga/probe/fx1_irq_hang.c tells.
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  set(_fx1_polled_irq OFF)
  if(NEON_MDF_TARGET STREQUAL "FX1_FPGA_CAM_DUAL")
    set(_fx1_polled_irq ON)
  endif()
  option(NEON_MDF_FX1_POLLED_IRQ "FX1 FPGA dual-core CPU: FreeRTOS polls for interrupts, the CPU takes none" ${_fx1_polled_irq})
  if(NEON_MDF_FX1_POLLED_IRQ)
    target_compile_definitions(neon_mdf_device_FX1 PUBLIC NEON_FX1_POLLED_IRQ)
  endif()
endif()
target_link_options(neon_mdf_device_FX1 PUBLIC
  -march=${_fx1_march} -mabi=${_fx1_mabi} -mcmodel=medany
  -nostartfiles "LINKER:-u,_start")
target_link_libraries(neon_mdf_device_FX1 PUBLIC gcc)
if(NEON_MDF_TARGET MATCHES "^FX1_FPGA")
  # Stage-2 loader (Source/fpga/fx1_fpga_loader.c): runs in the monitor's ISRAM window and loads an
  # image into SYSRAM/DDR4 over UART0; tools/fx1_fpga/fx1_fpga_uart.py `run <elf> --loader <this>`.
  set(_fx1_loader_ld "${CMAKE_CURRENT_BINARY_DIR}/fx1_fpga_loader.ld")
  execute_process(COMMAND "${CMAKE_C_COMPILER}" -E -P -x c -DFX1_LINKER_SCRIPT ${_fx1_platform_flags}
    "-I${_fx1_root}/Include" "${_fx1_root}/Source/fpga/fx1_fpga_loader.ld.S" -o "${_fx1_loader_ld}"
    RESULT_VARIABLE _fx1_result)
  if(NOT _fx1_result EQUAL 0)
    message(FATAL_ERROR "Cannot preprocess the FX1 FPGA loader linker script")
  endif()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_fx1_root}/Source/fpga/fx1_fpga_loader.ld.S")
  add_executable(fx1_fpga_loader
    "${_fx1_root}/Source/fpga/fx1_fpga_loader.S" "${_fx1_root}/Source/fpga/fx1_fpga_loader.c")
  set_target_properties(fx1_fpga_loader PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${_fx1_loader_ld}")
  target_include_directories(fx1_fpga_loader PRIVATE "${_fx1_root}/Include")
  target_compile_definitions(fx1_fpga_loader PRIVATE FX1 ${_fx1_platform_defs})
  target_compile_options(fx1_fpga_loader PRIVATE
    -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -Os -fno-builtin -Wall -Wextra)
  target_link_options(fx1_fpga_loader PRIVATE
    -march=rv32imc_zicsr_zifencei -mabi=ilp32 -nostartfiles -nostdlib "-T${_fx1_loader_ld}"
    "LINKER:-Map=$<TARGET_FILE:fx1_fpga_loader>.map")
  add_custom_command(TARGET fx1_fpga_loader POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:fx1_fpga_loader> $<TARGET_FILE:fx1_fpga_loader>.bin
    COMMENT "fx1_fpga_loader: objcopy -> .bin")
endif()
set(NEON_MDF_DEVICE_TARGET neon_mdf_device_FX1 PARENT_SCOPE)
set(NEON_MDF_LINKER_SCRIPT "${_fx1_linker}" PARENT_SCOPE)
set(NEON_MDF_TARGET_ARCH riscv-${_fx1_march} PARENT_SCOPE)
set(NEON_MDF_BOOTLOADER_ENABLED OFF PARENT_SCOPE)
