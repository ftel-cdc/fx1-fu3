//===----------------------------------------------------------------------===//
// AttachHWConfigPass.cpp
//
// MLIR Pass: --attach-hw-config
// Attaches hardware configuration parameters to the ModuleOp as an attribute
// dictionary (npu_mlir::kHWConfigAttr).
//===----------------------------------------------------------------------===//

#include "npu_mlir/Support/TargetContract.h"
#include "npu_mlir/Conversion/Conversion.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Builders.h"

namespace npu_mlir {

#define GEN_PASS_DECL
#define GEN_PASS_DEF_ATTACHHWCONFIG
#include "VPFX1V2Passes.h.inc"

namespace {

struct AttachHWConfigPass
    : public impl::AttachHWConfigBase<AttachHWConfigPass> {
  using impl::AttachHWConfigBase<AttachHWConfigPass>::AttachHWConfigBase;

  void runOnOperation() override {
    ModuleOp module = getOperation();
    MLIRContext *ctx = &getContext();
    OpBuilder builder(ctx);

    Type i64Ty = builder.getI64Type();
    auto kv = [&](llvm::StringRef k, int64_t v) {
      return NamedAttribute(builder.getStringAttr(k),
                            builder.getIntegerAttr(i64Ty, v));
    };

    module->setAttr(npu_mlir::kHWConfigAttr,
                    builder.getDictionaryAttr({
                        kv("tile_size", tileSize),
                        kv("a_buffer_size", aBufferSize),
                        kv("b_buffer_size", bBufferSize),
                        kv("c_buffer_size", cBufferSize),
                        kv("a_bank_size", aBankSize),
                        kv("b_bank_size", bBankSize),
                        kv("number_of_caches", numberOfCaches)}));
  }
};

} // namespace

std::unique_ptr<Pass> createAttachHWConfigPass() {
  return std::make_unique<AttachHWConfigPass>();
}

std::unique_ptr<Pass> createAttachHWConfigPass(int64_t tileSize, int64_t aBufferSize,
                                              int64_t bBufferSize, int64_t numberOfCaches) {
  AttachHWConfigOptions opts;
  opts.tileSize = tileSize;
  opts.aBufferSize = aBufferSize;
  opts.bBufferSize = bBufferSize;
  opts.cBufferSize = 196608;
  opts.aBankSize = aBufferSize / 2;
  opts.bBankSize = bBufferSize / 2;
  opts.numberOfCaches = numberOfCaches;
  return std::make_unique<AttachHWConfigPass>(opts);
}

std::unique_ptr<Pass> createAttachHWConfigPass(int64_t tileSize, int64_t aBufferSize,
                                              int64_t bBufferSize, int64_t cBufferSize,
                                              int64_t aBankSize, int64_t bBankSize,
                                              int64_t numberOfCaches) {
  AttachHWConfigOptions opts;
  opts.tileSize = tileSize;
  opts.aBufferSize = aBufferSize;
  opts.bBufferSize = bBufferSize;
  opts.cBufferSize = cBufferSize;
  opts.aBankSize = aBankSize;
  opts.bBankSize = bBankSize;
  opts.numberOfCaches = numberOfCaches;
  return std::make_unique<AttachHWConfigPass>(opts);
}

} // namespace npu_mlir
