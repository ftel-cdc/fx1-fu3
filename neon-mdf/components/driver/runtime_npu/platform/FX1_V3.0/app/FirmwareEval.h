#pragma once
// FirmwareEval — the device-independent evaluation run of a graph .nsm on an NPUV4Runtime:
// load (NeonGraphLoad), run with the FirmwareObserver (per-fragment [Graph]/[GraphMetrics]/
// [GraphTrace]/[GraphVerify] lines), compare the final output with the embedded golden
// (PERFECT/ACCEPTABLE/FAILED, classifyDiff), print the performance counters. Moved verbatim from
// main.cpp; every uart_* call became fw_*. The UART text must stay byte-identical (graph_e2e.py parses it).
#include "NPUV4Runtime.h"
#include <cstddef>
#include <cstdint>

struct FirmwareImage {
  const uint8_t* model;  size_t model_size;     // graph .nsm
  const uint8_t* input;  size_t input_size;     // test_input.bin
  const uint8_t* golden; size_t golden_size;    // test_output_tflite.bin (may be null)
  const uint8_t* frag_golden; size_t frag_golden_size;   // NEON_GRAPH_VERIFY (may be null)
  const char*    banner;                         // first line printed, e.g. "VP_FX1_V2.0"
};

int neon_firmware_eval(NPUV4Runtime& runtime, const FirmwareImage& img);   // 0 = PASS
