//===----------------------------------------------------------------------===//
// ComputeTileSizesPass.cpp
//
// MLIR Pass: --compute-tile-sizes
// Computes tile sizes for the FX1 memory hierarchy and attaches them to the
// module's "npu_mlir.hw_config" dictionary:
//   - "computed_tile_sizes"       : [Ms, Ns, 0]  MEM -> SRAM (single tier)
//   - "computed_accel_tile_sizes" : [M, N, K]    SRAM -> systolic array
//
// Per-op: each GEMM anchor also receives its own tiles as discardable attrs
// "npu_mlir.sram_tile_sizes" / "npu_mlir.accel_tile_sizes" (TilingAttrs.h);
// the module-level entries are max-based defaults.
//
// FX1 (SAURIA V4.6) has one on-chip memory tier: SRAM A (activations, int8),
// SRAM B (weights, int8) and SRAM C (partial sums, int32), each split into two
// ping-pong banks (NPU_V4.6_INTEGRATION.md, "Built Instance"). There is no
// L2/L1 cache hierarchy to tile for.
//
// GEMM anchors (linalg.matmul tagged "ACCELERATE") only exist after
// conv2d-to-gemm, so the pass must also run at the end of Stage 5. The pass is
// idempotent: previously computed entries are replaced, never duplicated.
//===----------------------------------------------------------------------===//

#include "npu_mlir/Support/TargetContract.h"
#include "npu_mlir/Conversion/Conversion.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "npu_mlir/Support/AttrJson.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/tiling/TilingAttrs.h"
#include "npu_mlir/Support/TilingOracle.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/tiling/HasTiling.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/LegacyNativeConv.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <string>

