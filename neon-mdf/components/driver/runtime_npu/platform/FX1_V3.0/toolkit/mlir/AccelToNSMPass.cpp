#include "npu_mlir/Support/TargetContract.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/AccelToNSMPass.h"
#include <algorithm>
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Quant/IR/QuantTypes.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Pass/Pass.h"
#include "npu_mlir/Dialect/Accel/IR/Accel.h"

#include "llvm/ADT/DenseMap.h"

#include "mlir/Dialect/Affine/IR/AffineOps.h"
#include "mlir/Dialect/SCF/IR/SCF.h"

#include "core/NPU_ISA.h"
#include "toolkit/codegen/BinaryEmitter.h"
#include "NSMEmitContext.h"
#include "emit/Conv2DEmitter.h"
#include "emit/CPUFallbackEmitter.h"
#include "emit/DWConvEmitter.h"
#include "emit/HasConvEmitter.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/LegacyNativeConv.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/tiling/HasTiling.h"
#include "emit/ElemwiseEmitter.h"
#include "emit/FCEmitter.h"
#include "emit/MaxPoolEmitter.h"
#include "emit/SoftmaxEmitter.h"
#include "emit/LayerNormEmitter.h"
#include "emit/AttentionEmitter.h"
#include "emit/EmbeddingEmitter.h"
#include "emit/SumEmitter.h"
#include "emit/TransposeEmitter.h"

#include "llvm/Support/raw_ostream.h"

using namespace mlir;

namespace npu_mlir {

uint64_t getMemRefSizeBytes(Type type) {
  if (!type)
    return 1;
  if (auto shaped = mlir::dyn_cast<ShapedType>(type)) {
    uint64_t elems = 1;
    if (shaped.hasStaticShape()) {
      elems = shaped.getNumElements();
    } else {
      for (int64_t d : shaped.getShape()) {
        if (d > 0)
          elems *= d;
        else
          elems *= 32;
      }
    }
    Type elemType = shaped.getElementType();
    if (auto quantType = mlir::dyn_cast<quant::QuantizedType>(elemType)) {
      elemType = quantType.getStorageType();
    }
    uint64_t bitWidth = elemType.getIntOrFloatBitWidth();
    uint64_t bytes = elems * ((bitWidth + 7) / 8);
    return (bytes == 0) ? 1 : bytes;
  }
  return 1;
}

uint64_t getMemRefNumElements(MemRefType type) {
  if (!type)
    return 1;
  if (type.hasStaticShape())
    return type.getNumElements();
  uint64_t elems = 1;
  for (int64_t d : type.getShape()) {
    if (d > 0)
      elems *= d;
  }
  return elems;
}

// Trace a memref value back through pure view ops to the thing that actually
// owns the storage. Mirrors the unwrapping NSMEmitContext::getTensorIdx does,
// plus the two reshape-style view ops it does not currently handle.
static mlir::Value traceMemRefRoot(mlir::Value v) {
  for (int guard = 0; v && guard < 32; ++guard) {
    mlir::Operation *def = v.getDefiningOp();
    if (!def)
      return v; // BlockArgument -> this is a func.func argument (model I/O)
    if (auto o = mlir::dyn_cast<mlir::memref::SubViewOp>(def))            { v = o.getSource(); continue; }
    if (auto o = mlir::dyn_cast<mlir::memref::CastOp>(def))               { v = o.getSource(); continue; }
    if (auto o = mlir::dyn_cast<mlir::memref::ReinterpretCastOp>(def))    { v = o.getSource(); continue; }
    if (auto o = mlir::dyn_cast<mlir::memref::CollapseShapeOp>(def))      { v = o.getSrc();    continue; }
    if (auto o = mlir::dyn_cast<mlir::memref::ExpandShapeOp>(def))        { v = o.getSrc();    continue; }
    return v;
  }
  return v;
}

memref::GetGlobalOp findGetGlobal(Value val) {
  while (val) {
    if (auto getGlobal = val.getDefiningOp<memref::GetGlobalOp>()) {
      return getGlobal;
    }
    if (auto subview = val.getDefiningOp<memref::SubViewOp>()) {
      val = subview.getSource();
      continue;
    }
    if (auto cast = val.getDefiningOp<memref::CastOp>()) {
      val = cast.getSource();
      continue;
    }
    if (auto blockArg = mlir::dyn_cast<BlockArgument>(val)) {
      break;
    }
    break;
  }
  return nullptr;
}

DenseElementsAttr getGlobalDenseAttrFromVal(Value val) {
  if (!val)
    return nullptr;
  if (auto getGlobal = findGetGlobal(val)) {
    auto moduleOp = getGlobal->getParentOfType<ModuleOp>();
    if (moduleOp) {
      if (auto globalOp =
              moduleOp.lookupSymbol<memref::GlobalOp>(getGlobal.getName())) {
        return mlir::dyn_cast_or_null<DenseElementsAttr>(
            globalOp.getConstantInitValue());
      }
    }
  }
  return nullptr;
}

int64_t evaluateValue(Value val, const llvm::DenseMap<Value, int64_t> &env) {
  if (!val)
    return 0;
  if (env.count(val))
    return env.lookup(val);
  if (auto constOp = val.getDefiningOp<arith::ConstantIndexOp>()) {
    return constOp.value();
  }
  if (auto constInt = val.getDefiningOp<arith::ConstantIntOp>()) {
    return constInt.value();
  }
  if (auto constOp = val.getDefiningOp<arith::ConstantOp>()) {
    if (auto intAttr =
            mlir::dyn_cast_or_null<IntegerAttr>(constOp.getValue())) {
      return intAttr.getInt();
    }
  }
  if (auto applyOp = val.getDefiningOp<affine::AffineApplyOp>()) {
    AffineMap map = applyOp.getAffineMap();
    SmallVector<Attribute> opAttrs;
    Builder builder(applyOp.getContext());
    for (Value operand : applyOp.getOperands()) {
      opAttrs.push_back(builder.getIndexAttr(evaluateValue(operand, env)));
    }
    SmallVector<Attribute> results;
    if (succeeded(map.constantFold(opAttrs, results))) {
      if (!results.empty()) {
        if (auto intAttr = mlir::dyn_cast_or_null<IntegerAttr>(results[0])) {
          return intAttr.getInt();
        }
      }
    }
  }
  if (auto minOp = val.getDefiningOp<affine::AffineMinOp>()) {
    AffineMap map = minOp.getAffineMap();
    SmallVector<Attribute> opAttrs;
    Builder builder(minOp.getContext());
    for (Value operand : minOp.getOperands()) {
      opAttrs.push_back(builder.getIndexAttr(evaluateValue(operand, env)));
    }
    SmallVector<Attribute> results;
    if (succeeded(map.constantFold(opAttrs, results))) {
      if (!results.empty()) {
        int64_t minVal = INT64_MAX;
        for (Attribute attr : results) {
          if (auto intAttr = mlir::dyn_cast_or_null<IntegerAttr>(attr)) {
            minVal = std::min(minVal, intAttr.getInt());
          }
        }
        if (minVal != INT64_MAX)
          return minVal;
      }
    }
  }
  return 0;
}

uint64_t computeSubViewDramOffset(Value val, const llvm::DenseMap<Value, int64_t> &env) {
  uint64_t totalOffset = 0;
  Value curr = val;
  while (curr) {
    auto subview = curr.getDefiningOp<memref::SubViewOp>();
    if (!subview)
      break;

    Value source = subview.getSource();
    auto sourceType = mlir::dyn_cast<MemRefType>(source.getType());
    if (!sourceType)
      break;

    OperandRange offsets = subview.getOffsets();
    ArrayRef<int64_t> staticOffsets = subview.getStaticOffsets();

    int64_t offset;
    SmallVector<int64_t, 4> strides;
    if (failed(sourceType.getStridesAndOffset(strides, offset))) {
      break;
    }

    int opIdx = 0;
    int64_t elementOffset = 0;
    for (size_t d = 0; d < staticOffsets.size(); ++d) {
      int64_t offVal = 0;
      if (ShapedType::isDynamic(staticOffsets[d])) {
        if (opIdx < (int)offsets.size()) {
          offVal = evaluateValue(offsets[opIdx++], env);
        }
      } else {
        offVal = staticOffsets[d];
      }
      int64_t stride = strides[d];
      elementOffset += offVal * stride;
    }

    uint64_t elementSize = sourceType.getElementTypeBitWidth() / 8;
    if (elementSize == 0)
      elementSize = 1;

    totalOffset += elementOffset * elementSize;
    curr = source;
  }
  return totalOffset;
}

namespace {

struct ConvertAccelToNSMPass
    : public PassWrapper<ConvertAccelToNSMPass, OperationPass<ModuleOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(ConvertAccelToNSMPass)

