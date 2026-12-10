// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdTarget.h
#pragma once
#include <cstdint>

namespace npu_mlir::cpudirect {

// NPU internal bus addresses (has/has_cpu_direct.h)
static constexpr uint32_t kBusSramA   = 0x00000000u; // 80,896 B (NEO_REV_2)
static constexpr uint32_t kBusSramB   = 0x00040000u; // 65,536 B (NEO_REV_2)
static constexpr uint32_t kBusSramC   = 0x00080000u; // 40,960 B (10,240 x int32, NEO_REV_2)
static constexpr uint32_t kBusVbank0  = 0x00100000u; // 10,784 B
static constexpr uint32_t kBusVbank1  = 0x00120000u; //  5,600 B (LUT or RESIDUAL B)
static constexpr uint32_t kBusVbank2  = 0x00140000u; // 32,768 B (1,024 rows x 32 B)
static constexpr uint32_t kBusSbank   = 0x00180000u; // 3,072 B: scales @ +0, shifts @ +2456

static constexpr uint32_t kSbankShiftOff = 2456u;
static constexpr uint32_t kMaxPacketsPerEnable = 614u; // 613 real + 1 closing packet
static constexpr uint32_t kMaxRealPackets      = 613u;
static constexpr uint32_t kMaxVbank2Rows       = 1024u;
static constexpr uint32_t kMaxDmaBtt           = 65536u;
static constexpr uint32_t kStageBytes          = 262144u; // 256 KiB runtime staging buffer

// SAURIA CONTROL bits (0x11000)
static constexpr uint32_t kSauriaStart     = 1u << 0;
static constexpr uint32_t kSauriaReady     = 1u << 3;
static constexpr uint32_t kSauriaKeepA     = 1u << 17;
static constexpr uint32_t kSauriaKeepB     = 1u << 18;
static constexpr uint32_t kSauriaKeepC     = 1u << 19;
static constexpr uint32_t kSauriaSoftReset = 1u << 23;

} // namespace npu_mlir::cpudirect