namespace npu_mlir {

#define GEN_PASS_DECL
#define GEN_PASS_DEF_COMPUTETILESIZES
#include "VPFX1V2Passes.h.inc"

namespace {

constexpr auto kHwConfigAttr = npu_mlir::kHWConfigAttr;
constexpr llvm::StringLiteral kComputedTileSizes = "computed_tile_sizes";
constexpr llvm::StringLiteral kComputedAccelTileSizes = "computed_accel_tile_sizes";
constexpr llvm::StringLiteral kLinalgTransformMarker = "__internal_linalg_transform__";
constexpr llvm::StringLiteral kTilingSourceAttr = "npu_mlir.tiling_source";

// SRAM C holds int32 partial sums.
constexpr int64_t kAccumulatorBytes = 4;

/// Tile sizes chosen for one GEMM [M x K] * [K x N].
struct GemmTiles {
  SmallVector<int64_t, 3> sram;  // MEM -> SRAM   [Ms, Ns, 0]
  SmallVector<int64_t, 3> accel; // SRAM -> array [tile, tile, K]
};

struct ComputeTileSizesPass
    : public impl::ComputeTileSizesBase<ComputeTileSizesPass> {
  using impl::ComputeTileSizesBase<ComputeTileSizesPass>::ComputeTileSizesBase;

  /// A CONV2D could not be routed to HasNpuTop while the native conv path is compiled out
  /// (NEON_LEGACY_NATIVE_CONV2D == 0). The error is already emitted; the pass fails at the end.
  bool hasRoutingFailed = false;

  /// Hardware limits read from npu_mlir.hw_config.
  struct HwLimits {
    int64_t tileSize, aBufSize, bBufSize, cBufSize, aBankSize, bBankSize;
  };

  /// SRAM A/B/C bytes one SRAM-tier tile may use.
  struct SramCaps {
    int64_t a, b, c;
  };
  SramCaps capacities(const HwLimits &hw) {
    if (sramDoubleBuffer)
      return {hw.aBankSize, hw.bBankSize, hw.cBufSize / 2};
    return {hw.aBufSize, hw.bBufSize, hw.cBufSize};
  }

  /// Checks tiles proposed by a TilingOracle. The built-in computeGemmTiles()
  /// result always passes. On failure `why` names the violated rule.
  LogicalResult validateGemmTiles(int64_t M, int64_t N, int64_t K,
                                  const HwLimits &hw, const int64_t sram[3],
                                  const int64_t accel[3], std::string &why) {
    int64_t T = hw.tileSize;
    int64_t elem = std::max<int64_t>(elementSize, 1);
    SramCaps cap = capacities(hw);
    llvm::raw_string_ostream os(why);
    // Rule 1: the systolic array is T x T.
    if (accel[0] != T || accel[1] != T) {
      os << "rule 1: accel M/N must equal tile_size " << T << ", got ["
         << accel[0] << ", " << accel[1] << "]";
      return failure();
    }
    // Rule 2: native cannot accumulate across K tiles.
    if (!capKToBank) {
      if (accel[2] != K) {
        os << "rule 2: accel K must equal GEMM K " << K
           << " (native dispatch cannot split K), got " << accel[2];
        return failure();
      }
    } else {
      int64_t kMax = std::min(hw.aBankSize / (T * elem), hw.bBankSize / (T * elem));
      if (accel[2] < 1 || accel[2] > K || accel[2] > kMax) {
        os << "rule 2: accel K must be in [1, min(K=" << K << ", bank cap="
           << kMax << ")], got " << accel[2];
        return failure();
      }
    }
    // Rule 3: K is never tiled at the SRAM tier.
    if (sram[2] != 0) {
      os << "rule 3: sram[2] (K) must be 0, got " << sram[2];
      return failure();
    }
    // Rule 4: SRAM tiles are tile multiples or the full extent.
    auto okExtent = [&](int64_t v, int64_t full) {
      return v >= 1 && v <= full && (v % T == 0 || v == full);
    };
    if (!okExtent(sram[0], M) || !okExtent(sram[1], N)) {
      os << "rule 4: sram [Ms, Ns] = [" << sram[0] << ", " << sram[1]
         << "] must be in [1, extent] and a multiple of " << T
         << " or the full extent (M=" << M << ", N=" << N << ")";
      return failure();
    }
    // Rule 5: the A/B/C slices fit SRAM.
    int64_t aBytes = sram[0] * accel[2] * elem;
    int64_t bBytes = accel[2] * sram[1] * elem;
    int64_t cBytes = sram[0] * sram[1] * kAccumulatorBytes;
    if (aBytes > cap.a || bBytes > cap.b || cBytes > cap.c) {
      os << "rule 5: SRAM overflow A=" << aBytes << "/" << cap.a
         << " B=" << bBytes << "/" << cap.b << " C=" << cBytes << "/"
         << cap.c;
      return failure();
    }
    return success();
  }

  /// Builds the oracle query for one GEMM anchor.
  GemmTilingQuery buildQuery(linalg::MatmulOp op, int64_t M, int64_t N,
                             int64_t K, const HwLimits &hw,
                             const GemmTiles &defaults) {
    GemmTilingQuery q;
    q.opName = op->getName().getStringRef().str();
    DictionaryAttr nsmConfig =
        op->getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr);
    if (nsmConfig) {
      if (auto opcode = nsmConfig.getAs<StringAttr>("opcode"))
        q.opName = opcode.getValue().str();
      if (auto param = nsmConfig.get("param"))
        q.convParamsJson = attrToJsonString(param);
    }
    llvm::raw_string_ostream locOs(q.loc);
    op.getLoc().print(locOs);
    locOs.flush();
    q.M = M;
    q.N = N;
    q.K = K;
    q.tileSize = hw.tileSize;
    q.aBufSize = hw.aBufSize;
    q.bBufSize = hw.bBufSize;
    q.cBufSize = hw.cBufSize;
    q.aBankSize = hw.aBankSize;
    q.bBankSize = hw.bBankSize;
    q.elementSize = std::max<int64_t>(elementSize, 1);
    q.capKToBank = capKToBank;
    q.sramDoubleBuffer = sramDoubleBuffer;
    for (int i = 0; i < 3; ++i) {
      q.defaultSram[i] = defaults.sram[i];
      q.defaultAccel[i] = defaults.accel[i];
    }
    return q;
  }

