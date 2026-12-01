//===- HoistFX1Recv.cpp - Hoist accel.recv ops ----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "mlir/Pass/Pass.h"
#include "device/VP_FX1_V2.0/toolkit/mlir/sim/HoistFX1Recv.h"
#include "npu_mlir/Dialect/Accel/IR/Accel.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/MemRef/IR/MemRef.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Affine/IR/AffineOps.h"
#include "llvm/ADT/SetVector.h"

namespace mlir {
#define GEN_PASS_DEF_HOISTFX1RECV
#include "VPFX1V2Passes.h.inc"
} // namespace mlir

using namespace mlir;

namespace {
struct HoistFX1RecvPass : public impl::HoistFX1RecvBase<HoistFX1RecvPass> {
  void runOnOperation() override {
    ModuleOp module = getOperation();
    
    SmallVector<accel::RecvOp, 4> recvOps;
    module.walk([&](accel::RecvOp op) {
      recvOps.push_back(op);
    });

    for (auto recvOp : recvOps) {
      scf::ForOp innermostForOp = recvOp->getParentOfType<scf::ForOp>();
      if (!innermostForOp) continue;

      Value iv = innermostForOp.getInductionVar();
      llvm::errs() << "Checking recv op in loop\n";
      
      // Collect operations to hoist via backward traversal
      llvm::SetVector<Operation*> opsToHoist;
      SmallVector<Value, 4> worklist;
      
      opsToHoist.insert(recvOp);
      for (Value operand : recvOp.getOperands()) {
        worklist.push_back(operand);
      }

      bool dependsOnIV = false;
      while (!worklist.empty()) {
        Value val = worklist.pop_back_val();
        
        if (val == iv) {
          llvm::errs() << "Failed to hoist because depends on IV: " << val << "\n";
          dependsOnIV = true;
          break;
        }

        if (Operation* defOp = val.getDefiningOp()) {
          // If defOp is outside the loop, it's safe and already available.
          if (!innermostForOp->isAncestor(defOp)) continue;

          // If defOp is inside, check if we can hoist it
          if (isa<arith::ConstantOp, memref::SubViewOp, affine::AffineMinOp, affine::AffineApplyOp>(defOp)) {
            if (opsToHoist.insert(defOp)) {
              llvm::errs() << "Inserting to opsToHoist: " << *defOp << "\n";
              for (Value operand : defOp->getOperands()) {
                llvm::errs() << "  Pushing operand: " << operand << "\n";
                worklist.push_back(operand);
              }
            }
          } else {
            // Cannot hoist unknown or side-effecting operations safely here
            llvm::errs() << "Failed to hoist because defOp is not constant/subview/affine: " << *defOp << "\n";
            dependsOnIV = true; 
            break;
          }
        } else if (BlockArgument arg = dyn_cast<BlockArgument>(val)) {
          // If the argument belongs to the innermost loop (iter_args), it depends on the loop.
          if (arg.getOwner() == innermostForOp.getBody()) {
            llvm::errs() << "Failed to hoist because depends on block arg\n";
            dependsOnIV = true;
            break;
          }
        }
      }

      if (!dependsOnIV) {
        // Safe to hoist. We need to preserve the original topological order.
        // We will scan the basic block from top to bottom and collect the ops that need to be hoisted.
        SmallVector<Operation*, 4> orderedOpsToHoist;
        for (Operation &op : innermostForOp.getBody()->getOperations()) {
          if (opsToHoist.contains(&op)) {
            orderedOpsToHoist.push_back(&op);
          }
        }
        llvm::errs() << "Successfully hoisted recv op!\n";

        // Move the collected operations to immediately after the innermostForOp.
        // We insert them after the ForOp, so we keep their relative order.
        Operation* insertPoint = innermostForOp.getOperation();
        for (Operation* op : orderedOpsToHoist) {
          op->moveAfter(insertPoint);
          insertPoint = op;
        }
      }
    }
  }
};
} // namespace

std::unique_ptr<OperationPass<ModuleOp>> mlir::createHoistFX1RecvPass() {
  return std::make_unique<HoistFX1RecvPass>();
}
