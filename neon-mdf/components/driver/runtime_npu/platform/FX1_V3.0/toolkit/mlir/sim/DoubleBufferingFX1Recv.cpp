#include "mlir/Pass/Pass.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/SCF/Transforms/Transforms.h"
#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "mlir/Dialect/Affine/IR/AffineOps.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/DoubleBufferingFX1Recv.h"

namespace mlir {
#define GEN_PASS_DEF_DOUBLEBUFFERINGFX1RECV
#include "VPFX1V2Passes.h.inc"
} // namespace mlir

using namespace mlir;

namespace {
struct DoubleBufferingFX1RecvPass : public impl::DoubleBufferingFX1RecvBase<DoubleBufferingFX1RecvPass> {
  void runOnOperation() override {
    auto module = getOperation();
    
    SmallVector<scf::ForOp, 4> targetLoops;
    module.walk([&](scf::ForOp forOp) {
      bool hasSend = false;
      bool hasRecv = false;
      forOp.walk([&](accel::SendOp) { hasSend = true; });
      forOp.walk([&](accel::RecvOp) { hasRecv = true; });
      
      if (hasSend && hasRecv) {
        bool innerHasBoth = false;
        forOp.walk([&](scf::ForOp inner) {
          if (inner != forOp) {
            bool iSend = false, iRecv = false;
            inner.walk([&](accel::SendOp) { iSend = true; });
            inner.walk([&](accel::RecvOp) { iRecv = true; });
            if (iSend && iRecv) innerHasBoth = true;
          }
        });
        if (!innerHasBoth) {
          llvm::errs() << "Found target loop for pipelining: " << forOp << "\n";
          targetLoops.push_back(forOp);
        }
      }
    });

    IRRewriter rewriter(module.getContext());
    for (scf::ForOp forOp : targetLoops) {
      scf::PipeliningOption options;
      options.supportDynamicLoops = false;
      options.getScheduleFn = [](scf::ForOp loop, std::vector<std::pair<Operation *, unsigned>> &schedule) {
        for (Operation &op : loop.getBody()->getOperations()) {
          if (isa<scf::YieldOp>(&op)) continue;

          unsigned stage = 0;
          if (isa<accel::RecvOp>(&op)) {
            stage = 1;
          } else if (auto applyOp = dyn_cast<affine::AffineApplyOp>(&op)) {
             // AffineApplyOp might be used by RecvOp, but could be used by SendOp too.
             // If used ONLY by RecvOp (or its SubViewOp), put it in stage 1.
             // For simplicity, let's keep all computation in stage 0. Subviews handle offsets based on loop iv correctly in pipelineForLoop!
          } else if (auto subview = dyn_cast<memref::SubViewOp>(&op)) {
             // If subview is used by RecvOp, put it in stage 1
             bool usedByRecv = false;
             for (Operation *user : subview->getUsers()) {
               if (isa<accel::RecvOp>(user)) usedByRecv = true;
             }
             if (usedByRecv) stage = 1;
          }
          schedule.push_back({&op, stage});
        }
      };

      rewriter.setInsertionPoint(forOp);
      auto res = scf::pipelineForLoop(rewriter, forOp, options);
      if (failed(res)) {
        llvm::errs() << "Failed to pipeline loop\n";
      } else {
        llvm::errs() << "Successfully pipelined loop! Dumping module:\n";
        module.dump();
      }
    }
  }
};
} // namespace

std::unique_ptr<OperationPass<ModuleOp>> mlir::createDoubleBufferingFX1RecvPass() {
  return std::make_unique<DoubleBufferingFX1RecvPass>();
}
