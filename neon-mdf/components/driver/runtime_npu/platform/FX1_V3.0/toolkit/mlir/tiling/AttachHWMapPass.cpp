//===----------------------------------------------------------------------===//
// AttachHWMapPass.cpp
//
// MLIR Pass: --attach-hw-map
// Attaches hardware register map attributes to ModuleOp ("npu_mlir.hw_map")
// from key-value pairs in map-params (e.g. "npu_base=0x48102000 srama_offset=0x40000").
//===----------------------------------------------------------------------===//

#include "npu_mlir/Conversion/Conversion.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Builders.h"
#include "llvm/ADT/SmallVector.h"
#include <sstream>

namespace npu_mlir {

#define GEN_PASS_DECL
#define GEN_PASS_DEF_ATTACHHWMAP
#include "VPFX1V2Passes.h.inc"

namespace {

struct AttachHWMapPass
    : public impl::AttachHWMapBase<AttachHWMapPass> {
  using impl::AttachHWMapBase<AttachHWMapPass>::AttachHWMapBase;

  void runOnOperation() override {
    ModuleOp module = getOperation();
    MLIRContext *ctx = &getContext();
    OpBuilder builder(ctx);

    llvm::SmallVector<NamedAttribute, 32> attrs;
    Type i64Ty = builder.getI64Type();

    std::string str = hwMapStr;
    for (char &c : str) {
      if (c == ';') c = ' ';
    }

    std::istringstream iss(str);
    std::string token;
    while (iss >> token) {
      size_t eqPos = token.find('=');
      if (eqPos == std::string::npos) continue;
      std::string key = token.substr(0, eqPos);
      std::string valStr = token.substr(eqPos + 1);

      uint64_t val = 0;
      if (valStr.rfind("0x", 0) == 0 || valStr.rfind("0X", 0) == 0) {
        val = std::strtoull(valStr.c_str(), nullptr, 16);
      } else {
        val = std::strtoull(valStr.c_str(), nullptr, 10);
      }

      attrs.push_back(NamedAttribute(builder.getStringAttr(key),
                                     builder.getIntegerAttr(i64Ty, val)));
    }

    module->setAttr("npu_mlir.hw_map", builder.getDictionaryAttr(attrs));
  }
};

} // namespace

std::unique_ptr<Pass> createAttachHWMapPass() {
  return std::make_unique<AttachHWMapPass>();
}

std::unique_ptr<Pass> createAttachHWMapPass(const std::string &hwMapStr) {
  AttachHWMapOptions opts;
  opts.hwMapStr = hwMapStr;
  return std::make_unique<AttachHWMapPass>(opts);
}

} // namespace npu_mlir
