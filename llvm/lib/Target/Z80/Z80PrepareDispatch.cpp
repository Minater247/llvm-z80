//===- Z80PrepareDispatch.cpp - Place switch fields ===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "Z80Subtarget.h"
#include "Z80TargetMachine.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/Local.h"
#include <memory>

using namespace llvm;

static cl::opt<bool> PrepareDispatch(
    "z80-prepare-dispatch", cl::Hidden, cl::init(true),
    cl::desc("Compute shared byte fields in their dispatch handlers"));

namespace {
/// Place decoded byte fields in the handlers that use them to reduce
/// register pressure across dispatch.
class Z80PrepareDispatch : public FunctionPass {
  const Z80TargetMachine &TM;

public:
  static char ID;
  explicit Z80PrepareDispatch(const Z80TargetMachine &TM)
      : FunctionPass(ID), TM(TM) {}
  StringRef getPassName() const override {
    return "Z80 dispatch field placement";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }
  bool runOnFunction(Function &F) override;
};
} // namespace

// A handler reached only by explicit cases may need just one bit of the
// original byte to identify a case. Every other incoming case must differ
// from the tested value at that bit.
static bool simplifyCaseTest(SwitchInst &Switch, BasicBlock *Root, ICmpInst &Cmp) {
  auto *Shift = dyn_cast<BinaryOperator>(Switch.getCondition());
  auto *Case = dyn_cast<ConstantInt>(Cmp.getOperand(1));
  if (!Case || !Cmp.isEquality() || Cmp.getOperand(0) != Shift || !Shift ||
      Shift->getOpcode() != Instruction::LShr ||
      Root == Switch.getDefaultDest() ||
      Root->getUniquePredecessor() != Switch.getParent())
    return false;
  auto *Amount = dyn_cast<ConstantInt>(Shift->getOperand(1));
  if (!Amount || Amount->getZExtValue() >= 8)
    return false;
  unsigned Bits = 255;
  bool Found = false;
  for (auto Entry : Switch.cases()) {
    if (Entry.getCaseSuccessor() != Root)
      continue;
    if (Entry.getCaseValue() == Case)
      Found = true;
    else
      Bits &= Entry.getCaseValue()->getZExtValue() ^ Case->getZExtValue();
  }
  if (!Found || Bits == 255)
    return false;
  // If no single bit identifies the case, compare the whole field in
  // place. One mask costs less than two or more single-bit shifts.
  unsigned ShiftBy = Amount->getZExtValue();
  unsigned Mask = Bits ? (Bits & -Bits) << ShiftBy : (255 << ShiftBy) & 255;
  unsigned Value = Case->getZExtValue() << ShiftBy;
  if (Value > 255 || Mask > 255 || (!Bits && ShiftBy < 2))
    return false;
  IRBuilder<> B(&Cmp);
  Cmp.setOperand(0, B.CreateAnd(Shift->getOperand(0), Mask));
  Cmp.setOperand(1, B.getInt8(Bits ? 0 : Value));
  if (Bits && (Value & Mask))
    Cmp.setPredicate(Cmp.getInversePredicate());
  Cmp.setSameSign(false);
  return true;
}

