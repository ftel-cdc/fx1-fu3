/**
 * @file neon_npu.h
 * @brief Public C++ entry point for the NEON NPU driver.
 *
 * The selected backend implements the runtime's NPUDriver interface. SDK CMake
 * applications use FX1 V3.0 by default; the standalone V2.0 firmware build
 * selects its matching backend with NEON_NPU_FX1_VP_VERSION_V2.
 */
#ifndef NEON_NPU_H
#define NEON_NPU_H

#ifndef __cplusplus
#error "neon_npu.h is a C++ interface"
#endif

#if defined(NEON_NPU_FX1_VP_VERSION_V2)
#include "platform/FX1_V2.0/NPUV4Runtime.h"
#else
#include "platform/FX1_V3.0/NPUV4Runtime.h"
#endif

using neon_npu_t = NPUV4Runtime;

#endif /* NEON_NPU_H */