  /// Computes the SRAM-tier and accelerator tiles for one GEMM. Diagnostics
  /// are reported on `loc` (the op for per-op tiles, the module for defaults).
  GemmTiles computeGemmTiles(int64_t M, int64_t N, int64_t K,
                             const HwLimits &hw, Location loc) {
    int64_t T = hw.tileSize;
    int64_t elem = std::max<int64_t>(elementSize, 1);
    GemmTiles t;

    // ---- Accelerator tile [M, N, K] (SRAM -> systolic array) ----
    // M/N follow the systolic array (tile_size). K is the full GEMM K so the
    // native datapath (no cross-K accumulation) runs a single K tile.
    int64_t accelK = K;
    if (capKToBank) {
      int64_t kMax = std::min(hw.aBankSize / (T * elem),
                              hw.bBankSize / (T * elem));
      if (kMax > 0 && accelK > kMax) {
        emitRemark(loc) << "compute-tile-sizes: capping accel K " << accelK
                        << " -> " << kMax << " (cap-k-to-bank)";
        accelK = kMax;
      }
    } else if (T * accelK * elem > hw.aBufSize ||
               T * accelK * elem > hw.bBufSize) {
      emitWarning(loc)
          << "compute-tile-sizes: GEMM K=" << accelK
          << " does not fit a single accel tile (a_buffer_size=" << hw.aBufSize
          << ", b_buffer_size=" << hw.bBufSize
          << "); native dispatch cannot split K without corrupting results";
    }
    t.accel = {T, T, accelK};

    // ---- SRAM-tier tile [Ms, Ns, 0] (MEM -> SRAM A/B/C) ----
    SramCaps cap = capacities(hw);
    int64_t aCap = cap.a, bCap = cap.b, cCap = cap.c;
    auto roundDownToTile = [&](int64_t v) {
      return std::max<int64_t>(T, (v / T) * T);
    };
    auto roundUpToTile = [&](int64_t v) { return ((v + T - 1) / T) * T; };

    // Largest tile-multiples whose A (Ms x K) and B (K x Ns) slices fit,
    // clamped to the GEMM extents so SRAM C budget is not wasted.
    int64_t sramM = std::min(roundDownToTile(aCap / (accelK * elem)),
                             roundUpToTile(M));
    int64_t sramN = std::min(roundDownToTile(bCap / (accelK * elem)),
                             roundUpToTile(N));
    // C (Ms x Ns int32) must fit SRAM C: shrink the larger side first.
    while (sramM * sramN * kAccumulatorBytes > cCap &&
           (sramM > T || sramN > T)) {
      if (sramM >= sramN)
        sramM -= T;
      else
        sramN -= T;
    }
    // A tile >= the extent gives one loop iteration with static sizes.
    t.sram = {std::min(M, sramM), std::min(N, sramN), 0};
    return t;
  }

  /// Depthwise backend (option has-dw-backend): 0 = native compat, 1 = HasNpuTop, 2 = CPU
  /// (CPU_FALLBACK DWCONV_Q, PLAN_VP_FX1_C906_DEVICE.md D4), 3 = vector core (VCORE_* tiles generated
  /// by the target's stage 10, e.g. VP_FX1_C910). Parsed once; unknown -> 'has' + warning.
  int dwBackendCache = -1;
  int dwBackend() {
    if (dwBackendCache < 0) {
      const std::string v = hasDwBackend;
      dwBackendCache = v == "native" ? 0 : v == "cpu" ? 2 : v == "vcore" ? 3 : 1;
      if (v != "has" && v != "native" && v != "cpu" && v != "vcore")
        llvm::errs() << "compute-tile-sizes: unknown has-dw-backend '" << v
                     << "' (has | native | cpu | vcore); using has\n";
    }
    return dwBackendCache;
  }
  bool dwBackendHas() { return dwBackend() == 1; }

  /// Stall factors used by the HasNpuTop tile search (option has-stall-profile).
  HasStallProfile stallProfile() {
    const std::string v = hasStallProfile;
    if (v == "vp47")
      return kHasProfileVp47;
    if (v != "target")
      llvm::errs() << "compute-tile-sizes: unknown has-stall-profile '" << v
                   << "' (target | vp47); using target\n";
    return kHasProfileTarget;
  }

  /// Controls of the HasNpuTop tile search (has-stall-profile, has-ddr-weight, has-pad-tail);
  /// has-dw-groups / has-pw-search are passed as HasLayerTraits in planHasAnchor.
  HasSearchOptions searchOptions() {
    HasSearchOptions o;
    o.prof = stallProfile();
    o.ddrWeight = hasDdrWeight;
    o.padTail = hasPadTail;
    o.rowStackStride2 = hasRowStackS2;
    o.rowPackMax = std::min<unsigned>(std::max<unsigned>(hasRowPack, 1u), 16u);
    o.padTailStride2 = hasPadTailS2;
    o.prof.biasBcast = hasBiasBcast;
    if (hasTarget == "cpu-direct") {
      o.cpuDirect = true;
      o.cdMaxPackets = 613;
      o.cdOpgen = (cdDma != "dma1d");
      // On VP4.7 (NEO_REV_2), partially filled arrays (X_used < 32 or 1x1 Y_used < 32) stall 2x,
      // and PAD_TAIL is enabled so 3x3 stride-2 layers can pick Y_USED 31 PAD_TAIL.
      o.prof = kHasProfileVp47;
      o.padTail = true;
    }
    return o;
  }

