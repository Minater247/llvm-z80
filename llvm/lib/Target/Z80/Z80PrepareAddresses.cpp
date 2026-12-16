//===- Z80PrepareAddresses.cpp - Share adjacent addresses -------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "Z80Subtarget.h"
#include "Z80TargetMachine.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"

using namespace llvm;

static cl::opt<bool>
    ShareAdjacentAddresses("z80-share-adjacent-addresses", cl::Hidden,
                           cl::init(true),
                           cl::desc("Share repeated adjacent byte addresses"));

namespace {
/// Share bases between adjacent byte addresses before instruction selection.
class Z80PrepareAddresses : public FunctionPass {
  const Z80TargetMachine &TM;

public:
  static char ID;
  explicit Z80PrepareAddresses(const Z80TargetMachine &TM)
      : FunctionPass(ID), TM(TM) {}
  StringRef getPassName() const override { return "Z80 adjacent addresses"; }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }
  bool runOnFunction(Function &F) override;
};
} // namespace

// Absolute byte stores read A. Keep the arithmetic that produces the byte
// next to the store so an independent computation cannot evict it from A.
static bool placeStoreValues(Function &F) {
  bool Changed = false;
  for (Instruction &I : instructions(F)) {
    auto *S = dyn_cast<StoreInst>(&I);
    if (!S || !isa<Constant>(S->getPointerOperand()) ||
        !S->getValueOperand()->getType()->isIntegerTy(8))
      continue;
    auto *Producer = dyn_cast<Instruction>(S->getValueOperand());
    auto *Other = dyn_cast_or_null<BinaryOperator>(S->getPrevNode());
    if (!Producer || !Other || Other == Producer ||
        Producer->getParent() != S->getParent() ||
        Producer->getNextNode() != Other || !Other->getType()->isIntegerTy() ||
        llvm::is_contained(Other->operands(), Producer))
      continue;
    Instruction *Start = Producer;
    while (isa<CastInst>(Start)) {
      auto *Src = dyn_cast<Instruction>(Start->getOperand(0));
      if (!Src || Src != Start->getPrevNode() ||
          llvm::is_contained(Other->operands(), Src))
        break;
      Start = Src;
    }
    auto *II = dyn_cast<IntrinsicInst>(Start);
    if (!isa<BinaryOperator>(Start) &&
        !(II && (II->getIntrinsicID() == Intrinsic::fshl ||
                 II->getIntrinsicID() == Intrinsic::fshr)))
      continue;
    Other->moveBefore(Start->getIterator());
    Changed = true;
  }
  return Changed;
}

// A word XOR is zero exactly when its inputs agree. Testing its bytes
// with OR lets the result replace both operands across the branch.
static bool shareComparisonXors(Function &F) {
  SmallVector<std::pair<ICmpInst *, BinaryOperator *>, 4> Matches;
  for (auto &I : instructions(F)) {
    auto *Cmp = dyn_cast<ICmpInst>(&I);
    if (!Cmp || !Cmp->isEquality() ||
        !Cmp->getOperand(0)->getType()->isIntegerTy(16))
      continue;
    Value *L = Cmp->getOperand(0), *R = Cmp->getOperand(1);
    if (L == R || !L->hasNUses(2))
      continue;
    if (auto *K = dyn_cast<ConstantInt>(R)) {
      if (K->isZero())
        continue;
    } else if (!R->hasNUses(2)) {
      continue;
    }
    for (auto *U : L->users())
      if (auto *X = dyn_cast<BinaryOperator>(U))
        if (X->getOpcode() == Instruction::Xor &&
            (X->getOperand(0) == R || X->getOperand(1) == R))
          Matches.emplace_back(Cmp, X);
  }
  if (Matches.empty())
    return false;
  DominatorTree DT(F);
  bool Changed = false;
  for (auto [Cmp, X] : Matches) {
    if (DT.dominates(Cmp, X))
      X->moveBefore(Cmp->getIterator());
    else if (!DT.dominates(X, Cmp))
      continue;
    Cmp->setOperand(0, X);
    Cmp->setOperand(1, ConstantInt::get(X->getType(), 0));
    Changed = true;
  }
  return Changed;
}

