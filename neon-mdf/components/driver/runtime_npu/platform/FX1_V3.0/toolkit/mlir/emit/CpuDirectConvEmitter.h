// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/emit/CpuDirectConvEmitter.h
#pragma once
#include <string>
#include "HasConvEmitter.h"

namespace npu_mlir {

// Emits a whole-layer convolution (Conv2D, flattened 1x1, or dense-form DWConv) as one
// NeonCdProgramInstr (opcode CD_PROGRAM = 0x0B) when has-target=cpu-direct.
bool emitCdConv(const HasConvLayer &L, const HasTilePlan &p, NSMEmitContext &ctx,
                std::string &why);

} // namespace npu_mlir
