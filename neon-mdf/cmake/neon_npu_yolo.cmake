# YOLOv8n detection on the NEO NPU (components/neon_npu_yolo), FX1 FPGA images with the NPU (camera Profile 3).
# Include at file scope (it enables C++), after neon_mdf_add_freertos():
#   include(${NEON_MDF_PATH}/cmake/neon_npu_yolo.cmake)
#   neon_mdf_add_npu_yolo()      # then link neon_mdf::npu_yolo and include neon_npu_yolo.h
enable_language(CXX)

function(neon_mdf_add_npu_yolo)
  if(NOT TARGET neon_mdf::npu_yolo)
    add_subdirectory("${NEON_MDF_PATH}/components/neon_npu_yolo" "${CMAKE_CURRENT_BINARY_DIR}/neon-npu-yolo")
  endif()
endfunction()

# neon_mdf_npu_yolo_model(<target> <output.bin> MODEL_BASE <a> ARENA_BASE <a> WORK_BASE <a> TENSOR_BASE <a>)
# Custom target packing the runtime example's YOLOv8n for one address map (the addresses of neon_npu_yolo_config_t).
# The package (12 MB) is loaded into the DDR apart from the application: tools/fx1_fpga/fx1_fpga_uart.py --blob.
function(neon_mdf_npu_yolo_model target output)
  cmake_parse_arguments(_m "" "MODEL_BASE;ARENA_BASE;WORK_BASE;TENSOR_BASE" "" ${ARGN})
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(_npu_app "${NEON_MDF_PATH}/../examples/RUNTIME_NPU_APP")
  set(_model "${_npu_app}/models/yolov8n_full_integer_quant.cdg")
  # The raw outputs go to the work memory (offsets of neon_npu_yolo.cpp); the packer wants a base for them.
  add_custom_command(OUTPUT "${output}"
    COMMAND "${Python3_EXECUTABLE}" -B "${_npu_app}/tools/pack_vp1902_model.py" --model "${_model}" --output "${output}"
      --summary "${output}.json" --model-base ${_m_MODEL_BASE} --arena-base ${_m_ARENA_BASE}
      --npu-work-base ${_m_WORK_BASE} --nchw-base ${_m_TENSOR_BASE} --out-base ${_m_WORK_BASE}
    DEPENDS "${_npu_app}/tools/pack_vp1902_model.py" "${_model}"
    COMMENT "YOLOv8n model package for ${_m_MODEL_BASE}"
    VERBATIM)
  add_custom_target(${target} ALL DEPENDS "${output}")
endfunction()
