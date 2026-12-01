//===- Passes.td - VP_FX1_V2.0 backend passes ---------------*- tablegen -*-===//
//
// Every MLIR pass owned by the VP_FX1_V2.0 compiler backend. Generated into
// VPFX1V2Passes.h.inc (-gen-pass-decls -name VPFX1V2) and registered by
// vp_fx1_v2::registerPasses() (mlir/PassRegistration.cpp).
//
// Moved here, with pass arguments and options unchanged so npuc-opt command
// lines and toolkit/python keep working, from:
//  * toolkit/mlir/include/npu_mlir/Conversion/Passes.td (AttachHWConfig,
//    AttachHWMap, ComputeTileSizes) — they encode the FX1 memory hierarchy;
//  * the local LLVM fork, third_party/llvm-project/mlir/include/mlir/Conversion/
//    Passes.td (ConvertLinalgGenericToFX1, ConvertAccelToFX1, HoistFX1Recv,
//    DoubleBufferingFX1Recv, ConvertMatmulToFX1 + the AXI4MLIR option sets).
//    The fork's copies are no longer used by the toolkit.
//===----------------------------------------------------------------------===//

#ifndef VPFX1V2_PASSES
#define VPFX1V2_PASSES

include "mlir/Pass/PassBase.td"

//===----------------------------------------------------------------------===//
// AXI4MLIR option sets (copied from the LLVM fork; FX1 prefix avoids confusion)
//===----------------------------------------------------------------------===//

def FX1DMAOptions {
  list<Option> options = [
    Option<"dmaAddress", "dma-address", "unsigned", /*default=*/"1077936128",
           "DMA address">,
    Option<"dmaInputAddress", "dma-input-address", "unsigned", /*default=*/"369098752",
           "DMA input buffer address">,
    Option<"dmaInputBufferSize", "dma-input-buffer-size", "unsigned", /*default=*/"65536",
           "DMA input buffer address">,
    Option<"dmaOutputAddress", "dma-output-address", "unsigned", /*default=*/"373293056",
           "DMA output buffer address">,
    Option<"dmaOutputBufferSize", "dma-output-buffer-size", "unsigned", /*default=*/"65536",
           "DMA output buffer address">,
  ];
}

def FX1FlowOptions {
  list<Option> options = [
    Option<"flowCpuAcc", "flow-cpu-accumulation", "bool", /*default=*/"false",
           "Controls generation of code for CPU accumulation of accel.recv ops."
           "Overrides acc-on-cpu, genering code for every accel.recv">,
    ListOption<"accOnCpu", "acc-on-cpu", "unsigned",
               "Index of buffers to generate code to accumulate on the CPU.",
               "llvm::cl::ZeroOrMore">,
    Option<"numberOfCaches", "number-of-caches", "unsigned", /*default=*/"2",
           "Number of cache levels in the hierachy for CPU tiling purposes. "
           "Default: 2. "
           "Example number-of-caches=2: MEM->L2->L1->Accelerator">,
    ListOption<"cacheSizes", "cache-sizes", "unsigned",
               "Cache sizes in KB. One size per level. "
               "Example number-of-caches=2 cache-size=512,64",
               "llvm::cl::ZeroOrMore">,
    ListOption<"tileSizes", "tile-sizes", "unsigned",
               "Tile sizes. Three sizes per cache level. "
               "Example number-of-caches=1 tile-sizes=12,12,12",
               "llvm::cl::ZeroOrMore">,
    ListOption<"loopPermutation", "loop-permutation", "unsigned",
               "Permute loop order. Example mnk -> mkn permutation-map=0,2,1",
               "llvm::cl::ZeroOrMore">,
    Option<"elementSize", "element-size", "unsigned", /*default=*/"4",
           "Element size in Bytes. Default: 4">,
  ];
}

