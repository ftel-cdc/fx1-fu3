// PostProcYolov8.h -- YOLOv8n (2 classes, 640 x 640, 8400 anchors) post-process, Mode S, VP1902 firmware
// Integrated from Q1 (PLAN_VP_FX1_V2_FPGA_YOLOV8N_POSTPROCESS.md). Called by CpuDirectExecutor::cdHostKernel
// for CD_HOST_PP_YOLOV8. Integer only (CVA6 rv32imc: 0 FPU, 0 RVA).
#pragma once
#include <cstdint>

#ifndef PP_K_CAP_MAX
#define PP_K_CAP_MAX 1024u   // candidate capacity (12 B each); PPB k_cap must not exceed it
#endif

struct PpYoloArgs {
  uint32_t cls;   // cls  int8 [2][8400]   (IN0 base + record word 1)
  uint32_t reg;   // reg  int8 [64][8400]  (IN1 base + record word 2), addressed with PPB strides
  uint32_t out;   // PPD1 header + records (OUT base + record word 3), up to 6,032 B
  uint32_t ppb;   // PPB v1, 640 B         (CONST base + record word 4)
  uint32_t sum;   // N1 window summary     (STAGE base + record word 5)
};

// 0, or a negative code: -101 PPB magic / version, -102 summary layout / view, -103 k_cap / max_det, -104 NMS / q_min.
int pp_yolov8_run(const PpYoloArgs &a);
