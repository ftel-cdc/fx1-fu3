#pragma once

#include "device/VP_FX1_V2.0/VPFX1V2NPUTarget.h"
#include "device/VP_FX1_V2.0/toolkit/VPFX1V2Config.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/AccelToNSMPass.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/Passes.h"
#include "toolkit/target/StudioPaths.h"
#include "toolkit/target/TargetBackend.h"
#include "toolkit/target/TargetBackendRegistry.h"

#include "mlir/Dialect/Linalg/IR/Linalg.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Pass/PassRegistry.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <string>

#ifndef NEON_VPFX1V2_HW_CONFIG_DIR
#error "NEON_VPFX1V2_HW_CONFIG_DIR is defined by device/VP_FX1_V2.0/toolkit/CMakeLists.txt"
#endif

namespace vp_fx1_v2 {

constexpr const char *kName = "VP_FX1_V2.0";

inline bool envFlag(const char *name) {
  const char *v = std::getenv(name);
  return v && *v && llvm::StringRef(v) != "0";
}

inline bool parseBool(const std::string &key, const std::string &v, bool &out, std::string &err) {
  if (v == "true" || v == "1" || v == "on") { out = true; return true; }
  if (v == "false" || v == "0" || v == "off") { out = false; return true; }
  err = "option " + key + " expects true|false, got '" + v + "'";
  return false;
}

inline std::string quote(const std::string &v) {
  return v.find_first_of(" \t\n;<>,()[]=\"{}") == std::string::npos ? v : "\"" + v + "\"";
}

inline std::string kv(const char *k, int64_t v) { return std::string(k) + "=" + std::to_string(v); }

/// Accepted TargetOptions of the VP_FX1 family. A derived backend handles its own keys first and
/// passes the rest to parseKey(); unknown keys are rejected by parse().
struct Options {
  std::string hw_config_dir = neon::toolkit::relocate(NEON_VPFX1V2_HW_CONFIG_DIR);
  bool custom_hw_config = false;
  bool rich = false;
  bool emit_loops = false;
  bool cap_k_to_bank = false;
  bool has_cin_split = !envFlag("NEON_HAS_DISABLE");
  int64_t has_force_tile_cin = std::atoll(std::getenv("NEON_HAS_FORCE_TILE_CIN")
                                              ? std::getenv("NEON_HAS_FORCE_TILE_CIN") : "0");
  bool has_y_used = !envFlag("NEON_HAS_NO_Y_USED");
  bool has_flat_1x1 = !envFlag("NEON_HAS_NO_FLAT_1X1");
  std::string has_dw_backend;            // "" = compute-tile-sizes default ("has"); "has" | "native" | "cpu" | "vcore"

  bool parseKey(const std::string &k, const std::string &v, std::string &err) {
    if (k == "hw-config-dir") { hw_config_dir = v; custom_hw_config = true; return true; }
    if (k == "rich") return parseBool(k, v, rich, err);
    if (k == "emit-loops") return parseBool(k, v, emit_loops, err);
    if (k == "cap-k-to-bank") return parseBool(k, v, cap_k_to_bank, err);
    if (k == "has-cin-split") return parseBool(k, v, has_cin_split, err);
    if (k == "has-y-used") return parseBool(k, v, has_y_used, err);
    if (k == "has-flat-1x1") return parseBool(k, v, has_flat_1x1, err);
    if (k == "has-force-tile-cin") {
      if (llvm::StringRef(v).getAsInteger(10, has_force_tile_cin)) {
        err = "has-force-tile-cin expects an integer, got '" + v + "'";
        return false;
      }
      return true;
    }
    if (k == "dw-backend") {
      if (v != "has" && v != "native" && v != "cpu" && v != "vcore") {
        err = "dw-backend expects has|native|cpu|vcore, got '" + v + "'";
        return false;
      }
      has_dw_backend = v;
      return true;
    }
    return false;
  }

  bool parse(const neon::toolkit::TargetOptions &in, std::string &err) {
    bool capSet = false;
    for (const auto &[k, v] : in) {
      if (k == "cap-k-to-bank") capSet = true;
      if (!parseKey(k, v, err)) {
        if (err.empty())
          err = "unknown target option '" + k + "' (see --list-targets)";
        return false;
      }
    }
    if (!capSet)
      cap_k_to_bank = rich; // fragment/C-API driver behaviour
    return true;
  }
};

/// TargetCompiler of every HasNpuTop device (VP_FX1_V2.0, VP_FX1_C910). Stage pipelines are those of
/// fx1_tools/capi/pipeline_spec.py; `targetName` is written into the .nsm header by stage 10.
class VPFX1V2Compiler : public neon::toolkit::TargetCompiler {
public:
  VPFX1V2Compiler(HWConfig hw, Options opts, std::string targetName)
      : hw_(std::move(hw)), opts_(std::move(opts)), targetName_(std::move(targetName)) {}