/// Express neighboring byte addresses relative to one live base.
/// Disjoint constant bits prove that their difference is a fixed displacement.
/// The base must dominate its neighbor, whose uses are byte loads and stores.
bool Z80PrepareAddresses::runOnFunction(Function &F) {
  const auto &ST = *TM.getSubtargetImpl(F);
  if (skipFunction(F) || !ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  bool Changed = placeStoreValues(F);
  Changed |= shareComparisonXors(F);
  if (!ShareAdjacentAddresses)
    return Changed;
  struct Address {
    IntToPtrInst *Pointer;
    Value *Base;
    APInt Offset;
  };
  SmallVector<Address, 16> Addresses;
  for (Instruction &I : instructions(F)) {
    auto *P = dyn_cast<IntToPtrInst>(&I);
    if (!P || P->getAddressSpace() ||
        !P->getOperand(0)->getType()->isIntegerTy(16))
      continue;
    auto *B = dyn_cast<BinaryOperator>(P->getOperand(0));
    if (!B || B->getOpcode() != Instruction::Or)
      continue;
    auto *C = dyn_cast<ConstantInt>(B->getOperand(1));
    if (!C || !llvm::all_of(P->users(), [P](User *U) {
          if (auto *L = dyn_cast<LoadInst>(U))
            return L->getPointerOperand() == P && L->getType()->isIntegerTy(8);
          if (auto *S = dyn_cast<StoreInst>(U))
            return S->getPointerOperand() == P &&
                   S->getValueOperand()->getType()->isIntegerTy(8);
          return false;
        }))
      continue;
    KnownBits Bits = computeKnownBits(B->getOperand(0), F.getDataLayout());
    if ((Bits.Zero & C->getValue()) != C->getValue())
      continue;
    if (Addresses.size() == 64)
      return Changed;
    Addresses.push_back({P, B->getOperand(0), C->getValue()});
  }
  if (Addresses.size() < 2)
    return Changed;
  DominatorTree DT(F);
  SmallPtrSet<IntToPtrInst *, 8> Replaced;
  DenseMap<Value *, SmallVector<Instruction *, 2>> Shared;
  for (const auto &A : Addresses)
    for (const auto &B : Addresses) {
      APInt Difference = A.Offset - B.Offset;
      if (A.Base != B.Base ||
          (!Difference.isOne() && !Difference.isAllOnes()) ||
          Replaced.contains(A.Pointer) || Replaced.contains(B.Pointer) ||
          !DT.dominates(B.Pointer, A.Pointer))
        continue;
      // CodeGenPrepare can sink separate casts of the same integer into
      // several blocks. Keep a dominating displacement shared so selection
      // sees the complete address lifetime, including single-use casts.
      auto &Earlier = Shared[A.Pointer->getOperand(0)];
      Instruction *P = nullptr;
      for (auto *Candidate : Earlier)
        if (DT.dominates(Candidate, A.Pointer)) {
          P = Candidate;
          break;
        }
      if (!P) {
        IRBuilder<> At(A.Pointer);
        P = cast<Instruction>(At.CreateGEP(
            At.getInt8Ty(), B.Pointer,
            ConstantInt::get(F.getContext(), Difference), "adjacent.address"));
        Earlier.push_back(P);
      }
      A.Pointer->replaceAllUsesWith(P);
      Replaced.insert(A.Pointer);
      Changed = true;
      break;
    }
  for (auto *P : Replaced)
    P->eraseFromParent();
  return Changed;
}

char Z80PrepareAddresses::ID;
FunctionPass *llvm::createZ80PrepareAddresses(const Z80TargetMachine &TM) {
  return new Z80PrepareAddresses(TM);
}