  Option<std::string> outputFilename{
      *this, "output", llvm::cl::desc("Output NSM binary file path"),
      llvm::cl::init("")};
  Option<std::string> targetNameOpt{*this, "target",
                                    llvm::cl::desc("Target device name"),
                                    llvm::cl::init("VP_FX1_V2.0")};
  Option<bool> richModeOpt{
      *this, "rich", llvm::cl::desc("Emit Native Rich Instruction stream"),
      llvm::cl::init(false)};
  Option<bool> emitLoopsOpt{
      *this, "emit-loops",
      llvm::cl::desc("Fold unrolled tile loops into LOOP_BEGIN/LOOP_END"),
      llvm::cl::init(false)};

  BinaryEmitter *externalEmitter = nullptr;
  std::string binOutputOpt;
  NSMMemorySink *memorySink = nullptr;
  CpuOpEmitHook *cpuOpHook = nullptr;

  ConvertAccelToNSMPass() = default;
  ConvertAccelToNSMPass(const ConvertAccelToNSMPass &pass)
      : PassWrapper<ConvertAccelToNSMPass, OperationPass<ModuleOp>>(pass),
        externalEmitter(pass.externalEmitter), binOutputOpt(pass.binOutputOpt),
        memorySink(pass.memorySink), cpuOpHook(pass.cpuOpHook) {
    outputFilename.setValue(pass.outputFilename.getValue());
    targetNameOpt.setValue(pass.targetNameOpt.getValue());
    richModeOpt.setValue(pass.richModeOpt.getValue());
    emitLoopsOpt.setValue(pass.emitLoopsOpt.getValue());
  }
  ConvertAccelToNSMPass(BinaryEmitter *emitter, const std::string &targetName,
                        const std::string &binOutputPath = "",
                        bool richMode = false,
                        bool emitLoops = false,
                        NSMMemorySink *sink = nullptr,
                        CpuOpEmitHook *hook = nullptr)
      : externalEmitter(emitter), binOutputOpt(binOutputPath), memorySink(sink), cpuOpHook(hook) {
    targetNameOpt.setValue(targetName);
    richModeOpt.setValue(richMode);
    emitLoopsOpt.setValue(emitLoops);
  }

  void getDependentDialects(DialectRegistry &registry) const override {
    registry.insert<accel::AccelDialect, func::FuncDialect,
                    memref::MemRefDialect, arith::ArithDialect,
                    linalg::LinalgDialect, mlir::LLVM::LLVMDialect,
                    scf::SCFDialect, affine::AffineDialect>();
  }

  void walkBlock(Block *block, llvm::DenseMap<Value, int64_t> &env,
                 uint64_t tile_bytes, uint32_t sa_tile, NSMEmitContext &ctx);

  void runOnOperation() override;

  llvm::StringRef getArgument() const override {
    return "convert-accel-to-nsm";
  }
  llvm::StringRef getDescription() const override {
    return "Convert Accel Dialect to NSM Binary via BinaryEmitter";
  }
};

// A residual connection compiles to two adjacent accel::ComputeOps: a CONV2D
// whose result feeds, as the FIRST operand, an ADD that also takes some other
// already-materialized tensor as its second operand. Detected here (pure
// analysis, no IR rewriting) so the emission loop can skip the ADD and pass
// the skip operand to emitConv2D instead.
struct FusableResidual {
  mlir::accel::ComputeOp addOp;
  mlir::Value skipOperand;
};

static llvm::DenseMap<mlir::Operation *, FusableResidual>
findFusableResiduals(mlir::Block *block) {
  llvm::DenseMap<mlir::Operation *, FusableResidual> result;
#if !NEON_LEGACY_NATIVE_CONV2D
  // conv + ADD -> native CONV2D(has_skip) exists only on the legacy native conv path;
  // HAS_CONV2D has no skip input, so the ADD stays a separate op (decision D5).
  (void)block;
  return result;
#endif
  for (auto &op : *block) {
    auto convOp = dyn_cast<mlir::accel::ComputeOp>(&op);
    if (!convOp) continue;
    auto dictAttr = convOp->getAttrOfType<mlir::DictionaryAttr>(npu_mlir::kLayerDescAttr);
    if (!dictAttr) continue;
    auto opcodeAttr = dictAttr.getAs<mlir::StringAttr>("opcode");
    if (!opcodeAttr || opcodeAttr.getValue() != "CONV2D") continue;

    if (convOp->getNumResults() == 0) continue;
    mlir::Value convResult = convOp->getResult(0);
    if (!convResult.hasOneUse()) continue; // fusing would break the other use(s)

    mlir::Operation *user = *convResult.getUsers().begin();
    auto addOp = dyn_cast<mlir::accel::ComputeOp>(user);
    if (!addOp) continue;
    auto addDict = addOp->getAttrOfType<mlir::DictionaryAttr>(npu_mlir::kLayerDescAttr);
    if (!addDict) continue;
    auto addOpcode = addDict.getAs<mlir::StringAttr>("opcode");
    if (!addOpcode || addOpcode.getValue() != "ADD") continue;
    if (addOp->getNumOperands() < 2) continue;
    if (addOp->getOperand(0) != convResult) continue; // must be the FIRST operand, matching Add.cpp's own a/b convention

    result[&op] = FusableResidual{addOp, addOp->getOperand(1)};
  }
  return result;
}

// True when `block` directly holds a compute op that --compute-tile-sizes routed to
// HasNpuTop. Such a loop (the depthwise per-channel scf.for, under the test hook) must not be
// compressed into LOOP_BEGIN/LOOP_END: the single HAS_CONV2D emitted inside would be replayed
// trip_count times. Conv2D and FC anchors reach this pass untiled, so they have no loop.
static bool blockHasHasConv(Block *block) {
  for (Operation &o : *block) {
    if (isa<accel::ComputeOp>(&o)) {
      auto dict = o.getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr);
      if (hasTilingPresent(dict))
        return true;
      if (dict) {
        if (auto b = dict.getAs<StringAttr>("dw_backend"); b && b.getValue() == "vcore")
          return true;
      }
    }
  }
  return false;
}

