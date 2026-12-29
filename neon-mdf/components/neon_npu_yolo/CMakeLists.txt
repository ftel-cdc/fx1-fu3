# neon_npu_yolo: YOLOv8n person/head detection on the NEO NPU of the FX1 FPGA images (VP1902), FreeRTOS. Builds the NPU
# team's driver and runtime from where they maintain them: components/driver/runtime_npu/platform/FX1_VP1902 and
# examples/RUNTIME_NPU_APP/vp1902. Added by neon_mdf_add_npu_yolo() (cmake/neon_npu_yolo.cmake).
set(_npu_driver ${NEON_MDF_PATH}/components/driver/runtime_npu/platform/FX1_VP1902)
set(_npu_runtime ${NEON_MDF_PATH}/../examples/RUNTIME_NPU_APP/vp1902)
add_library(neon_mdf_npu_yolo STATIC src/neon_npu_yolo.cpp src/neon_npu_yolo_port.c
  ${_npu_driver}/CpuDirectExecutor.cpp ${_npu_driver}/PostProcYolov8.cpp ${_npu_driver}/Vp1902YoloPostproc.c
  ${_npu_runtime}/Vp1902GraphRunner.cpp ${_npu_runtime}/Vp1902Preprocess.c)
add_library(neon_mdf::npu_yolo ALIAS neon_mdf_npu_yolo)
target_include_directories(neon_mdf_npu_yolo PUBLIC ${CMAKE_CURRENT_LIST_DIR} PRIVATE src ${_npu_driver}
  ${_npu_driver}/core ${_npu_driver}/hal ${_npu_runtime} ${NEON_MDF_PATH}/arch/RISCV/Device/FTEL/FX1_VP1902/Include)
# As the runtime example's VP1902 build, plus NEON_NPU_RTOS_WAIT: waits sleep, DFC jobs end with an interrupt.
target_compile_definitions(neon_mdf_npu_yolo PRIVATE FX1_VP1902=1 NEON_FX1_FPGA=1 NEON_CD_SHARED_DRAM=1
  NEON_FPGA_GVU_LONG_READ=1 NEON_NPU_RTOS_WAIT=1)
target_compile_features(neon_mdf_npu_yolo PRIVATE cxx_std_17 c_std_11)
# -Os: these CPUs fetch most instructions uncached, fewer bytes run faster than unrolled code.
target_compile_options(neon_mdf_npu_yolo PRIVATE -Os
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit>)
set_source_files_properties(src/neon_npu_yolo.cpp src/neon_npu_yolo_port.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
# FX1 dual-core CPU: FreeRTOS polls for interrupts, also at the entry of every function built with -pg.
if(NEON_MDF_FX1_POLLED_IRQ)
  target_compile_options(neon_mdf_npu_yolo PRIVATE -pg)
endif()
target_link_libraries(neon_mdf_npu_yolo PUBLIC neon_mdf::freertos)
