#!/usr/bin/env bash
# Host test of the model package and the graph interpreter for the FPGA camera Profile 3 map (no board): packs YOLOv8n
# for 0xA4000000..0xAAFFFFFF and runs the whole graph on the register-level NPU model of the runtime example
# (examples/RUNTIME_NPU_APP/tests/vp1902_executor_host_tests.cpp) with the FreeRTOS waiting hooks compiled in. The model
# asserts every DMA address against the map; it does not compute the network. run_host_test.sh [build dir]
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
mdf="$(cd "$here/../../../.." && pwd)"
out="${1:-$here/build}"
app="$mdf/../examples/RUNTIME_NPU_APP"
driver="$mdf/components/driver/runtime_npu/platform/FX1_VP1902"
mkdir -p "$out"
"${PYTHON:-python3}" -B "$app/tools/pack_vp1902_model.py" --model "$app/models/yolov8n_full_integer_quant.cdg" \
    --output "$out/yolov8n_profile3.bin" --model-base 0xA5000000 --arena-base 0xA9000000 --npu-work-base 0xAA000000 \
    --nchw-base 0xA4000000 --out-base 0xAA000000 > "$out/pack.log"
"${CXX:-c++}" -O1 -std=c++17 -I"$app/vp1902" -I"$driver" -I"$driver/core" -I"$driver/hal" \
    -I"$mdf/arch/RISCV/Device/FTEL/FX1_VP1902/Include" -DNEON_FX1_FPGA=1 -DFX1_VP1902=1 -DNEON_NPU_MMIO_EXTERN=1 \
    -DNEON_FPGA_GVU_LONG_READ=1 -DNEON_NPU_RTOS_WAIT=1 -DVP1902_TEST_DDR_BASE=0xA0000000u \
    -DVP1902_TEST_MODEL_BASE=0xA5000000u -DVP1902_TEST_WORK_BASE=0xAA000000u -DVP1902_TEST_DFC_FIRST=0xA4000000u \
    -DVP1902_TEST_DFC_END=0xAB000000u "$app/tests/vp1902_executor_host_tests.cpp" "$here/rtos_hooks.cpp" \
    "$driver/CpuDirectExecutor.cpp" "$driver/PostProcYolov8.cpp" -o "$out/executor_profile3"
"$out/executor_profile3" "$out/yolov8n_profile3.bin"