  /// K x C_in split routing (HasNpuTop). Decides from the anchor's nsm_config whether this
  /// GEMM runs as one whole-layer HAS_CONV2D and, if so, plans its tiles. Returns false for
  /// anchors that stay on the native path (the common case). A layer that qualifies but has
  /// no legal plan stays native with a warning: the native serializer then refuses it and
  /// fragment_compiler retries it in rich mode, as before this change.
  bool planHasAnchor(linalg::MatmulOp op, const HwLimits &hw, int64_t gemmK,
                     HasTilePlan &plan) {
    auto cfg = op->getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr);
    if (!cfg)
      return false;
    auto opc = cfg.getAs<StringAttr>("opcode");
    auto param = cfg.getAs<DictionaryAttr>("param");
    if (!opc || !param)
      return false;
    const StringRef name = opc.getValue();

    // With the legacy native conv stream compiled out, a CONV2D always runs on HasNpuTop,
    // in native AND rich dispatch, whatever has-cin-split says (decisions D2/D3).
    const bool convAlwaysHas = !NEON_LEGACY_NATIVE_CONV2D && name == "CONV2D";
    if (!convAlwaysHas && (!hasCinSplit || capKToBank)) // rich dispatch: FC/DWCONV stay off HasNpuTop
      return false;
    const bool forced = hasForceTileCin > 0;

    // Depthwise backends (has-dw-backend, PLAN_has_tiling_search_v2.md §9.8): 'has' routes an NCHW
    // depthwise layer to HasNpuTop; 'native' -- and every layer HasNpuTop cannot run -- leaves it
    // on the native compat path (DWConvEmitter.cpp::emitDWConvCompat). The has-force-tile-cin test
    // hook routes it to HasNpuTop whatever the option says. Every native decision is logged.
    const bool dwHas = name == "DWCONV" && (forced || dwBackendHas());
    auto dwNative = [&](llvm::StringRef why) -> bool {
      llvm::outs() << "[compute-tile-sizes] dw_backend native DWCONV (" << why << ")\n";
      llvm::outs().flush();
      return false;
    };
    if (name == "DWCONV" && !dwHas)
      return dwNative("has-dw-backend=native");

    // Refusing a CONV2D is an error when there is no native path to fall back to; a refused
    // depthwise layer falls back to the native compat path.
    auto refuse = [&](llvm::StringRef why) -> bool {
      if (convAlwaysHas) {
        op.emitError() << "compute-tile-sizes: CONV2D cannot run on the V4.7 HasNpuTop (" << why
                       << ") and the legacy V4.7 native conv path is compiled out "
                          "(NEON_LEGACY_NATIVE_CONV2D=0)";
        hasRoutingFailed = true;
      }
      if (dwHas) {
        op.emitWarning() << "compute-tile-sizes: depthwise stays on the native compat path (" << why
                         << ")";
        return dwNative(why);
      }
      return false;
    };
    auto intAt = [](ArrayAttr a, size_t i, int64_t dflt) -> int64_t {
      return (a && a.size() > i) ? cast<IntegerAttr>(a[i]).getInt() : dflt;
    };
    auto intOf = [&](StringRef k, int64_t dflt) -> int64_t {
      auto a = param.getAs<IntegerAttr>(k);
      return a ? a.getInt() : dflt;
    };