def FX1AcceleratorOptions {
  list<Option> options = [
    Option<"accelSize", "accel-tile-size", "unsigned", /*default=*/"4",
           "Use this tile size for all loops">,
    ListOption<"accelSizes", "accel-tile-sizes", "unsigned",
               "Tile sizes for accelerator. Must match the permutation map. "
               "Example accel-tile-sizes=16,8,4",
               "llvm::cl::ZeroOrMore">,
    Option<"aBufferSize", "a-buffer-size", "unsigned", /*default=*/"0",
           "Hardware SRAM buffer size for operand A. Set to 0 to disable check">,
    Option<"bBufferSize", "b-buffer-size", "unsigned", /*default=*/"0",
           "Hardware SRAM buffer size for operand B. Set to 0 to disable check">,
  ];
}

def FX1AnchorOptions {
  list<Option> options = [
    Option<"anchorFuncName", "anchor-func", "std::string", /*default=*/"",
      "Which func op is the anchor to latch on.">,
    Option<"anchorOpName", "anchor-op", "std::string", /*default=*/"",
      "Which linalg op within the func is the anchor to latch on.">,
    Option<"anchorFilterName", "anchor-filter", "std::string", /*default=*/"",
      "Only trigger on LinalgOps with attribute __accel_transform__=<string>.">,
  ];
}

def FX1OpcodeOptions {
  list<Option> options = [
    Option<"opcodeMap", "opcode-map", "std::string", /*default=*/"",
      "A string representing the dictionary that maps opcodes to transfers.">,
    Option<"initFlow", "init-flow", "std::string", /*default=*/"",
      "A string representing a list of opcodes using the opcode-map."
      "These opcodes will be sent once per matched operation.">,
    Option<"opcodeFlow", "opcode-flow", "std::string", /*default=*/"",
      "A string representing the flow of opcodes using the opcode-map."
      "These opcodes will be sent several times in the inner loops.">,
  ];
}

def FX1SchedulingOptions {
  list<Option> options = [
    Option<"enableHoistRecv", "enable-hoist-recv", "bool", /*default=*/"true",
           "Enable hoisting of accel.recv(C) out of K-loop when safe (x_h). "
           "Reduces recv count from N_tile to N_M * N_N.">,
    Option<"enableFullInSRAM", "enable-full-in-sram", "bool", /*default=*/"true",
           "Enable full in-SRAM load strategy (x_s): load entire A/B tensors "
           "once if they fit in SRAM buffers. Falls back to per-tile if not.">,
    Option<"enableDoubleBuffer", "enable-double-buffer", "bool", /*default=*/"false",
           "Enable double-buffering of accel.recv (x_d): overlap DMA recv "
           "with compute using ping-pong allocation.">,
  ];
}

//===----------------------------------------------------------------------===//
// NSM path (VP_FX1_V2.0 native/rich dispatch)
//===----------------------------------------------------------------------===//

def ConvertLinalgGenericToFX1 : Pass<"test-generic-to-fx1", "ModuleOp"> {
  let summary = "Convert Linalg Generic Accel Ops for FX1";
  let constructor = "mlir::createConvertLinalgGenericToFX1Pass()";
  let dependentDialects = [
    "affine::AffineDialect",
    "memref::MemRefDialect",
    "accel::AccelDialect",
    "scf::SCFDialect",
    "LLVM::LLVMDialect",
  ];
  let options = [] # FX1DMAOptions.options
                   # FX1FlowOptions.options
                   # FX1AcceleratorOptions.options
                   # FX1AnchorOptions.options
                   # FX1OpcodeOptions.options
                   # FX1SchedulingOptions.options;
}

//===----------------------------------------------------------------------===//
// Legacy CPU-simulation path (mlir/sim/)
//===----------------------------------------------------------------------===//

def ConvertAccelToFX1 : Pass<"convert-accel-to-fx1", "ModuleOp"> {
  let summary = "Convert accel ops into FX1 runtime calls";
  let constructor = "mlir::createConvertAccelToFX1Pass()";
  let dependentDialects = [
    "affine::AffineDialect",
    "memref::MemRefDialect",
    "scf::SCFDialect",
    "LLVM::LLVMDialect",
  ];
}

