//===- Z80FastCall.cpp - Choose registers for local calls -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80TargetMachine.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"

using namespace llvm;
using namespace llvm::PatternMatch;

namespace {
class Z80FastCallPlanner : public ModulePass {
  Z80TargetMachine &TM;

public:
  static char ID;
  explicit Z80FastCallPlanner(Z80TargetMachine &TM) : ModulePass(ID), TM(TM) {}
  StringRef getPassName() const override { return "Z80 Fast Call Planning"; }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesAll();
  }
  bool runOnModule(Module &M) override {
    TM.planFastCalls(M);
    return false;
  }
};
} // namespace

char Z80FastCallPlanner::ID;

ModulePass *llvm::createZ80FastCallPlanner(Z80TargetMachine &TM) {
  return new Z80FastCallPlanner(TM);
}

namespace {
struct Preference {
  Type *Ty;
  SmallVector<std::pair<MCPhysReg, int>, 4> Savings;

  void prefer(MCPhysReg R, int Cost) {
    for (auto &[Reg, Score] : Savings)
      if (Reg == R) {
        Score += Cost;
        return;
      }
    Savings.emplace_back(R, Cost);
  }

  int score(MCPhysReg R) const {
    for (auto [Reg, Score] : Savings)
      if (Reg == R)
        return Score;
    return 0;
  }
};
} // namespace

static bool isScalar(Type *Ty) {
  return Ty->isIntegerTy(8) || Ty->isIntegerTy(16) ||
         (Ty->isPointerTy() && Ty->getPointerAddressSpace() == 0);
}

static void scoreProducer(Preference &P, const Value *V) {
  if (P.Ty->isIntegerTy(8)) {
    auto *L = dyn_cast<LoadInst>(V);
    if (isa<BinaryOperator, CallInst>(V) ||
        (L && isa<Constant>(L->getPointerOperand())))
      P.prefer(Z80::A, 4);
  } else if (isa<CallInst>(V) || isa<GetElementPtrInst>(V) ||
             (isa<BinaryOperator>(V) &&
              !isa<Constant>(cast<BinaryOperator>(V)->getOperand(1))))
    P.prefer(Z80::HL, 8);
}

// An accumulator argument has to be copied out again if another operation
// needs A before its first use.
static bool reachesAccumulator(const Argument &A) {
  for (const Instruction &I : A.getParent()->getEntryBlock()) {
    if (llvm::is_contained(I.operands(), &A))
      return isa<BinaryOperator, ICmpInst, StoreInst, IntrinsicInst,
                 ReturnInst>(I);
    if (isa<LoadInst, StoreInst, CallBase, BinaryOperator, CmpInst>(I))
      return false;
  }
  return false;
}

static void scoreUses(Preference &P, const Value &V) {
  for (const Use &U : V.uses()) {
    User *I = U.getUser();
    if (P.Ty->isIntegerTy(8)) {
      auto *S = dyn_cast<StoreInst>(I);
      auto *II = dyn_cast<IntrinsicInst>(I);
      if (isa<BinaryOperator, ICmpInst, ReturnInst>(I) ||
          (II && (II->getIntrinsicID() == Intrinsic::fshl ||
                  II->getIntrinsicID() == Intrinsic::fshr)) ||
          (S && isa<Constant>(S->getPointerOperand())))
        P.prefer(Z80::A, 4);
      continue;
    }
    if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
      if (GEP->getPointerOperand() != &V &&
          isa<ConstantPointerNull>(GEP->getPointerOperand()) &&
          GEP->getNumIndices() == 1)
        scoreUses(P, *GEP);
      else if (GEP->hasAllConstantIndices() && !GEP->hasAllZeroIndices())
        P.prefer(Z80::IY, 8);
      else if (U.getOperandNo() == 0 && !GEP->hasAllConstantIndices())
        P.prefer(Z80::HL, 8);
    } else if (auto *MT = dyn_cast<MemTransferInst>(I)) {
      if (V.getType()->isPointerTy())
        P.prefer(MT->getRawDest() == &V ? Z80::DE : Z80::HL, 8);
      else
        P.prefer(Z80::BC, 8);
    } else if (isa<ReturnInst>(I) ||
               (I->getType()->isIntegerTy(16) && isa<BinaryOperator>(I) &&
                !isa<Constant>(I->getOperand(1))))
      P.prefer(Z80::HL, 8);
  }
}

// A word and either of its bytes compete for the same storage. Search in
// calling convention order so equal costs keep the usual register choices.
static bool assign(ArrayRef<Preference> Values, const Z80RegisterInfo &TRI,
                   SmallVectorImpl<MCPhysReg> &Best, bool Results) {
  static constexpr MCPhysReg Bytes[] = {Z80::E, Z80::D, Z80::C, Z80::B,
                                        Z80::L, Z80::H, Z80::A};
  static constexpr MCPhysReg Words[] = {Z80::DE, Z80::BC, Z80::HL, Z80::IY};
  static constexpr MCPhysReg Pointers[] = {Z80::IY, Z80::DE, Z80::BC, Z80::HL};
  static constexpr MCPhysReg RetBytes[] = {Z80::A, Z80::L, Z80::H, Z80::E,
                                           Z80::D, Z80::C, Z80::B};
  static constexpr MCPhysReg RetWords[] = {Z80::HL, Z80::DE, Z80::BC};

  // The sum of the best remaining scores ignores interference and bounds
  // what any completion can save. Tied layouts need no further exploration.
  SmallVector<int, 8> Bound(Values.size() + 1);
  for (unsigned I = Values.size(); I--;) {
    int Max = 0;
    for (auto &Entry : Values[I].Savings)
      Max = std::max(Max, Entry.second);
    Bound[I] = Bound[I + 1] + Max;
  }
  SmallVector<MCPhysReg, 8> Current;
  int BestScore = -1;
  auto Search = [&](auto &&Self, unsigned I, int Score) -> void {
    if (Score + Bound[I] <= BestScore)
      return;
    if (I == Values.size()) {
      Best.assign(Current);
      BestScore = Score;
      return;
    }
    const auto &P = Values[I];
    if (!P.Ty) {
      Current.push_back(0);
      Self(Self, I + 1, Score);
      Current.pop_back();
      return;
    }
    ArrayRef<MCPhysReg> Choices;
    if (P.Ty->isIntegerTy(8))
      Choices = Results ? ArrayRef(RetBytes) : ArrayRef(Bytes);
    else if (Results)
      Choices = RetWords;
    else if (P.Ty->isPointerTy())
      Choices = Pointers;
    else
      Choices = Words;
    for (MCPhysReg R : Choices) {
      if (llvm::any_of(Current,
                       [&](MCPhysReg C) { return C && TRI.regsOverlap(R, C); }))
        continue;
      Current.push_back(R);
      Self(Self, I + 1, Score + P.score(R));
      Current.pop_back();
    }
  };
  Search(Search, 0, 0);
  return BestScore >= 0;
}