    HasLayerShape L;
    if (name == "FC") {
      // [M][K] x [K][N] as a 1x1 conv over M positions (SW_INTEGRATION_GUIDE.md §5 item 2).
      const int64_t M = intOf("m", 0), K = intOf("k", gemmK), N = intOf("n", 0);
      if (M <= 0 || K <= 0 || N <= 0)
        return false;
      // has-fc-always (PLAN_sram_dse_v2_transformer.md §4.3): every FC on HasNpuTop. Otherwise only an FC
      // whose 32-channel weight block overflows one SRAM-B bank (the native serializer's refusal test) --
      // a rule that makes the backend, and a transformer's speed, depend on the size of SRAM-B.
      if (!forced && !hasFcAlways && !hasNeedsCinSplit(K, hw.tileSize, hw.bBankSize))
        return false;
      L.in_c = uint32_t(K);  L.in_h = 1; L.in_w = uint32_t(M);
      L.out_c = uint32_t(N); L.out_h = 1; L.out_w = uint32_t(M);
    } else if (name == "CONV2D" || name == "DWCONV") {
      auto layout = param.getAs<StringAttr>("layout");
      auto geom = cfg.getAs<DictionaryAttr>("geometry");
      if (!layout || layout.getValue() != "NCHW" || !geom)   // HasNpuTop reads [C][H][W] only
        return refuse("needs an NCHW layout with geometry");
      auto ks = param.getAs<ArrayAttr>("kernel_shape");
      auto st = param.getAs<ArrayAttr>("strides");
      auto pads = param.getAs<ArrayAttr>("pads");
      auto in = geom.getAs<ArrayAttr>("input_shape");          // logical NHWC
      auto out = geom.getAs<ArrayAttr>("output_shape");
      if (intAt(st, 0, 1) != intAt(st, 1, 1))                   // one STRIDE register
        return refuse("stride_h != stride_w");
      if (auto dil = param.getAs<ArrayAttr>("dilations"))       // core dilation is fixed at 1
        for (Attribute d : dil)
          if (cast<IntegerAttr>(d).getInt() != 1)
            return refuse("dilation != 1");
      L.kh = uint32_t(intAt(ks, 0, 1)); L.kw = uint32_t(intAt(ks, 1, 1));
      L.stride = uint32_t(intAt(st, 0, 1));
      L.in_h = uint32_t(intAt(in, 1, 0));  L.in_w = uint32_t(intAt(in, 2, 0));
      L.in_c = uint32_t(intAt(in, 3, 0));
      L.out_h = uint32_t(intAt(out, 1, 0)); L.out_w = uint32_t(intAt(out, 2, 0));
      L.out_c = uint32_t(intAt(out, 3, 0));
      L.pad_t = uint32_t(intAt(pads, 0, 0)); L.pad_l = uint32_t(intAt(pads, 1, 0));
      if (name == "DWCONV") {
        // The HasNpuTop branch of DWConvEmitter bakes act none / ReLU into the LUT only.
        if (intOf("act_mode", 0) > 1)
          return refuse("depthwise activation other than none / ReLU");
        L.out_c = L.in_c;                                       // dense block-diagonal form
      } else if (!convAlwaysHas && !forced &&
                 !hasNeedsCinSplit(int64_t(L.kh) * L.kw * L.in_c, hw.tileSize, hw.bBankSize)) {
        return false;                                           // legacy: native unless SRAM-B overflows
      }
    } else {
      return false;
    }

