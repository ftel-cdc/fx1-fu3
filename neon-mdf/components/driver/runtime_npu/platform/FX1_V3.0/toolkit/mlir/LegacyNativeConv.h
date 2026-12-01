//===- LegacyNativeConv.h - switch for the legacy V4.7 native CONV2D path -===//
//
// NEON_LEGACY_NATIVE_CONV2D
//   0 (default) — every CONV2D is lowered to ONE whole-layer HAS_CONV2D on the V4.7
//                 HasNpuTop (K x C_in split controller). The legacy V4.7 native conv
//                 stream — per-tile accel.send/recv, NATIVE_CONFIG, Conv2DOBPSerializer,
//                 OBP_CONFIG, per-tile CONV2D/DMA_READ/DMA_WRITE and conv+ADD residual
//                 fusion — is compiled out. A CONV2D that HasNpuTop cannot run is a
//                 compile error, never a silent fallback.
//   1           — previous behaviour: native stream by default, HasNpuTop only when one
//                 [K_padded][32] weight block overflows an SRAM-B bank.
// Set with -DNEON_LEGACY_NATIVE_CONV2D=ON at CMake configure time. Must match the
// firmware's switch of the same name (device/VP_FX1_V2.0/Makefile).
// Scope: opcode "CONV2D" only. FC, DWCONV and elementwise ops are unaffected.
//===----------------------------------------------------------------------===//
#pragma once

#ifndef NEON_LEGACY_NATIVE_CONV2D
#define NEON_LEGACY_NATIVE_CONV2D 0
#endif