def HoistFX1Recv : Pass<"hoist-fx1-recv", "ModuleOp"> {
  let summary = "Hoist accel.recv ops out of K-loop when index is K-invariant for FX1";
  let constructor = "mlir::createHoistFX1RecvPass()";
  let dependentDialects = [
    "accel::AccelDialect",
    "scf::SCFDialect",
    "memref::MemRefDialect",
  ];
}

def DoubleBufferingFX1Recv : Pass<"double-buffer-fx1-recv", "ModuleOp"> {
  let summary = "Double-buffer accel.recv ops using software pipelining for FX1";
  let constructor = "mlir::createDoubleBufferingFX1RecvPass()";
  let dependentDialects = [
    "accel::AccelDialect",
    "scf::SCFDialect",
    "memref::MemRefDialect",
  ];
}

def ConvertMatmulToFX1 : Pass<"test-matmul-to-fx1", "ModuleOp"> {
  let summary = "Convert Linalg Matmul into driver to accelerator for FX1";
  let constructor = "mlir::createConvertMatmulToFX1Pass()";
  let dependentDialects = [
    "affine::AffineDialect",
    "memref::MemRefDialect",
    "accel::AccelDialect",
    "scf::SCFDialect",
    "LLVM::LLVMDialect",
  ];
  let options = [] # FX1DMAOptions.options
                   # FX1FlowOptions.options
                   # FX1AcceleratorOptions.options
                   # FX1AnchorOptions.options
                   # FX1OpcodeOptions.options
                   # FX1SchedulingOptions.options;
}

//===----------------------------------------------------------------------===//
// AttachHWConfig
//===----------------------------------------------------------------------===//
def AttachHWConfig : Pass<"attach-hw-config", "ModuleOp"> {
  let summary = "Attach hardware configuration attributes to ModuleOp";
  let constructor = "npu_mlir::createAttachHWConfigPass()";
  let options = [
    Option<"tileSize", "tile-size", "int64_t", /*default=*/"32",
           "Hardware tile size (32 for SAURIA V4.5 Neo Core Lite 32)">,
    Option<"aBufferSize", "a-buffer-size", "int64_t", /*default=*/"161792",
           "SRAM A (IFmap) total size in bytes">,
    Option<"bBufferSize", "b-buffer-size", "int64_t", /*default=*/"165888",
           "SRAM B (Weight) total size in bytes">,
    Option<"cBufferSize", "c-buffer-size", "int64_t", /*default=*/"196608",
           "SRAM C (PSum) total size in bytes">,
    Option<"aBankSize", "a-bank-size", "int64_t", /*default=*/"80896",
           "SRAM A per-ping-pong-bank size in bytes (V4.5 DMA prefetch cap)">,
    Option<"bBankSize", "b-bank-size", "int64_t", /*default=*/"82944",
           "SRAM B per-ping-pong-bank size in bytes (V4.5 DMA prefetch cap)">,
    Option<"numberOfCaches", "number-of-caches", "int64_t", /*default=*/"2",
           "Number of CPU cache levels">
  ];
}

//===----------------------------------------------------------------------===//
// AttachHWMap
//===----------------------------------------------------------------------===//
def AttachHWMap : Pass<"attach-hw-map", "ModuleOp"> {
  let summary = "Attach full hardware register map attributes to ModuleOp";
  let constructor = "npu_mlir::createAttachHWMapPass()";
  let options = [
    Option<"hwMapStr", "map-params", "std::string", /*default=*/"\"\"",
           "Serialized key-value pairs of hardware map (e.g. 'npu-base=0x48102000 srama-offset=0x40000 ...')">
  ];
}