    std::string why;
    HasPlanPrediction pred;
    const uint32_t cinCap = forced ? uint32_t(hasForceTileCin) : 0u;
    // What the search needs beyond the shape (PLAN_has_tiling_search_v2.md §9.7). A depthwise
    // ReLU is a LUT (DWConvEmitter), which every extra group instruction loads again.
    HasLayerTraits traits;
    traits.depthwise = name == "DWCONV";
    traits.lut = traits.depthwise && intOf("act_mode", 0) == 1;
    traits.dwGroups = hasDwGroups;
    traits.pwSearch = hasPwSearch;
    const bool allowRowStack = hasRowStack && (name == "CONV2D" || traits.depthwise);
    // Cost-driven search (PLAN_has_tiling_search.md); has-tile-search=false keeps the rule plan.
    // has-fc-pad-tail: FC token counts are rarely a multiple of 32 (77 for CLIP, 197 for ViT-B/16); without
    // PAD_TAIL the tail tile runs one context per position (Y = gcd(tail, 32)). PLAN_sram_dse_v2 §1.4.
    HasSearchOptions sopts = searchOptions();
    if (name == "FC" && hasFcPadTail && !sopts.cpuDirect)
      sopts.padTail = true;
    const uint64_t aBank = sopts.cpuDirect ? 80896ull : uint64_t(hw.aBankSize);
    const uint64_t bBank = sopts.cpuDirect ? 65536ull : uint64_t(hw.bBankSize);
    const uint64_t cBank = sopts.cpuDirect ? (10240ull * 4ull) : uint64_t(hw.cBufSize / 2);
    const bool planned =
        hasTileSearch
            ? planHasTilesSearch(L, aBank, bBank, cinCap,
                                 hasYUsed, hasFlat1x1, sopts, allowRowStack,
                                 hasRowStackMargin, traits, plan, pred, why, cBank)
            : planHasTiles(L, aBank, bBank, cinCap, hasYUsed,
                           hasFlat1x1, plan, why, cBank, sopts.cpuDirect ? sopts.cdMaxPackets : 0u);
    if (planned && sopts.cpuDirect) {
      plan.cpu_direct = 1u;
      plan.cd_opgen = sopts.cdOpgen ? 1u : 0u;
    }
    if (!planned) {
      if (convAlwaysHas)
        return refuse("no legal tile plan: " + why);
      op.emitWarning() << "compute-tile-sizes: no HasNpuTop plan for " << name << " (" << why
                       << "); the layer stays on the native path";
      return dwHas ? dwNative("no legal tile plan: " + why) : false;
    }
    llvm::outs() << "[compute-tile-sizes] has_tiling " << name << " " << L.in_c << "x" << L.in_h
                 << "x" << L.in_w << " -> " << L.out_c << "x" << L.out_h << "x" << L.out_w
                 << " TILE_COUT " << plan.tile_cout << " TILE_CIN " << plan.tile_cin << " ("
                 << L.in_c / plan.tile_cin << " passes) TILE_H " << plan.tile_h << " TILE_W "
                 << plan.tile_w << " Y_USED " << plan.y_used
                 << (plan.flat ? " FLAT (one row of H x W, TILING_GUIDE rule 2)" : "")
                 << (plan.rowstack ? " ROWSTACK" : "") << (plan.pad_tail ? " PAD_TAIL" : "");
    if (plan.dw_group)   // parsed by check_compile_log.py: group size, instructions, LUT reloads
      llvm::outs() << " DWGROUP " << plan.dw_group << " n" << (L.in_c + plan.dw_group - 1) / plan.dw_group
                   << " lut" << (traits.lut ? 1 : 0);
    if (plan.pack)
      llvm::outs() << " PACK " << plan.pack;
    if (plan.rowpack)
      llvm::outs() << " ROWPACK " << plan.rowpack;
    {
      // Geometry the controller executes (unpadded input + PAD_T/PAD_L, the row-stacked or packed
      // layer, the first depthwise group) and the cycle predictions (all groups), parsed by
      // SCRATCH/has_tiling/check_compile_log.py.
      const HasCostLayer hwL = hasCostLayerOf(L, plan);
      llvm::outs() << " | HW " << hwL.cin << "x" << hwL.ih << "x" << hwL.iw << " -> " << hwL.cout
                   << "x" << hwL.oh << "x" << hwL.ow << " k" << hwL.kh << "x" << hwL.kw << " s"
                   << hwL.s << " p" << hwL.pad_t << "," << hwL.pad_l;
      if (pred.searched)
        llvm::outs() << llvm::format(" | PRED rules %.1f chosen %.1f vp47 %.1f", pred.rules,
                                     pred.chosen, pred.chosenVp47);
    }
    llvm::outs() << "\n";
    llvm::outs().flush();
    return true;
  }