static bool eligible(const Function &F, const Z80TargetMachine &TM) {
  if (!F.hasLocalLinkage() || F.use_empty() || F.isVarArg() || F.hasOptNone() ||
      F.hasFnAttribute(Attribute::Naked) || F.hasFnAttribute("interrupt") ||
      (F.getCallingConv() != CallingConv::Fast &&
       F.getCallingConv() != CallingConv::Z80_BankState))
    return false;
  auto Supported = [&](const Function &Fn) {
    const auto *ST = TM.getSubtargetImpl(Fn);
    return ST->is16Bit() && !ST->hasEZ80Ops();
  };
  if (!Supported(F) || llvm::any_of(F, [](const BasicBlock &BB) {
        return BB.getTerminatingMustTailCall() != nullptr;
      }))
    return false;
  for (const Use &U : F.uses()) {
    auto *C = dyn_cast<CallInst>(U.getUser());
    if (!C || !C->isCallee(&U) || C->isMustTailCall() ||
        C->hasOperandBundles() || C->getCallingConv() != F.getCallingConv() ||
        C->getFunctionType() != F.getFunctionType() ||
        !Supported(*C->getFunction()))
      return false;
  }
  return true;
}

static bool plan(const Function &F, const Z80RegisterInfo &TRI,
                 Z80FastCallLayout &Layout) {
  // The primary bank has seven byte registers and one index pair. IX is
  // reserved for the frame pointer. Bank arguments have separate assignments.
  unsigned Bytes = 0, Words = 0;
  SmallVector<Preference, 4> Args;
  for (const Argument &A : F.args()) {
    if (!isScalar(A.getType()) || A.hasByValAttr() || A.hasStructRetAttr() ||
        A.hasSwiftErrorAttr())
      return false;
    if (A.hasInRegAttr()) {
      if (!F.hasFnAttribute("z80-bank-layout"))
        return false;
      Args.push_back({nullptr, {}});
      continue;
    }
    if (A.getType()->isIntegerTy(8))
      ++Bytes;
    else
      ++Words;
    if (Bytes > 7 || Words > 4 || Bytes + 2 * Words > 9)
      return false;
    Preference &P = Args.emplace_back(Preference{A.getType(), {}});
    if (A.getType()->isIntegerTy(8) && !reachesAccumulator(A))
      continue;
    scoreUses(P, A);
    // A loop-carried pointer may need an index register throughout the
    // loop even when the caller computes its initial address in HL.
    if (!P.Savings.empty() || (A.getType()->isPointerTy() &&
                               !llvm::any_of(A.users(), [](const User *U) {
                                 return isa<PHINode>(U);
                               })))
      for (const User *U : F.users())
        scoreProducer(P, cast<CallInst>(U)->getArgOperand(A.getArgNo()));
  }
  if (!assign(Args, TRI, Layout.Args, false))
    return false;

  Type *Ty = F.getReturnType();
  if (!isScalar(Ty) || F.getAttributes().hasRetAttr(Attribute::InReg))
    return !Args.empty();
  Preference Result{Ty, {}};
  for (const BasicBlock &BB : F) {
    if (const auto *R = dyn_cast<ReturnInst>(BB.getTerminator())) {
      const Value *V = R->getReturnValue();
      scoreProducer(Result, V);
      if (auto *B = dyn_cast<BinaryOperator>(V))
        if ((B->getOpcode() == Instruction::Add ||
             B->getOpcode() == Instruction::Sub) &&
            (match(B->getOperand(1), m_One()) ||
             match(B->getOperand(1), m_AllOnes())))
          V = B->getOperand(0);
      if (auto *A = dyn_cast<Argument>(V))
        if (!A->hasInRegAttr())
          Result.prefer(Layout.Args[A->getArgNo()], Ty->isIntegerTy(8) ? 4 : 8);
    }
  }

  for (const User *U : F.users())
    scoreUses(Result, *U);

  assign({Result}, TRI, Layout.Results, true);
  if (Layout.Results.front() == (Ty->isIntegerTy(8) ? Z80::A : Z80::HL))
    Layout.Results.clear();
  return !Args.empty() || !Layout.Results.empty();
}

void Z80TargetMachine::planFastCalls(Module &M) {
  FastCalls.clear();
  if (Options.GuaranteedTailCallOpt)
    return;
  for (const Function &F : M) {
    if (!eligible(F, *this))
      continue;
    Z80FastCallLayout Layout;
    if (plan(F, *getSubtargetImpl(F)->getRegisterInfo(), Layout))
      FastCalls.try_emplace(&F, std::move(Layout));
  }
}