  // ---- the textual pipelines (pipeline_spec.py: hw_config / top_to_linalg / generic_to_fx1) ----
  std::string hwAnnotation() const {
    return "attach-hw-config{" + kv("tile-size", hw_.tile_size) + " " +
           kv("a-buffer-size", hw_.a_buffer_size) + " " + kv("b-buffer-size", hw_.b_buffer_size) + " " +
           kv("c-buffer-size", hw_.c_buffer_size) + " " + kv("a-bank-size", hw_.a_bank_size) + " " +
           kv("b-bank-size", hw_.b_bank_size) + " " + kv("number-of-caches", hw_.number_of_caches) +
           "},compute-tile-sizes,attach-hw-map{map-params=" + quote(hw_.hw_map_params) + "}";
  }

  /// fx1_tools.pipeline.lowering.compute_tile_sizes_options()
  std::string computeTileSizesOptions() const {
    std::string s;
    auto add = [&](const std::string &o) { s += (s.empty() ? "" : " ") + o; };
    if (!opts_.has_dw_backend.empty()) add("has-dw-backend=" + opts_.has_dw_backend);
    if (opts_.cap_k_to_bank) add("cap-k-to-bank=true");
    if (!opts_.has_flat_1x1) add("has-flat-1x1=false");
    if (opts_.rich || !opts_.has_cin_split) { add("has-cin-split=false"); return s; }
    if (opts_.has_force_tile_cin > 0) add(kv("has-force-tile-cin", opts_.has_force_tile_cin));
    if (!opts_.has_y_used) add("has-y-used=false");
    return s;
  }

  std::string linalgLegalization() const {
    std::string cts = computeTileSizesOptions();
    return "conv2d-to-gemm{" + kv("tile-size", hw_.tile_size) + "}," +
           "depthwise-conv2d-to-gemm{" + kv("tile-size", hw_.tile_size) + "}," +
           (cts.empty() ? std::string("compute-tile-sizes") : "compute-tile-sizes{" + cts + "}");
  }

  /// PassOptionsBuilder.build() + pipeline_spec.fragment_pass9_options(has_matmul)
  std::string lowering(bool hasMatmul) const {
    return std::string("test-generic-to-fx1{anchor-op=") +
           (hasMatmul ? "linalg.matmul" : "linalg.generic") +
           " dma-address=" + hw_.dma[0] + " dma-input-address=" + hw_.dma[1] +
           " dma-input-buffer-size=" + hw_.dma[2] + " dma-output-address=" + hw_.dma[3] +
           " dma-output-buffer-size=" + hw_.dma[4] + " " + kv("a-buffer-size", hw_.a_buffer_size) +
           " " + kv("b-buffer-size", hw_.b_buffer_size) + " " + kv("accel-tile-size", hw_.tile_size) +
           " " + kv("element-size", hw_.element_size) + " " +
           kv("number-of-caches", hw_.number_of_caches) +
           " loop-permutation=" + (hasMatmul ? hw_.loop_permutation : std::string()) +
           " opcode-map=\"" + hw_.opcode_map + "\" opcode-flow=\"" + hw_.opcode_flow +
           "\" init-flow=\"reset\"}";
  }

  /// Parses every pipeline once, so the hooks below cannot fail later.
  bool validate(std::string &err) const {
    for (const std::string &p : {hwAnnotation(), linalgLegalization(), lowering(true), lowering(false)}) {
      mlir::OpPassManager scratch(mlir::ModuleOp::getOperationName());
      std::string msg;
      llvm::raw_string_ostream os(msg);
      if (mlir::failed(mlir::parsePassPipeline(p, scratch, os))) {
        err = targetName_ + ": invalid pass pipeline '" + p + "': " + os.str();
        return false;
      }
    }
    return true;
  }

  // ---- TargetCompiler ----
  void addHWAnnotationPasses(mlir::OpPassManager &pm) const override { add(pm, hwAnnotation()); }
  void addLinalgLegalizationPasses(mlir::OpPassManager &pm) const override { add(pm, linalgLegalization()); }

  void addLoweringPasses(mlir::OpPassManager &pm, mlir::ModuleOp module) const override {
    bool hasMatmul = false;
    module.walk([&](mlir::linalg::MatmulOp) {
      hasMatmul = true;
      return mlir::WalkResult::interrupt();
    });
    add(pm, lowering(hasMatmul));
  }

  mlir::LogicalResult emit(mlir::ModuleOp module, neon::toolkit::EmitResult &out, bool want_bin) const override {
    npu_mlir::NSMMemorySink sink;
    sink.wantBin = want_bin;
    mlir::PassManager pm(module.getContext(), mlir::ModuleOp::getOperationName());
    pm.addPass(npu_mlir::createConvertAccelToNSMPass(nullptr, targetName_.c_str(), "", &sink,
                                                     opts_.rich, opts_.emit_loops));
    if (mlir::failed(pm.run(module)))
      return mlir::failure();
    out.nsm = std::move(sink.nsm);
    out.bin = std::move(sink.bin);
    return mlir::success();
  }

protected:
  void add(mlir::OpPassManager &pm, const std::string &pipeline) const {
    if (mlir::failed(mlir::parsePassPipeline(pipeline, pm, llvm::errs())))
      llvm::report_fatal_error(llvm::Twine(targetName_) + ": pipeline rejected after validation: " + pipeline);
  }

  HWConfig hw_;
  Options opts_;
  std::string targetName_;
};

} // namespace vp_fx1_v2