  void runOnOperation() override {
    ModuleOp module = getOperation();
    MLIRContext *ctx = &getContext();
    OpBuilder builder(ctx);

    // Defaults match VP_FX1_V2.0/FX1_acc.json (SAURIA V4.6 built instance).
    int64_t tileSize = 32;
    int64_t aBufSize = 161792;
    int64_t bBufSize = 165888;
    int64_t cBufSize = 196608;
    int64_t aBankSize = 0;
    int64_t bBankSize = 0;

    auto hwConfig = module->getAttrOfType<DictionaryAttr>(kHwConfigAttr);
    if (hwConfig) {
      if (auto val = hwConfig.getAs<IntegerAttr>("tile_size"))
        tileSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("a_buffer_size"))
        aBufSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("b_buffer_size"))
        bBufSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("c_buffer_size"))
        cBufSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("a_bank_size"))
        aBankSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("b_bank_size"))
        bBankSize = val.getInt();
      if (auto val = hwConfig.getAs<IntegerAttr>("number_of_caches"))
        if (val.getInt() != 1)
          module.emitWarning()
              << "compute-tile-sizes: number_of_caches=" << val.getInt()
              << " ignored; FX1 has a single SRAM tier (A/B/C)";
    }
    if (tileSize <= 0)
      tileSize = 32;
    if (aBankSize <= 0)
      aBankSize = aBufSize / 2;
    if (bBankSize <= 0)
      bBankSize = bBufSize / 2;

    HwLimits hw{tileSize, aBufSize, bBufSize, cBufSize, aBankSize, bBankSize};
    Type i64Ty = builder.getI64Type();
    auto toArrayAttr = [&](ArrayRef<int64_t> values) {
      SmallVector<Attribute, 3> attrs;
      for (int64_t v : values)
        attrs.push_back(builder.getIntegerAttr(i64Ty, v));
      return builder.getArrayAttr(attrs);
    };

    // Only GEMM anchors that Pass 9 (--test-generic-to-fx1) will accel-tile:
    // linalg.matmul tagged "ACCELERATE" by conv2d-to-gemm /
    // depthwise-conv2d-to-gemm / FC lowering. Elementwise ACCELERATE generics
    // (e.g. SUM) and requant generics are deliberately excluded.
    int64_t maxM = 0, maxN = 0, maxK = 0;
    unsigned numAnchors = 0;
    auto accelMarker = StringAttr::get(ctx, "ACCELERATE");

    // Optional external policy (C API / Python). npuc-opt never registers one.
    std::shared_ptr<TilingOracle> oracle = getTilingOracle(ctx);
    bool oracleFailed = false;

    module.walk([&](linalg::MatmulOp op) -> WalkResult {
      if (op->getAttr(kLinalgTransformMarker) != accelMarker)
        return WalkResult::advance();
      auto typeA = dyn_cast<ShapedType>(op.getDpsInputOperand(0)->get().getType());
      auto typeB = dyn_cast<ShapedType>(op.getDpsInputOperand(1)->get().getType());
      auto typeC = dyn_cast<ShapedType>(op.getDpsInitOperand(0)->get().getType());
      if (!typeA || !typeB || !typeC || !typeA.hasStaticShape() ||
          !typeB.hasStaticShape() || !typeC.hasStaticShape() ||
          typeA.getRank() != 2 || typeC.getRank() != 2)
        return WalkResult::advance();

      int64_t M = typeC.getDimSize(0), N = typeC.getDimSize(1);
      int64_t K = typeA.getDimSize(1);

      // K x C_in split: a HasNpuTop anchor gets nsm_config.has_tiling instead of GEMM tiles.
      // Pass 9 leaves it untiled and Pass 10 emits one HAS_CONV2D. It is kept out of the
      // module-level defaults and out of the GEMM oracle, whose rules forbid a K split.
      {
        auto cfg = op->getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr);
        if (cfg) {
          auto opc = cfg.getAs<StringAttr>("opcode");
          if (opc && opc.getValue() == "DWCONV" && (dwBackend() == 2 || dwBackend() == 3) &&
              hasForceTileCin <= 0) {
            const char *backend = dwBackend() == 3 ? "vcore" : "cpu";
            NamedAttrList attrs(cfg);
            attrs.set("dw_backend", builder.getStringAttr(backend));
            attrs.erase(kHasTilingKey);
            op->setAttr(npu_mlir::kLayerDescAttr, attrs.getDictionary(ctx));
            op->removeAttr(kOpSramTileSizesAttr);
            op->removeAttr(kOpAccelTileSizesAttr);
            llvm::outs() << "[compute-tile-sizes] dw_backend " << backend << " DWCONV (has-dw-backend="
                         << backend << ")\n";
            llvm::outs().flush();
            return WalkResult::advance();
          }
        }
        HasTilePlan hasPlan;
        if (cfg && planHasAnchor(op, hw, K, hasPlan)) {
          NamedAttrList attrs(cfg);
          attrs.set(kHasTilingKey, hasPlanToAttr(builder, hasPlan));
          op->setAttr(npu_mlir::kLayerDescAttr, attrs.getDictionary(ctx));
          op->removeAttr(kOpSramTileSizesAttr);
          op->removeAttr(kOpAccelTileSizesAttr);
          return WalkResult::advance();
        }
        if (hasTilingPresent(cfg)) {                 // idempotence: drop a stale plan
          NamedAttrList attrs(cfg);
          attrs.erase(kHasTilingKey);
          op->setAttr(npu_mlir::kLayerDescAttr, attrs.getDictionary(ctx));
        }
      }

      maxM = std::max(maxM, M);
      maxN = std::max(maxN, N);
      maxK = std::max(maxK, K);
      ++numAnchors;

      // Per-op tiling: every GEMM gets tiles computed from its own M/N/K.
      GemmTiles opTiles = computeGemmTiles(M, N, K, hw, op.getLoc());
      StringRef source = "default";

      if (oracle) {
        GemmTilingQuery query = buildQuery(op, M, N, K, hw, opTiles);
        GemmTilingDecision decision;
        switch (oracle->decide(query, decision)) {
        case OracleStatus::UseDefault:
          break;
        case OracleStatus::Error:
          op.emitError() << "tiling policy failed: " << decision.error;
          oracleFailed = true;
          return WalkResult::interrupt();
        case OracleStatus::Override: {
          std::string why;
          if (succeeded(validateGemmTiles(M, N, K, hw, decision.sram,
                                          decision.accel, why))) {
            opTiles.sram.assign(decision.sram, decision.sram + 3);
            opTiles.accel.assign(decision.accel, decision.accel + 3);
            source = "oracle";
          } else if (oracleStrict) {
            op.emitError() << "tiling policy returned illegal tiles: " << why;
            oracleFailed = true;
            return WalkResult::interrupt();
          } else {
            op.emitWarning() << "tiling policy returned illegal tiles ("
                             << why << "); keeping built-in tiles";
          }
          break;
        }
        }
      }

      op->setAttr(kOpSramTileSizesAttr, toArrayAttr(opTiles.sram));
      op->setAttr(kOpAccelTileSizesAttr, toArrayAttr(opTiles.accel));
      if (oracle)
        op->setAttr(kTilingSourceAttr, StringAttr::get(ctx, source));
      return WalkResult::advance();
    });
    if (oracleFailed || hasRoutingFailed)
      return signalPassFailure();

    // ---- Module-level defaults (max over all anchors) ----
    // Kept for telemetry (sim_pipeline.py, 03_*.mlir) and as a fallback for
    // anchors that carry no per-op attribute. Per-op attrs take precedence in
    // --test-generic-to-fx1.
    SmallVector<int64_t, 3> accelSizes;
    SmallVector<int64_t, 3> sramTile;
    if (numAnchors > 0 && maxK > 0) {
      GemmTiles moduleTiles =
          computeGemmTiles(maxM, maxN, maxK, hw, module.getLoc());
      accelSizes = moduleTiles.accel;
      sramTile = moduleTiles.sram;
    } else {
      // No GEMM anchors yet (e.g. Stage 3, before conv2d-to-gemm). Placeholder
      // re-computed at Stage 5; K stays untiled.
      sramTile = {tileSize * 4, tileSize * 2, 0};
    }

    // ---- Rebuild hw_config (idempotent) ----
    SmallVector<NamedAttribute, 16> newAttrs;
    if (hwConfig) {
      for (NamedAttribute attr : hwConfig) {
        StringRef name = attr.getName().getValue();
        if (name == kComputedTileSizes || name == kComputedAccelTileSizes ||
            name == "has_target" || name == "cd_dma")
          continue;
        newAttrs.push_back(attr);
      }
    }

    newAttrs.push_back(NamedAttribute(builder.getStringAttr(kComputedTileSizes),
                                      toArrayAttr(sramTile)));
    if (!accelSizes.empty())
      newAttrs.push_back(
          NamedAttribute(builder.getStringAttr(kComputedAccelTileSizes),
                         toArrayAttr(accelSizes)));
    if (hasTarget == "cpu-direct") {
      newAttrs.push_back(NamedAttribute(builder.getStringAttr("has_target"),
                                        builder.getStringAttr("cpu-direct")));
      newAttrs.push_back(NamedAttribute(builder.getStringAttr("cd_dma"),
                                        builder.getStringAttr(cdDma)));
    }

    module->setAttr(kHwConfigAttr, builder.getDictionaryAttr(newAttrs));
  }
};

} // namespace

std::unique_ptr<Pass> createComputeTileSizesPass() {
  return std::make_unique<ComputeTileSizesPass>();
}

} // namespace npu_mlir
