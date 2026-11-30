#ifndef NEON_FX1_V3_RUNTIME_COMPAT_H
#define NEON_FX1_V3_RUNTIME_COMPAT_H

/* Address aliases used by the inherited NEON runtime adapter. DDR and shared
 * buffer addresses come from the SDK FX1 map; the NPU aperture comes from the
 * bundled VP_FX1_V3.0 map, and register offsets follow its V3.0 ABI. */
#include "fx1/fx1_memory_map.h"
#include "FX1V47Regs.h"
#include "soc/regs/soc_regs_npu_v4.h"

#ifndef CDC_NPU0_BASE
#define CDC_NPU0_BASE FX1_NPU_VP_BASE
#endif
#define CDC_RAM0_BASE       FX1_DDR_BASE
#define CDC_RAW_IN0_BASE    FX1_CDC_RAW_IN0_BASE
#define CDC_RAW_IN0_SIZE    FX1_CDC_RAW_IN0_SIZE
#define CDC_ISP_OUT0_BASE   FX1_CDC_ISP_OUT0_BASE
#define CDC_VPU_OUT0_BASE   FX1_CDC_VPU_OUT0_BASE
#define CDC_NPU_WGT0_BASE   FX1_CDC_NPU_WGT0_BASE
#define CDC_NPU_WORK0_BASE  FX1_CDC_NPU_WORK0_BASE
#define CDC_NPU_NATIVE_CON_NSPLIT FX1_NATIVE_CON_NSPLIT

#endif