/// Compute byte fields in the branch or switch handlers that consume them.
/// Each destination dominates its replaced uses and shares the input byte
/// with the dispatch. Fields contain up to two constant masks or shifts and
/// remain outside loops deeper than their original block.
bool Z80PrepareDispatch::runOnFunction(Function &F) {
  const auto &ST = *TM.getSubtargetImpl(F);
  if (!PrepareDispatch || skipFunction(F) || !ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  std::unique_ptr<DominatorTree> DT;
  std::unique_ptr<LoopInfo> Loops;
  bool Changed = false;
  unsigned RemainingClones = 128;
  for (BasicBlock &BB : F) {
    auto *Switch = dyn_cast<SwitchInst>(BB.getTerminator());
    auto *Branch = dyn_cast<CondBrInst>(BB.getTerminator());
    if (!Switch && !Branch)
      continue;
    auto IsField = [&](Value *V) {
      auto *I = dyn_cast<BinaryOperator>(V);
      return I && I->getParent() == &BB && I->getType()->isIntegerTy(8) &&
             isa<ConstantInt>(I->getOperand(1)) &&
             (I->getOpcode() == Instruction::And ||
              I->getOpcode() == Instruction::LShr);
    };
    SmallVector<Instruction *, 8> Fields;
    for (Instruction &I : BB)
      if (IsField(&I))
        Fields.push_back(&I);
    if (Fields.empty())
      continue;
    if (!DT) {
      DT = std::make_unique<DominatorTree>(F);
      Loops = std::make_unique<LoopInfo>(*DT);
    }
    auto *Dispatch = DT->getNode(&BB);
    if (!Dispatch)
      continue;
    unsigned Depth = Loops->getLoopDepth(&BB);
    unsigned Handlers = 0;
    for (auto *Child : *Dispatch)
      if (Loops->getLoopDepth(Child->getBlock()) <= Depth && ++Handlers == 2)
        break;
    if (Handlers < 2)
      continue;
    for (Instruction *I : llvm::reverse(Fields)) {
      if (isInstructionTriviallyDead(I)) {
        I->eraseFromParent();
        Changed = true;
        continue;
      }
      SmallVector<Instruction *, 2> Chain{I};
      Value *Input = I->getOperand(0);
      if (IsField(Input)) {
        Chain.push_back(cast<Instruction>(Input));
        Input = Chain.back()->getOperand(0);
      }
      // Reusing an input already live into the handlers releases the decoded
      // field without introducing a new live value across the dispatch.
      bool InputLive = llvm::any_of(Input->users(), [&](User *U) {
        auto *Use = dyn_cast<Instruction>(U);
        return Use && Use->getParent() != &BB;
      });
      if (!InputLive)
        continue;
      SmallMapVector<BasicBlock *, SmallVector<Use *, 2>, 8> Uses;
      bool Valid = true;
      for (Use &U : I->uses()) {
        auto *User = dyn_cast<Instruction>(U.getUser());
        if (User == BB.getTerminator())
          continue;
        if (!User || isa<PHINode>(User) || User->getParent() == &BB) {
          Valid = false;
          break;
        }
        // Find the handler on the path to this use without scanning every
        // destination of a large switch.
        auto *Node = DT->getNode(User->getParent());
        if (!Node || !DT->dominates(Dispatch, Node)) {
          Valid = false;
          break;
        }
        while (Node->getIDom() != Dispatch)
          Node = Node->getIDom();
        BasicBlock *Root = Node->getBlock();
        if (Loops->getLoopDepth(Root) > Depth ||
            Root->getFirstInsertionPt() == Root->end()) {
          Valid = false;
          break;
        }
        Uses[Root].push_back(&U);
      }
      unsigned Clones = Uses.size() * Chain.size();
      if (!Valid || Uses.empty() || Clones > 16 || Clones > RemainingClones)
        continue;
      // An input consumed in a destination is already live at the dispatch.
      // Sharing it between handlers can release several decoded fields at
      // the point where the jump table also needs address registers.
      if (llvm::none_of(Uses, [&](const auto &Entry) {
            BasicBlock *Root = Entry.first;
            return llvm::any_of(Input->users(), [&](User *U) {
              auto *Use = dyn_cast<Instruction>(U);
              return Use && !isa<PHINode>(Use) &&
                     DT->dominates(Root, Use->getParent());
            });
          }))
        continue;
      RemainingClones -= Clones;
      for (auto &[Root, Users] : Uses) {
        // More tests can amortize a shared extraction across the handler.
        if (Switch && Switch->getCondition() == I && Users.size() <= 2) {
          llvm::erase_if(Users, [Switch, Handler = Root](Use *U) {
            auto *Cmp = dyn_cast<ICmpInst>(U->getUser());
            return Cmp && simplifyCaseTest(*Switch, Handler, *Cmp);
          });
          if (Users.empty())
            continue;
        }
        Value *V = Input;
        auto Insert = Root->getFirstInsertionPt();
        for (Instruction *Part : llvm::reverse(Chain)) {
          auto *Clone = Part->clone();
          Clone->setOperand(0, V);
          Clone->setName("dispatch.field");
          Clone->insertBefore(Insert);
          V = Clone;
        }
        for (Use *U : Users)
          U->set(V);
      }
      Changed = true;
      // Drop the replaced child before examining its input. A dead mask
      // would otherwise pin the shared shift in the original block.
      if (isInstructionTriviallyDead(I))
        I->eraseFromParent();
    }
  }
  return Changed;
}

char Z80PrepareDispatch::ID;
FunctionPass *llvm::createZ80PrepareDispatch(const Z80TargetMachine &TM) {
  return new Z80PrepareDispatch(TM);
}