void ConvertAccelToNSMPass::walkBlock(Block *block,
                                      llvm::DenseMap<Value, int64_t> &env,
                                      uint64_t tile_bytes, uint32_t sa_tile,
                                      NSMEmitContext &ctx) {
  llvm::DenseMap<mlir::Operation *, FusableResidual> fusedResiduals = findFusableResiduals(block);
#if !NEON_LEGACY_NATIVE_CONV2D
  // accel.send / accel.recv are produced only by Pass 9's tiled CONV2D stream (the legacy
  // V4.7 native conv path). Seeing one means a CONV2D bypassed HasNpuTop routing.
  for (Operation &probe : *block) {
    if (isa<accel::SendOp, accel::RecvOp>(&probe)) {
      probe.emitError("convert-accel-to-nsm: accel.send/recv of the legacy V4.7 native conv "
                      "stream reached Pass 10; it is compiled out (NEON_LEGACY_NATIVE_CONV2D=0)");
      ctx.lowering_failed_ = true;
      return;
    }
  }
#endif
  uint64_t out_channel_idx = 0;
  for (Operation &op : *block) {
    if (auto forOp = dyn_cast<scf::ForOp>(&op)) {
      int64_t lb = evaluateValue(forOp.getLowerBound(), env);
      int64_t ub = evaluateValue(forOp.getUpperBound(), env);
      int64_t step = evaluateValue(forOp.getStep(), env);
      if (step <= 0)
        step = 1;
      uint32_t trip_count = (ub > lb) ? static_cast<uint32_t>((ub - lb + step - 1) / step) : 0;

      bool has_nested_for = false;
      for (Operation &child : *forOp.getBody()) {
        if (isa<scf::ForOp>(&child)) {
          has_nested_for = true;
          break;
        }
      }

      if (ctx.emitLoops_ && trip_count > 1 && !ctx.richMode && !has_nested_for &&
          !blockHasHasConv(forOp.getBody())) {
        // Collect patches across body ops
        llvm::DenseMap<Value, int64_t> env_0 = env;
        llvm::DenseMap<Value, int64_t> env_1 = env;
        env_0[forOp.getInductionVar()] = lb;
        env_1[forOp.getInductionVar()] = lb + step;

        std::vector<NeonLoopPatch> patches;
        uint8_t cur_body_op = 0;
        int64_t weight_oc_step = 0;
        bool has_weight_oc_step = false;

        // 1. SendOps
        for (Operation &bop : *forOp.getBody()) {
          if (auto send = dyn_cast<accel::SendOp>(&bop)) {
            Value input = send.getInput();
            auto inputType = mlir::dyn_cast_or_null<MemRefType>(input.getType());
            if (!inputType)
              continue;

            int32_t cache_id = 0;
            if (send.getOffsetValue()) {
              if (auto constOp =
                      send.getOffsetValue().getDefiningOp<arith::ConstantOp>()) {
                if (auto intAttr =
                        mlir::dyn_cast_or_null<IntegerAttr>(constOp.getValue())) {
                  cache_id = intAttr.getInt();
                }
              }
            }

            uint64_t dram_0 = computeSubViewDramOffset(input, env_0);
            uint64_t dram_1 = computeSubViewDramOffset(input, env_1);

            if (cache_id == 0) {
              uint64_t k_padded = sa_tile;
              ArrayRef<int64_t> inShape = inputType.getShape();
              if (inShape.size() >= 2 && inShape.back() > 0)
                k_padded = static_cast<uint64_t>(inShape.back());

              int32_t row_0 = static_cast<int32_t>(dram_0 / k_padded);
              int32_t row_1 = static_cast<int32_t>(dram_1 / k_padded);
              int32_t step_row = row_1 - row_0;
              if (step_row != 0) {
                NeonLoopPatch p = {};
                p.body_op = cur_body_op;
                p.kind = NEON_LOOP_PATCH_AFFINE;
                p.field_width = 4;
                p.field_offset = static_cast<uint16_t>(offsetof(NeonDMAInstr, tile_row));
                p.step[0] = step_row;
                patches.push_back(p);
              }
            } else {
              int64_t step_src = static_cast<int64_t>(dram_1) - static_cast<int64_t>(dram_0);
              if (step_src != 0) {
                NeonLoopPatch p = {};
                p.body_op = cur_body_op;
                p.kind = NEON_LOOP_PATCH_AFFINE;
                p.field_width = 8;
                p.field_offset = static_cast<uint16_t>(offsetof(NeonDMAInstr, src_offset));
                p.step[0] = static_cast<int32_t>(step_src);
                patches.push_back(p);
              }
              if (cache_id == 1) {
                weight_oc_step = step_src;
                has_weight_oc_step = true;
              }
            }
            cur_body_op++;
          }
        }

        // 2. TransposeOps
        for (Operation &bop : *forOp.getBody()) {
          if (isa<linalg::TransposeOp>(&bop)) {
            cur_body_op++;
          }
        }

        // 3. ComputeOps
        for (Operation &bop : *forOp.getBody()) {
          auto computeOp = dyn_cast<accel::ComputeOp>(&bop);
          if (!computeOp) continue;

          // Only CONV2D's bias_offset/weight_offset are known to vary per OC-tile
          // iteration today (see Conv2DEmitter.cpp:350-361). Other ComputeOp kinds
          // (FC, elementwise, ...) may need the same treatment if/when they're
          // confirmed to hit this loop-folding path with a per-tile bias/weight
          // offset — see plan doc §4.3 before assuming they're unaffected.
          auto nsmDict = computeOp->getAttrOfType<mlir::DictionaryAttr>(npu_mlir::kLayerDescAttr);
          auto opcodeAttr = nsmDict ? nsmDict.getAs<mlir::StringAttr>("opcode") : nullptr;
          bool isConv2D = opcodeAttr && opcodeAttr.getValue() == "CONV_2D";

          if (isConv2D && has_weight_oc_step && weight_oc_step != 0) {
            // bias_offset = cached_bias_offset_ + out_channel_idx * sizeof(int32_t)
            // (Conv2DEmitter.cpp:359-361) -> per-iteration step is weight_oc_step * 4.
            NeonLoopPatch bias_patch = {};
            bias_patch.body_op = cur_body_op;
            bias_patch.kind = NEON_LOOP_PATCH_AFFINE;
            bias_patch.field_width = 8;
            bias_patch.field_offset = static_cast<uint16_t>(offsetof(NeonConv2DInstr, bias_offset));
            bias_patch.step[0] = static_cast<int32_t>(weight_oc_step * static_cast<int64_t>(sizeof(int32_t)));
            patches.push_back(bias_patch);

            // weight_offset = current_weight_offset + (out_channel_idx/sa_tile)*k_padded*sa_tile
            // (Conv2DEmitter.cpp:350-357). out_channel_idx always advances by a
            // multiple of sa_tile across OC-tile loop iterations (tiling invariant),
            // so (out_channel_idx/sa_tile) advances by (weight_oc_step/sa_tile) per
            // iteration, making the weight_offset step = weight_oc_step * k_padded.
            if (auto paramDict = nsmDict.getAs<mlir::DictionaryAttr>("param")) {
              auto geomDict = nsmDict.getAs<mlir::DictionaryAttr>("geometry");
              if (geomDict) {
                auto kernelAttr = paramDict.getAs<mlir::ArrayAttr>("kernel_shape");
                auto inShapeAttr = geomDict.getAs<mlir::ArrayAttr>("input_shape");
                if (kernelAttr && kernelAttr.size() >= 2 && inShapeAttr && inShapeAttr.size() == 4) {
                  uint64_t kh = mlir::cast<mlir::IntegerAttr>(kernelAttr[0]).getInt();
                  uint64_t kw = mlir::cast<mlir::IntegerAttr>(kernelAttr[1]).getInt();
                  uint64_t ci = mlir::cast<mlir::IntegerAttr>(inShapeAttr[3]).getInt();
                  uint64_t k = kh * kw * ci;
                  uint64_t k_padded = (k + sa_tile - 1) / sa_tile * sa_tile;

                  if (weight_oc_step % static_cast<int64_t>(sa_tile) != 0) {
                    // Tiling invariant violated — bail loudly rather than emit a
                    // silently-wrong patch. Should never happen for OC-tile loops;
                    // if it fires, the loop being folded here isn't an OC-tile loop
                    // and this whole approach needs re-examining for that case.
                    computeOp.emitError("Loop-folded CONV2D: out_channel_idx step is not "
                                        "a multiple of sa_tile; cannot derive weight_offset patch");
                    ctx.lowering_failed_ = true;
                  } else {
                    NeonLoopPatch weight_patch = {};
                    weight_patch.body_op = cur_body_op;
                    weight_patch.kind = NEON_LOOP_PATCH_AFFINE;
                    weight_patch.field_width = 8;
                    weight_patch.field_offset = static_cast<uint16_t>(offsetof(NeonConv2DInstr, weight_offset));
                    weight_patch.step[0] = static_cast<int32_t>(weight_oc_step * static_cast<int64_t>(k_padded));
                    patches.push_back(weight_patch);
                  }
                }
              }
            }
          }

          cur_body_op++;
        }

        // 4. RecvOps
        for (Operation &bop : *forOp.getBody()) {
          if (auto recv = dyn_cast<accel::RecvOp>(&bop)) {
            Value dst = recv.getDst();
            auto outputType = mlir::dyn_cast_or_null<MemRefType>(dst.getType());
            if (!outputType)
              continue;

            uint64_t dram_0 = computeSubViewDramOffset(dst, env_0);
            uint64_t dram_1 = computeSubViewDramOffset(dst, env_1);
            int64_t step_dst = static_cast<int64_t>(dram_1) - static_cast<int64_t>(dram_0);
            if (step_dst != 0) {
              NeonLoopPatch p = {};
              p.body_op = cur_body_op;
              p.kind = NEON_LOOP_PATCH_AFFINE;
              p.field_width = 8;
              p.field_offset = static_cast<uint16_t>(offsetof(NeonDMAInstr, dst_offset));
              p.step[0] = static_cast<int32_t>(step_dst);
              patches.push_back(p);
            }
            cur_body_op++;
          }
        }

        NeonLoopBeginInstr begin_instr = {};
        begin_instr.opcode = NeonOpcode::LOOP_BEGIN;
        begin_instr.num_levels = 1;
        begin_instr.body_op_count = cur_body_op;
        begin_instr.num_patches = static_cast<uint8_t>(patches.size());
        begin_instr.trip_count[0] = trip_count;

        ctx.activeEmitter->appendLoopBegin(begin_instr, patches.data(), patches.size(), 1000, 1002);

        env[forOp.getInductionVar()] = lb;
        walkBlock(forOp.getBody(), env, tile_bytes, sa_tile, ctx);
        env.erase(forOp.getInductionVar());

        NeonLoopEndInstr end_instr = {};
        ctx.activeEmitter->appendLoopEnd(end_instr, 1000, 1002);
      } else {
        for (int64_t i = lb; i < ub; i += step) {
          env[forOp.getInductionVar()] = i;
          walkBlock(forOp.getBody(), env, tile_bytes, sa_tile, ctx);
        }
        env.erase(forOp.getInductionVar());
      }
#if NEON_LEGACY_NATIVE_CONV2D
    } else if (auto send = dyn_cast<accel::SendOp>(&op)) {
      Value input = send.getInput();
      auto inputType = mlir::dyn_cast_or_null<MemRefType>(input.getType());
      if (!inputType)
        continue;

      uint64_t size_bytes = getMemRefSizeBytes(inputType);

      int32_t cache_id = 0;
      if (send.getOffsetValue()) {
        if (auto constOp =
                send.getOffsetValue().getDefiningOp<arith::ConstantOp>()) {
          if (auto intAttr =
                  mlir::dyn_cast_or_null<IntegerAttr>(constOp.getValue())) {
            cache_id = intAttr.getInt();
          }
        }
      }

      uint32_t input_tensor_idx = ctx.getTensorIdx(input, size_bytes);
      uint64_t dram_offset = computeSubViewDramOffset(input, env);

      if (cache_id == 1) {
        out_channel_idx = dram_offset;
      }

      if (ctx.richMode)
        continue;

      NeonDMAInstr dma = {};
      dma.opcode = NeonOpcode::DMA_READ;
      dma.channel = cache_id;
      dma.dst_offset = (cache_id == 0) ? 0 : tile_bytes;
      dma.tile_row = 0;

      if (cache_id == 0) {
        uint64_t k_padded = sa_tile;
        ArrayRef<int64_t> inShape = inputType.getShape();
        if (inShape.size() >= 2 && inShape.back() > 0)
          k_padded = static_cast<uint64_t>(inShape.back());

        dma.size_bytes = sa_tile * k_padded;
        dma.tile_row = static_cast<uint32_t>(dram_offset / k_padded);
        dma.src_offset = 0;
      } else {
        dma.size_bytes = size_bytes;
        dma.src_offset = dram_offset;
      }
      ctx.activeEmitter->appendDMA(dma, input_tensor_idx, 1000 + cache_id);
    }
#else
    }
#endif
  }

  // 2.1) Process TransposeOps and tagged Linalg ops (LOGISTIC, SLICE, CONCAT, RESIZE_NN)
  // 2.1) Process TransposeOps and tagged Linalg ops (LOGISTIC, SLICE, CONCAT, RESIZE_NN, ADD, MUL, SUB)
  for (auto &op : *block) {
    if (auto transposeOp = dyn_cast<linalg::TransposeOp>(&op)) {
      emitTranspose(transposeOp, ctx);
      if (ctx.lowering_failed_)
        return;
    } else if (op.getName().getStringRef().starts_with("linalg.")) {
      if (auto dictAttr = op.getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr)) {
        auto opcodeAttr = dictAttr.getAs<StringAttr>("opcode");
        if (opcodeAttr) {
          StringRef opcodeStr = opcodeAttr.getValue();
          if (opcodeStr == "LOGISTIC") {
            emitLogistic(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "CAST") {
            emitCast(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "SLICE") {
            emitSlice(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "STRIDED_SLICE") {
            emitStridedSlice(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "CONCAT") {
            emitConcat(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "RESIZE_NN") {
            emitResize(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "MAXPOOL") {
            emitMaxPool(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "SOFTMAX") {
            emitSoftmax(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "LAYERNORM") {
            emitLayerNorm(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "ATTENTION") {
            emitAttention(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "EMBEDDING") {
            emitEmbedding(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "ADD") {
            emitElemwiseADD(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "MUL") {
            emitElemwiseMUL(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          } else if (opcodeStr == "SUB") {
            emitElemwiseSUB(&op, dictAttr, ctx);
            if (ctx.lowering_failed_)
              return;
          }
        }
      }
    }
  }

  // 2.2) Process ComputeOps (CONV2D, ADD, MUL, SUB, FC, SUM, DWCONV, LOGISTIC, SLICE, CONCAT, RESIZE_NN)
  for (auto &op : *block) {
    if (auto computeOp = dyn_cast<accel::ComputeOp>(&op)) {
      if (auto dictAttr =
              computeOp->getAttrOfType<DictionaryAttr>(npu_mlir::kLayerDescAttr)) {
        auto opcodeAttr = dictAttr.getAs<StringAttr>("opcode");
        if (!opcodeAttr) {
          computeOp.emitError("Missing opcode in npu_mlir.nsm_config");
          return;
        }
        StringRef opcodeStr = opcodeAttr.getValue();
        if (opcodeStr == "CONV2D") {
          auto fusedIt = fusedResiduals.find(&op);
          uint32_t skipTensorIdx = UINT32_MAX; // sentinel: no fused skip
          if (fusedIt != fusedResiduals.end()) {
            mlir::Value skipVal = fusedIt->second.skipOperand;
            uint64_t skip_size_bytes = getMemRefSizeBytes(mlir::cast<mlir::MemRefType>(skipVal.getType()));
            skipTensorIdx = ctx.getTensorIdx(skipVal, skip_size_bytes);
          }
          emitConv2D(computeOp, dictAttr, ctx, tile_bytes, sa_tile, out_channel_idx, skipTensorIdx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "ADD") {
          bool alreadyFused = llvm::any_of(fusedResiduals, [&](auto &kv) {
            return kv.second.addOp.getOperation() == &op;
          });
          if (alreadyFused)
            continue; // this ADD's work is now done by its conv's own dispatch
          emitElemwiseADD(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "MUL") {
          emitElemwiseMUL(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "SUB") {
          emitElemwiseSUB(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "FC") {
          emitFC(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "SUM") {
          emitSum(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "DWCONV") {
          emitDWConv(computeOp, dictAttr, ctx, tile_bytes, sa_tile);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "LOGISTIC") {
          emitLogistic(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "CAST") {
          emitCast(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "SLICE") {
          emitSlice(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "STRIDED_SLICE") {
          emitStridedSlice(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "CONCAT") {
          emitConcat(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "RESIZE_NN") {
          emitResize(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "MAXPOOL") {
          emitMaxPool(computeOp, dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "SOFTMAX") {
          emitSoftmax(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "LAYERNORM") {
          emitLayerNorm(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "ATTENTION") {
          emitAttention(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else if (opcodeStr == "EMBEDDING") {
          emitEmbedding(computeOp.getOperation(), dictAttr, ctx);
          if (ctx.lowering_failed_)
            return;
        } else {
          computeOp.emitError("Unsupported opcode in npu_mlir.nsm_config: " +
                              opcodeStr);
          ctx.lowering_failed_ = true;
          return;
        }
      }
    }
  }

  // 2.3) Process standalone memref.copy (e.g. from isolated RESHAPE, or from an
  // unfused PAD whose input tensor was not consumed by a following Conv2D's
  // implicit im2col padding).
  for (auto &op : *block) {
    if (auto copyOp = dyn_cast<memref::CopyOp>(&op)) {
      Value src = copyOp.getSource();
      Value dst = copyOp.getTarget();
      auto srcMemRef = mlir::dyn_cast<mlir::MemRefType>(src.getType());
      auto dstMemRef = mlir::dyn_cast<mlir::MemRefType>(dst.getType());

      bool srcIsIO = mlir::isa<mlir::BlockArgument>(traceMemRefRoot(src));
      bool dstIsIO = mlir::isa<mlir::BlockArgument>(traceMemRefRoot(dst));
      if (!srcMemRef || !dstMemRef || !srcIsIO || !dstIsIO)
        continue;

      uint64_t src_bytes = getMemRefSizeBytes(srcMemRef);
      uint64_t dst_bytes = getMemRefSizeBytes(dstMemRef);

      // A genuine reshape: same total size, no subview involved on either
      // side (dst.getDefiningOp<memref::SubViewOp>() is null for a plain
      // function-argument destination). Keep the existing SLICE emission
      // UNCHANGED for this case.
      auto dstSubview = dst.getDefiningOp<memref::SubViewOp>();
      if (src_bytes == dst_bytes && !dstSubview) {
        uint32_t in_idx = ctx.getTensorIdx(src, src_bytes);
        uint32_t out_idx = ctx.getTensorIdx(dst, dst_bytes);

        NeonCPUFallbackSliceInstr instr = {};
        instr.opcode = NeonOpcode::CPU_FALLBACK;
        instr.fallback_id = NEON_CPU_FALLBACK_SLICE;
        instr.src_offset = 0;
        instr.dst_offset = 0;
        instr.in_n = instr.in_h = instr.in_w = 1;
        instr.in_c = static_cast<uint32_t>(src_bytes);
        instr.begin_n = instr.begin_h = instr.begin_w = instr.begin_c = 0;
        instr.size_n = instr.size_h = instr.size_w = 1;
        instr.size_c = static_cast<uint32_t>(src_bytes);
        appendSliceOrHasDma(ctx, instr, in_idx, out_idx);
        continue;
      }

      // Otherwise this is PAD-shaped: dst is an offset subview of a LARGER
      // buffer than src. Recover the per-dimension offset from the subview's
      // static offsets (PAD always uses static, compile-time-constant
      // padding amounts), and the pad value from the immediately-preceding
      // linalg.map/linalg.fill that zero/const-initializes dst's root buffer.
      if (!dstSubview) {
        copyOp.emitError("standalone memref.copy: destination size differs "
                         "from source but destination is not a subview — "
                         "unrecognized pattern, refusing to guess");
        ctx.lowering_failed_ = true;
        continue;
      }

      ArrayRef<int64_t> staticOffsets = dstSubview.getStaticOffsets();
      ArrayRef<int64_t> inShape = srcMemRef.getShape();
      // dstSubview.getSource() is the full (un-sliced) output memref.
      auto fullOutType = mlir::dyn_cast<MemRefType>(dstSubview.getSource().getType());
      if (!fullOutType || staticOffsets.size() != 4 || inShape.size() != 4) {
        copyOp.emitError("PAD-shaped memref.copy: expected rank-4 NHWC "
                         "tensors with static subview offsets");
        ctx.lowering_failed_ = true;
        continue;
      }
      ArrayRef<int64_t> fullOutShape = fullOutType.getShape();

      // Find the pad value: the linalg.map/linalg.fill writing dst's root,
      // emitted textually before this copy in the same block.
      int8_t padValue = 0;
      Value fullOutRoot = dstSubview.getSource();
      for (auto &fillOp : *block) {
        if (&fillOp == copyOp.getOperation()) break; // stop once we reach the copy
        if (auto mapOp = dyn_cast<linalg::MapOp>(&fillOp)) {
          if (mapOp.getDpsInitOperand(0)->get() == fullOutRoot) {
            // Body is `linalg.yield %const`; read the constant.
            auto yieldOp = cast<linalg::YieldOp>(mapOp.getBody()->getTerminator());
            if (auto constOp = yieldOp.getValues()[0].getDefiningOp<arith::ConstantOp>()) {
              if (auto intAttr = mlir::dyn_cast_or_null<IntegerAttr>(constOp.getValue()))
                padValue = static_cast<int8_t>(intAttr.getInt());
            }
          }
        } else if (auto fillOp2 = dyn_cast<linalg::FillOp>(&fillOp)) {
          if (fillOp2.getDpsInitOperand(0)->get() == fullOutRoot) {
            if (auto constOp = fillOp2.getInputs()[0].getDefiningOp<arith::ConstantOp>()) {
              if (auto intAttr = mlir::dyn_cast_or_null<IntegerAttr>(constOp.getValue()))
                padValue = static_cast<int8_t>(intAttr.getInt());
            }
          }
        }
      }

      uint32_t in_idx = ctx.getTensorIdx(src, src_bytes);
      uint32_t out_idx = ctx.getTensorIdx(fullOutRoot, dst_bytes == 0 ? 1 : getMemRefSizeBytes(fullOutType));

      NeonCPUFallbackPadInstr instr = {};
      instr.src_offset = 0;
      instr.dst_offset = 0;
      instr.pad_value = padValue;
      instr.out_n = static_cast<uint32_t>(fullOutShape[0]);
      instr.out_h = static_cast<uint32_t>(fullOutShape[1]);
      instr.out_w = static_cast<uint32_t>(fullOutShape[2]);
      instr.out_c = static_cast<uint32_t>(fullOutShape[3]);
      instr.in_n = static_cast<uint32_t>(inShape[0]);
      instr.in_h = static_cast<uint32_t>(inShape[1]);
      instr.in_w = static_cast<uint32_t>(inShape[2]);
      instr.in_c = static_cast<uint32_t>(inShape[3]);
      instr.off_n = static_cast<uint32_t>(staticOffsets[0]);
      instr.off_h = static_cast<uint32_t>(staticOffsets[1]);
      instr.off_w = static_cast<uint32_t>(staticOffsets[2]);
      instr.off_c = static_cast<uint32_t>(staticOffsets[3]);
      ctx.activeEmitter->appendCPUFallbackPad(instr, in_idx, out_idx);
    }
  }

#if NEON_LEGACY_NATIVE_CONV2D
  // 2.4) Process RecvOps (DMA_WRITE)
  for (auto &op : *block) {
    if (auto recv = dyn_cast<accel::RecvOp>(&op)) {
      if (ctx.richMode)
        continue;
      Value dst = recv.getDst();
      auto outputType = mlir::dyn_cast_or_null<MemRefType>(dst.getType());
      if (!outputType)
        continue;

      uint64_t size_bytes = getMemRefSizeBytes(outputType);
      if (size_bytes == 0)
        size_bytes = 1;

      uint32_t output_tensor_idx = ctx.getTensorIdx(dst, size_bytes);
      uint64_t dram_offset = computeSubViewDramOffset(dst, env);

      NeonDMAInstr dma_write = {};
      dma_write.opcode = NeonOpcode::DMA_WRITE;
      dma_write.channel = 2;
      dma_write.size_bytes = size_bytes;
      dma_write.src_offset = tile_bytes * 2;
      dma_write.dst_offset = dram_offset;

      ctx.activeEmitter->appendDMA(dma_write, 1002, output_tensor_idx);
    }
  }
#endif
}

// A module that folded entirely to a constant (no compute ops, no linalg ops)
// still has a real output: the constant itself. Find it so the emitter can
// materialize it rather than writing an empty .nsm. Returns nullptr if the
// module is not of that shape.
//
// LowerWeightsToGlobalsPass (LowerWeightsToGlobalsPass.cpp:177-210) turns folded
// constants into memref::GlobalOp + memref::GetGlobalOp, so the constant's bytes
// live in the global's `initial_value` DenseElementsAttr — the same
// representation this pass already reads for ordinary weights.
static mlir::DenseElementsAttr findFoldedConstantOutput(mlir::ModuleOp module,
                                                        uint64_t expected_bytes) {
  // First priority: check if main() explicitly accesses a global via get_global
  StringRef targetGlobalName = "";
  module.walk([&](memref::GetGlobalOp getGlobal) {
    targetGlobalName = getGlobal.getName();
  });

  if (!targetGlobalName.empty()) {
    for (auto globalOp : module.getOps<mlir::memref::GlobalOp>()) {
      if (globalOp.getSymName() == targetGlobalName) {
        if (auto dataAttr = mlir::dyn_cast_or_null<mlir::DenseElementsAttr>(
                globalOp.getConstantInitValue())) {
          return dataAttr;
        }
      }
    }
  }

  // Second priority: match on exact output byte size (ignoring _folder globals)
  mlir::DenseElementsAttr best = nullptr;
  for (auto globalOp : module.getOps<mlir::memref::GlobalOp>()) {
    if (globalOp.getSymName().ends_with("_folder"))
      continue;
    auto dataAttr = mlir::dyn_cast_or_null<mlir::DenseElementsAttr>(
        globalOp.getConstantInitValue());
    if (!dataAttr)
      continue;
    uint64_t bytes = getMemRefSizeBytes(dataAttr.getType());
    if (expected_bytes != 0) {
      if (bytes == expected_bytes)
        return dataAttr;
    } else if (!best || bytes > getMemRefSizeBytes(best.getType())) {
      best = dataAttr;
    }
  }
  return (expected_bytes != 0) ? nullptr : best;
}

void ConvertAccelToNSMPass::runOnOperation() {
  auto module = getOperation();
  BinaryEmitter localEmitter;
  NSMEmitContext ctx;
  ctx.activeEmitter = externalEmitter ? externalEmitter : &localEmitter;
  ctx.richMode = richModeOpt.getValue();
  ctx.emitLoops_ = emitLoopsOpt.getValue();
  ctx.targetName = targetNameOpt.getValue();
  ctx.cpuOpHook = cpuOpHook;

  for (auto globalOp : module.getOps<memref::GlobalOp>()) {
    auto type = mlir::dyn_cast_or_null<MemRefType>(globalOp.getType());
    if (!type)
      continue;
    if (auto dataAttr = mlir::dyn_cast_or_null<DenseElementsAttr>(
            globalOp.getConstantInitValue())) {
      if (type.getShape().size() == 4) {
        ArrayRef<char> raw = dataAttr.getRawData();
        ctx.pending_obp_.kernel_data.assign(raw.begin(), raw.end());
        ctx.pending_obp_.oc = type.getShape()[0];
      } else if (type.getShape().size() == 2 && type.getElementType().isInteger(8)) {
        ArrayRef<char> raw = dataAttr.getRawData();
        ctx.pending_obp_.kernel_data.assign(raw.begin(), raw.end());
        ctx.pending_obp_.oc = type.getShape()[1];
      } else if (type.getShape().size() <= 2) {
        if (type.getElementType().isInteger(32)) {
          auto raw = dataAttr.getValues<int32_t>();
          ctx.pending_obp_.bias_data.assign(raw.begin(), raw.end());
        } else if (type.getElementType().isInteger(64)) {
          auto raw = dataAttr.getValues<int64_t>();
          ctx.pending_obp_.multiplier_data.assign(raw.begin(), raw.end());
        } else if (type.getElementType().isInteger(8) &&
                   (type.getShape()[0] == 256 || type.getNumElements() == 256)) {
          auto raw = dataAttr.getValues<int8_t>();
          ctx.pending_obp_.silu_lut_data.assign(raw.begin(), raw.end());
          ctx.pending_obp_.is_silu = true;
        }
      }
    }
  }

  int64_t tileSize = 32;
  if (auto hwAttr =
          module->getAttrOfType<DictionaryAttr>(npu_mlir::kHWConfigAttr)) {
    if (auto ts = hwAttr.getAs<IntegerAttr>("tile_size"))
      tileSize = ts.getInt();
    if (auto aBuf = hwAttr.getAs<IntegerAttr>("a_buffer_size"))
      ctx.a_buffer_size_ = static_cast<uint64_t>(aBuf.getInt());
    if (auto cBuf = hwAttr.getAs<IntegerAttr>("c_buffer_size"))
      ctx.c_buffer_size_ = static_cast<uint64_t>(cBuf.getInt());
    if (auto aBank = hwAttr.getAs<IntegerAttr>("a_bank_size"))
      ctx.a_bank_size_ = static_cast<uint64_t>(aBank.getInt());
    if (auto bBank = hwAttr.getAs<IntegerAttr>("b_bank_size"))
      ctx.b_bank_size_ = static_cast<uint64_t>(bBank.getInt());
    if (auto ht = hwAttr.getAs<StringAttr>("has_target")) {
      if (ht.getValue() == "cpu-direct")
        ctx.cpuDirect = true;
    }
    if (auto cd = hwAttr.getAs<StringAttr>("cd_dma")) {
      ctx.cdOpgen = (cd.getValue() != "dma1d");
    }
  }
  if (nsmEnvFlag("NEON_CPU_DIRECT")) {
    ctx.cpuDirect = true;
    if (const char *dmaEnv = std::getenv("NEON_CD_DMA")) {
      if (std::strcmp(dmaEnv, "dma1d") == 0)
        ctx.cdOpgen = false;
    }
  }
  // Single source of truth for every emitter below.
  ctx.sa_tile_ = static_cast<uint32_t>(tileSize);

  uint64_t tile_bytes =
      static_cast<uint64_t>(tileSize) * static_cast<uint64_t>(tileSize);

  for (uint32_t idx : {1000, 1001, 1002}) {
    NeonMemAlloc alloc = {};
    alloc.tensor_idx = idx;
    alloc.offset =
        (idx == 1000) ? 0 : ((idx == 1001) ? tile_bytes : tile_bytes * 2);
    alloc.size_bytes = tile_bytes * 4;
    alloc.first_use_op = 0;
    alloc.last_use_op = 1000;
    ctx.activeEmitter->appendMemAlloc(alloc);
  }

  // Those three entries are SRAM tile descriptors sharing the same index space
  // as the DRAM scratch plan. Start the real bump allocator past their extent
  // (last one is at tile_bytes*2 with size tile_bytes*4) so a genuine scratch
  // tensor can never be handed an address that overlaps them.
  ctx.scratch_high_water_ = tile_bytes * 6;

  llvm::DenseMap<Value, int64_t> env;
  module.walk([&](func::FuncOp funcOp) {
    for (size_t a = 0; a < funcOp.getNumArguments(); ++a) {
      Value arg = funcOp.getArgument(a);
      uint32_t idx = ctx.getTensorIdx(arg, getMemRefSizeBytes(arg.getType()));
      if (a == 0)
        ctx.modelInputTensorIdx = idx;
      if (funcOp.getNumArguments() > 1 && a == funcOp.getNumArguments() - 1)
        ctx.modelOutputTensorIdx = idx;
    }
    if (funcOp.getNumArguments() == 1 && funcOp.getNumResults() > 0) {
      uint64_t ret_bytes = getMemRefSizeBytes(funcOp.getFunctionType().getResult(0));
      ctx.modelOutputTensorIdx = ctx.allocateTensor(ret_bytes, /*isModelIO=*/true);
    }
    if (!funcOp.getBody().empty()) {
      walkBlock(&funcOp.getBody().front(), env, tile_bytes,
                static_cast<uint32_t>(tileSize), ctx);
    }
  });

  if (ctx.hasQuantMetadata && !ctx.customQuantEmitted) {
    NeonQuantParams inputQp = {1.0f, ctx.modelInputZeroPoint, 8};
    NeonQuantParams outputQp = {1.0f, ctx.modelOutputZeroPoint, 8};
    ctx.activeEmitter->appendQuantParams(inputQp);
    ctx.activeEmitter->appendQuantParams(outputQp);
  }

  if (!externalEmitter && (!outputFilename.getValue().empty() || memorySink)) {
    std::string outPath = memorySink ? std::string("<memory>") : outputFilename.getValue();
    std::string targetStr = targetNameOpt.getValue();

    // Only saveNSMWithDump's NPUMLIR_DUMP_MLIR debug dump uses this text: do not
    // print the whole lowered module (dense weights included) otherwise (H7).
    std::string mlirText;
    if (!memorySink && BinaryEmitter::dumpMLIREnabled()) {
      llvm::raw_string_ostream ss(mlirText);
      getOperation()->print(ss);
    }

    if (!ctx.lowering_failed_ && ctx.activeEmitter->getNumOps() == 0) {
      bool hasLinalgOps = false;
      module.walk([&](Operation *op) {
        if (op->getName().getStringRef().starts_with("linalg.")) {
          if (!dyn_cast<linalg::FillOp>(op) && !op->hasAttr("npu_mlir.weight_layout_transpose") &&
              !op->hasAttr("npu_mlir.layout_transpose_absorbed"))
            hasLinalgOps = true;
        }
      });
      if (hasLinalgOps) {
        module.emitError("ConvertAccelToNSMPass failed: No compute ops emitted (unrecognized/unhandled linalg ops in module)");
        ctx.lowering_failed_ = true;
      } else {
        // No compute ops AND no linalg ops. Either the whole op folded to a
        // constant (legitimate — materialize it), or the module is genuinely
        // empty (a real failure that used to pass silently, writing an
        // empty .nsm; see this plan's Context).
        uint64_t out_bytes = 0;
        module.walk([&](func::FuncOp funcOp) {
          if (funcOp.getFunctionType().getNumResults() > 0) {
            out_bytes = getMemRefSizeBytes(funcOp.getFunctionType().getResult(0));
          }
        });
        if (out_bytes == 0 && ctx.modelOutputTensorIdx < ctx.tensor_sizes_.size())
          out_bytes = ctx.tensor_sizes_[ctx.modelOutputTensorIdx];

        auto constAttr = findFoldedConstantOutput(module, out_bytes);
        if (constAttr) {
          uint64_t const_full_bytes = getMemRefSizeBytes(constAttr.getType());
          if (const_full_bytes > 0 && (out_bytes == 0 || out_bytes == 1)) {
            out_bytes = const_full_bytes;
          }

          llvm::ArrayRef<char> raw = constAttr.getRawData();
          std::vector<char> splatBytes;
          const char *dataPtr = raw.data();
          size_t dataSize = raw.size();
          size_t targetSize = (out_bytes > 0) ? out_bytes : const_full_bytes;
          if (constAttr.isSplat() && targetSize > 0) {
            splatBytes.resize(targetSize);
            if (!raw.empty()) {
              for (size_t off = 0; off < targetSize; off += raw.size()) {
                size_t chunk = std::min(raw.size(), targetSize - off);
                std::memcpy(splatBytes.data() + off, raw.data(), chunk);
              }
            }
            dataPtr = splatBytes.data();
            dataSize = splatBytes.size();
          }
          ctx.activeEmitter->alignWeights(16);
          uint64_t const_off = ctx.activeEmitter->appendWeights(dataPtr, dataSize);

          NeonCPUFallbackConstCopyInstr cc = {};
          cc.opcode = NeonOpcode::CPU_FALLBACK;
          cc.fallback_id = NEON_CPU_FALLBACK_CONST_COPY;
          cc.const_offset = const_off;
          cc.dst_offset = 0; // patched by main.cpp to the real output pointer
          cc.size_bytes = static_cast<uint32_t>(dataSize);
          ctx.activeEmitter->appendCPUFallbackConstCopy(
              cc, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        } else if (out_bytes > 0) {
          // Pure identity / cast / view passthrough: emit a DMA copy
          NeonDMAInstr dma = {};
          dma.opcode = NeonOpcode::DMA_WRITE;
          dma.channel = 2; // Output channel DRAM -> DRAM
          dma.src_offset = 0;
          dma.dst_offset = 0;
          dma.size_bytes = static_cast<uint32_t>(out_bytes);
          ctx.activeEmitter->appendDMA(
              dma, ctx.modelInputTensorIdx, ctx.modelOutputTensorIdx);
        } else {
          module.emitError("ConvertAccelToNSMPass failed: no compute ops and no "
                           "folded constant output — refusing to write an empty NSM");
          ctx.lowering_failed_ = true;
        }
      }
    }

    if (ctx.lowering_failed_) {
      module.emitError() << "refusing to write " << outPath
                         << ": one or more ops could not be lowered";
      return signalPassFailure();
    }

    // Target vector-core generator: build the object and close every open launch before serializing.
    if (cpuOpHook && mlir::failed(cpuOpHook->finalize(*ctx.activeEmitter, module))) {
      module.emitError() << "refusing to write " << outPath << ": vector-core code generation failed";
      return signalPassFailure();
    }

    // Declare what this model actually needs, not a fixed 64KB. The firmware
    // compares this against sizeof(g_scratch_arena) and refuses to run a model
    // it cannot host -- a check that was dead while this value was a constant.
    size_t scratch_needed =
        static_cast<size_t>(std::max<uint64_t>(ctx.scratch_high_water_,
                                               kOutputAccumulatorSRAMBytes));
    if (memorySink) {
      if (!ctx.activeEmitter->serialize(memorySink->nsm, targetStr, ctx.modelDtype,
                                        ctx.modelInputTensorIdx,
                                        ctx.modelOutputTensorIdx, scratch_needed)) {
        module.emitError() << "Failed to serialize NSM binary";
        return signalPassFailure();
      }
      if (memorySink->wantBin) {
        const auto &w = ctx.activeEmitter->getWeightsSection();
        memorySink->bin.assign(w.begin(), w.end());
      }
      return;
    }

    if (!ctx.activeEmitter->saveNSMWithDump(
            outPath, targetStr, ctx.modelDtype, ctx.modelInputTensorIdx,
            ctx.modelOutputTensorIdx, scratch_needed, mlirText)) {
      module.emitError() << "Failed to save NSM binary to: " << outPath;
      return signalPassFailure();
    }

    std::string binPath = binOutputOpt;
    if (binPath.empty()) {
      binPath = outPath;
      if (binPath.size() > 4 && binPath.substr(binPath.size() - 4) == ".nsm") {
        binPath = binPath.substr(0, binPath.size() - 4) + ".bin";
      } else {
        binPath += ".bin";
      }
    }
    if (!ctx.activeEmitter->saveBin(binPath)) {
      module.emitWarning() << "Could not write BIN file: " << binPath;
    }
  }
}

} // namespace

std::unique_ptr<mlir::Pass>
createConvertAccelToNSMPass(BinaryEmitter *emitter,
                            const std::string &targetName,
                            const std::string &binOutputPath) {
  return std::make_unique<ConvertAccelToNSMPass>(emitter, targetName,
                                                 binOutputPath);
}

std::unique_ptr<mlir::Pass>
createConvertAccelToNSMPass(BinaryEmitter *emitter, const std::string &targetName,
                            const std::string &binOutputPath,
                            NSMMemorySink *memorySink, bool richMode,
                            bool emitLoops) {
  return std::make_unique<ConvertAccelToNSMPass>(emitter, targetName, binOutputPath,
                                                 richMode, emitLoops, memorySink);
}

std::unique_ptr<mlir::Pass>
createConvertAccelToNSMPass(BinaryEmitter *emitter, const std::string &targetName,
                            const std::string &binOutputPath,
                            NSMMemorySink *memorySink, bool richMode,
                            bool emitLoops, CpuOpEmitHook *cpuOpHook) {
  return std::make_unique<ConvertAccelToNSMPass>(emitter, targetName, binOutputPath,
                                                 richMode, emitLoops, memorySink, cpuOpHook);
}

} // namespace npu_mlir