//===----------------------------------------------------------------------===//
// ComputeTileSizes
//===----------------------------------------------------------------------===//
def ComputeTileSizes : Pass<"compute-tile-sizes", "ModuleOp"> {
  let summary = "Auto-compute optimal tile sizes from HW config and layer shapes";
  let description = [{
    Computes tile sizes for the FX1 memory hierarchy, which has a single
    on-chip tier (SRAM A/B/C, NPU_V4.6_INTEGRATION.md "Built Instance"):
      MEM --computed_tile_sizes [Ms, Ns, 0]--> SRAM
          --computed_accel_tile_sizes [M, N, K]--> systolic array
    Ms/Ns are the largest multiples of tile_size (clamped to the GEMM extents)
    such that Ms*K*elem <= SRAM A, K*Ns*elem <= SRAM B and Ms*Ns*4 <= SRAM C.
    K is never tiled at the SRAM tier (no cross-K accumulation on native).
    Shapes come from linalg.matmul ops tagged
    __internal_linalg_transform__ = "ACCELERATE", which only exist after
    conv2d-to-gemm. Idempotent: re-running replaces previous entries.

    Each GEMM anchor additionally gets its own tiles as discardable attributes
    npu_mlir.sram_tile_sizes = [Ms, Ns, 0] and
    npu_mlir.accel_tile_sizes = [tile, tile, K] computed from that op's M/N/K,
    so a full model is tiled per op. The module-level computed_* entries are
    max-based defaults.

    Every CONV2D anchor is routed to the V4.7 HasNpuTop (K x C_in split) and gets
    nsm_config.has_tiling = {tile_cout, tile_h, tile_w, tile_cin, y_used, pad_t, pad_b,
    pad_l, pad_r} instead of GEMM tile sizes; Pass 9 leaves it untiled and Pass 10 emits one
    HAS_CONV2D. A CONV2D HasNpuTop cannot run is an error. FC anchors are routed only when
    their weight block exceeds one SRAM-B bank (native dispatch). With
    NEON_LEGACY_NATIVE_CONV2D=1 CONV2D follows the FC rule (legacy native conv stream).
  }];
  let constructor = "npu_mlir::createComputeTileSizesPass()";
  let options = [
    Option<"capKToBank", "cap-k-to-bank", "bool", /*default=*/"false",
           "Cap accel K at min(a_bank_size/(M*elem), b_bank_size/(N*elem)) "
           "(rich dispatch GEMM_FUSED prefetch limit). Native dispatch must "
           "leave this off: it cannot accumulate partial sums across K tiles.">,
    Option<"elementSize", "element-size", "int64_t", /*default=*/"1",
           "Bytes per A/B element (1 for INT8)">,
    Option<"sramDoubleBuffer", "sram-double-buffer", "bool", /*default=*/"false",
           "Size the SRAM-tier tile to one ping-pong bank of SRAM A/B/C "
           "(a_bank_size, b_bank_size, c_buffer_size/2) instead of the full "
           "buffers. Enable only together with Pass 9 double buffering.">,
    Option<"oracleStrict", "oracle-strict", "bool", /*default=*/"true",
           "When a tiling oracle (npu_mlir/Support/TilingOracle.h) proposes "
           "illegal tiles: true = error and fail the pass, false = warn and "
           "keep the built-in tiles.">,
    // K x C_in split on the V4.7 HasNpuTop (npu_mlir/Support/HasTiling.h).
    Option<"hasCinSplit", "has-cin-split", "bool", /*default=*/"true",
           "Native dispatch: route a Conv2D (NCHW) or FC anchor whose [K_padded][tile] "
           "weight block exceeds one SRAM-B bank to HasNpuTop (one whole-layer "
           "HAS_CONV2D with TILE_CIN) and stamp nsm_config.has_tiling. Ignored when "
           "cap-k-to-bank is set (rich dispatch). CONV2D ignores it unless built with NEON_LEGACY_NATIVE_CONV2D=1.">,
    Option<"hasForceTileCin", "has-force-tile-cin", "int64_t", /*default=*/"0",
           "Test hook: > 0 routes every eligible NCHW Conv2D, DWCONV and FC anchor to "
           "HasNpuTop with TILE_CIN <= this value.">,
    Option<"hasYUsed", "has-y-used", "bool", /*default=*/"true",
           "Write Y_USED = tile width (<= 32) in HasNpuTop plans; false leaves the "
           "hardware default gcd(width, 32).">,
    Option<"hasFlat1x1", "has-flat-1x1", "bool", /*default=*/"true",
           "TILING_GUIDE.md rule 2: plan a 1x1 / stride 1 / unpadded HasNpuTop layer on a "
           "map with >= 32 output channels as ONE row of H x W positions (TILE_H 1, TILE_W a "
           "multiple of 32, Y_USED 32); the HAS_CONV2D then carries IN_H = OUT_H = 1. "
           "false keeps the 2-D plan (A/B runs; env NEON_HAS_NO_FLAT_1X1=1).">,
    Option<"hasTileSearch", "has-tile-search", "bool", /*default=*/"true",
           "Choose TILE_CIN / TILE_H / TILE_W / Y_USED of HasNpuTop plans by minimizing the "
           "predicted instruction cycles (tiling/HasCostModel.h, PLAN_has_tiling_search.md); "
           "the rule plan stays the seed and is kept unless the search is >= 1 % faster. "
           "false = rule plan only (A/B runs; env NEON_HAS_NO_TILE_SEARCH=1).">,
    Option<"hasStallProfile", "has-stall-profile", "std::string", /*default=*/"\"target\"",
           "Stall factors of the tile search: 'target' (default) does not penalize a partially "
           "filled array; 'vp47' reproduces the VP V4.7 model (x2 for X_used < 32 and for 1x1 "
           "tiles with Y_used < 32). Env NEON_HAS_STALL_PROFILE.">,
    Option<"hasDdrWeight", "has-ddr-weight", "double", /*default=*/"0.0",
           "Tile search objective = predicted cycles + this weight x read-port bytes "
           "(cycles per byte; 0 = cycles only). Env NEON_HAS_DDR_WEIGHT.">,
    Option<"hasPadTail", "has-pad-tail", "bool", /*default=*/"false",
           "Let the tile search try FLAGS.PAD_TAIL (edge tiles computed at TILE_COUT channels, "
           "zero weights). It is chosen only when the stall profile makes it faster (vp47). "
           "Env NEON_HAS_PAD_TAIL=1.">,
    Option<"hasFcAlways", "has-fc-always", "bool", /*default=*/"false",
           "Native dispatch: route every FC anchor to HasNpuTop, not only those whose weight block "
           "overflows one SRAM-B bank (PLAN_sram_dse_v2_transformer.md §4.3). Env NEON_HAS_FC_ALWAYS=1.">,
    Option<"hasFcPadTail", "has-fc-pad-tail", "bool", /*default=*/"false",
           "Let the tile search try FLAGS.PAD_TAIL for FC anchors (token counts not a multiple of 32), "
           "whatever has-pad-tail says. Env NEON_HAS_FC_PAD_TAIL=1.">,
    Option<"hasRowStack", "has-row-stack", "bool", /*default=*/"true",
           "Let the tile search run a stride-1 KxK CONV2D as a row-stacked 1 x K conv over one "
           "row (io_layout NEON_HAS_IO_ROWSTACK; escapes the one-row context limit H30 on narrow "
           "maps). Env NEON_HAS_ROW_STACK=0 to disable.">,
    Option<"hasRowStackMargin", "has-row-stack-margin", "double", /*default=*/"0.05",
           "Minimum predicted gain (fraction) for adopting the row-stacked layout; covers the "
           "staging of the K-fold input copy, which is not in the model.">,
    Option<"hasDwBackend", "has-dw-backend", "std::string", /*default=*/"\"has\"",
           "Backend of NCHW depthwise layers (DWCONV) in native dispatch "
           "(PLAN_has_tiling_search_v2.md §9.8): 'has' = one HAS_CONV2D on the V4.7 HasNpuTop "
           "(dense block-diagonal form, or channel groups with has-dw-groups); 'native' = the "
           "native compat path (one CONV2D job per channel and M-tile, "
           "DWConvEmitter.cpp::emitDWConvCompat); 'cpu' = CPU_FALLBACK DWCONV_Q on the host "
           "(NCHW or NHWC), no HasNpuTop job. "
           "'vcore' = the same layer as RVV 1.0 vector-core tiles (VCORE_* opcodes) generated by "
           "the target's stage 10; only targets with a vector-core code generator (VP_FX1_C910) "
           "accept it. A layer HasNpuTop cannot run (not NCHW, act "
           "other than none / ReLU, stride_h != stride_w, dilation != 1, no legal plan) falls back "
           "to 'native' with a warning. Rich dispatch is not affected. Env NEON_DW_BACKEND.">,
    Option<"hasDwGroups", "has-dw-groups", "bool", /*default=*/"true",
           "With has-dw-backend=has: let the tile search split a depthwise layer into channel "
           "groups of <= 32 channels (io_layout NEON_HAS_IO_DWGROUP[_ROWSTACK], "
           "PLAN_has_tiling_search_v2.md §9.2.3). false = the dense block-diagonal plan (row "
           "stacking still follows has-row-stack). Env NEON_HAS_DW_GROUPS=0.">,
    Option<"hasPwSearch", "has-pw-search", "bool", /*default=*/"false",
           "Pointwise layers (1x1 / stride 1 / unpadded CONV2D, PLAN_has_tiling_search_v2.md "
           "§9.2.2): let the tile search choose between the flat and the 2-D layout, and pack "
           "r copies of a layer with r * Cout <= 32 side by side. Env NEON_HAS_PW_SEARCH=1.">,
    Option<"hasRowStackS2", "has-row-stack-s2", "bool", /*default=*/"true",
           "With has-row-stack: also stack KxK layers with stride >= 2 (output row pitch "
           "OW - 1 + ceil(K / s), input row pitch s times it; PLAN_has_tiling_search_v2.md "
           "§16.2), CONV2D and depthwise. Env NEON_HAS_ROW_STACK_S2=1.">,
    Option<"hasRowPack", "has-row-pack", "unsigned", /*default=*/"4",
           "Largest number r of output rows the tile search packs side by side into the array "
           "columns of a row-stacked CONV2D (TILE_COUT = r * floor(32 / r), "
           "PLAN_has_tiling_search_v2.md §16.3); 1 = off, at most 16. Env NEON_HAS_ROW_PACK=r.">,
    Option<"hasPadTailS2", "has-pad-tail-s2", "bool", /*default=*/"true",
           "Let the tile search try FLAGS.PAD_TAIL for layers with stride >= 2, 2-D and row-stacked "
           "(with Y_USED 31 the edge tiles avoid the H29 context; PLAN_has_tiling_search_v2.md "
           "§16.5), whatever has-pad-tail says. Env NEON_HAS_PAD_TAIL_S2=1.">,
    Option<"hasBiasBcast", "has-bias-bcast", "bool", /*default=*/"false",
           "Plan for a VP / silicon whose CH3 bias preload is a broadcast descriptor (VP env "
           "SAURIA_CORE_RTL_C_BCAST=1; PLAN_has_tiling_search_v2.md §16.4). Changes the cost "
           "model only. Env NEON_HAS_BIAS_BCAST=1.">,
    Option<"hasTarget", "has-target", "std::string", /*default=*/"\"dfc\"",
           "Target backend for HasNpuTop layers: 'dfc' (default, HAS_CONV2D / HAS_ELEMWISE / HAS_DMA) "
           "or 'cpu-direct' (CD_PROGRAM, sram_limits_rev(NEO_REV_2), <=613 packets/tile).">,
    Option<"cdDma", "cd-dma", "std::string", /*default=*/"\"opgen\"",
           "CpuDirect DMA mode for cost modeling and descriptor emission: 'opgen' (HAS_DMA_OPGEN=1, "
           "PAD2D + COPY3) or 'dma1d' (1-D DMA only).">
  ];
}

#endif // VPFX1V2_PASSES
