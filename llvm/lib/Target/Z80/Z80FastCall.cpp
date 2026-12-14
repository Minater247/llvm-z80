//===- Z80FastCall.cpp - Choose registers for local calls -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80CallingConv.h"
#include "Z80TargetMachine.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/KnownBits.h"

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

// The initial cursor of a copy loop may reach the transfer through several
// loop headers. Follow only uses that leave the address unchanged.
static void scoreCopyCursor(Preference &P, const PHINode &Phi,
                            SmallPtrSetImpl<const Value *> &Seen) {
  SmallVector<const Value *, 8> Work{&Phi};
  while (!Work.empty()) {
    const Value *V = Work.pop_back_val();
    if (!Seen.insert(V).second)
      continue;
    for (const User *U : V->users()) {
      if (auto *MT = dyn_cast<MemTransferInst>(U)) {
        if (MT->getRawDest() == V)
          P.prefer(Z80::DE, 8);
        if (MT->getRawSource() == V)
          P.prefer(Z80::HL, 8);
      } else if (isa<PHINode, IntToPtrInst>(U))
        Work.push_back(U);
      else if (auto *GEP = dyn_cast<GetElementPtrInst>(U)) {
        if (GEP->getNumIndices() == 1 &&
            GEP->getSourceElementType()->isIntegerTy(8) &&
            isa<ConstantPointerNull>(GEP->getPointerOperand()))
          Work.push_back(U);
      }
    }
  }
}

static void scoreUses(Preference &P, const Value &V) {
  SmallPtrSet<const Value *, 8> Seen;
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
    if (auto *Phi = dyn_cast<PHINode>(I)) {
      scoreCopyCursor(P, *Phi, Seen);
    } else if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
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

std::optional<uint8_t> llvm::getZ80ArgumentPage(const Argument &A) {
  if (!A.getType()->isIntegerTy(16))
    return std::nullopt;
  if (auto Range = A.getRange()) {
    KnownBits Bits = Range->toKnownBits();
    if ((Bits.Zero | Bits.One).countLeadingOnes() >= 8)
      return Bits.One.getZExtValue() >> 8;
  }
  return std::nullopt;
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

  // The callee can reconstruct a known page from its range attribute.
  // Passing the offset in a free accumulator avoids a prefixed IY load.
  if (!llvm::is_contained(Layout.Args, Z80::A)) {
    for (const Argument &A : F.args()) {
      auto &Reg = Layout.Args[A.getArgNo()];
      if (Reg == Z80::IY && getZ80ArgumentPage(A)) {
        Reg = Z80::A;
        break;
      }
    }
  }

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

bool llvm::fitsZ80FastCallResult(Type *Ty) {
  auto *ST = dyn_cast<StructType>(Ty);
  if (!ST)
    return isScalar(Ty);

  // The return order fills A first for bytes and then packs both lanes of
  // HL, DE and BC. A word skips a partially occupied pair.
  unsigned Bytes = 0;
  for (Type *Field : ST->elements()) {
    if (!isScalar(Field))
      return false;
    Bytes += Field->isIntegerTy(8) ? 1 : 2;
  }
  return Bytes && Bytes <= 7;
}

namespace {
struct OutputField {
  int64_t Offset;
  StoreInst *Store;
};

struct OutputCall {
  CallInst *Call;
  SmallVector<Instruction *, 4> Dead;
  SmallVector<std::pair<LoadInst *, unsigned>, 4> Loads;
};
} // namespace

// Check the complete use graph on both sides. The result buffer may only
// communicate fixed fields from this invocation to its own caller.
template <typename Check>
static bool checkBuffer(Value &Base, SmallVectorImpl<Instruction *> &Dead,
                        Check CheckAccess) {
  for (Use &U : Base.uses()) {
    auto *GEP = dyn_cast<GetElementPtrInst>(U.getUser());
    if (!GEP) {
      if (!CheckAccess(U, 0))
        return false;
      continue;
    }
    const auto &DL = GEP->getDataLayout();
    APInt Offset(DL.getIndexTypeSizeInBits(GEP->getType()), 0);
    if (!GEP->accumulateConstantOffset(DL, Offset) || Offset.isNegative())
      return false;
    for (Use &Field : GEP->uses())
      if (!CheckAccess(Field, Offset.getSExtValue()))
        return false;
    Dead.push_back(GEP);
  }
  return true;
}

static bool promoteOutput(Function &F, const Z80TargetMachine &TM) {
  if (F.getCallingConv() != CallingConv::Fast ||
      !F.getReturnType()->isVoidTy() || F.arg_empty() ||
      !F.getArg(0)->getType()->isPointerTy() ||
      F.getArg(0)->getType()->getPointerAddressSpace() ||
      llvm::any_of(drop_begin(F.args()),
                   [](const Argument &A) { return A.hasStructRetAttr(); }) ||
      F.hasFnAttribute(Attribute::AllocSize) ||
      F.getMetadata(LLVMContext::MD_callback) ||
      !F.getArg(0)->hasNoAliasAttr() || F.getArg(0)->hasByValAttr() ||
      !eligible(F, TM))
    return false;
  ReturnInst *Exit = nullptr;
  for (auto &BB : F)
    if (auto *R = dyn_cast<ReturnInst>(BB.getTerminator())) {
      if (Exit)
        return false;
      Exit = R;
    }
  if (!Exit || F.getArg(0)->use_empty())
    return false;

  SmallVector<Instruction *, 4> Dead;
  SmallVector<OutputField, 4> Fields;
  if (!checkBuffer(
          *F.getArg(0), Dead,
          [&](Use &U, int64_t Offset) {
            auto *S = dyn_cast<StoreInst>(U.getUser());
            if (!S || U.getOperandNo() != StoreInst::getPointerOperandIndex() ||
                !S->isSimple() || S->getParent() != Exit->getParent() ||
                !isScalar(S->getValueOperand()->getType()))
              return false;
            Fields.push_back({Offset, S});
            return true;
          }) ||
      Fields.empty() || Fields.size() > 7)
    return false;
  llvm::sort(Fields,
             [](const auto &A, const auto &B) { return A.Offset < B.Offset; });
  SmallVector<Type *, 4> Types;
  int64_t End = 0;
  for (const auto &Field : Fields) {
    if (Field.Offset < End)
      return false;
    Type *Ty = Field.Store->getValueOperand()->getType();
    Types.push_back(Ty);
    End = Field.Offset + F.getDataLayout().getTypeStoreSize(Ty).getFixedValue();
  }

  LLVMContext &Ctx = F.getContext();
  auto *Result = StructType::get(Ctx, Types);
  if (!fitsZ80FastCallResult(Result))
    return false;
  SmallVector<OutputCall, 4> Sites;
  for (User *U : F.users()) {
    auto *C = cast<CallInst>(U);
    auto *Buffer = dyn_cast<AllocaInst>(C->getArgOperand(0));
    if (!Buffer || !Buffer->isStaticAlloca() || C->getFunction() == &F ||
        C->hasFnAttr(Attribute::AllocSize) ||
        C->paramHasAttr(0, Attribute::ByVal))
      return false;
    auto &Site = Sites.emplace_back();
    Site.Call = C;
    if (!checkBuffer(
            *Buffer, Site.Dead,
            [&](Use &U, int64_t Offset) {
              if (&U == &C->getArgOperandUse(0))
                return true;
              if (auto *LI = dyn_cast<LifetimeIntrinsic>(U.getUser())) {
                Site.Dead.push_back(LI);
                return true;
              }
              auto *L = dyn_cast<LoadInst>(U.getUser());
              if (!L || !L->isSimple() || L->getParent() != C->getParent() ||
                  !C->comesBefore(L))
                return false;
              for (auto [I, Field] : enumerate(Fields))
                if (Offset == Field.Offset && L->getType() == Types[I]) {
                  Site.Loads.emplace_back(L, I);
                  return true;
                }
              return false;
            }) ||
        Site.Loads.empty())
      return false;
    Site.Dead.push_back(Buffer);
  }

  auto *FT = FunctionType::get(
      Result, F.getFunctionType()->params().drop_front(), false);
  auto *New = Function::Create(FT, F.getLinkage(), F.getAddressSpace(), "",
                               F.getParent());
  auto Remap = [&](AttributeList Attrs) {
    SmallVector<AttributeSet, 4> Params;
    for (unsigned I = 1; I < F.arg_size(); ++I)
      Params.push_back(Attrs.getParamAttrs(I));
    return AttributeList::get(Ctx, Attrs.getFnAttrs(), {}, Params);
  };
  New->takeName(&F);
  New->copyAttributesFrom(&F);
  New->setAttributes(Remap(F.getAttributes()));
  New->setSubprogram(F.getSubprogram());
  New->splice(New->end(), &F);
  for (Argument &A : New->args()) {
    Argument *Old = F.getArg(A.getArgNo() + 1);
    A.takeName(Old);
    Old->replaceAllUsesWith(&A);
  }
  IRBuilder<> B(Exit);
  Value *V = PoisonValue::get(Result);
  for (auto [I, Field] : enumerate(Fields)) {
    V = B.CreateInsertValue(V, Field.Store->getValueOperand(), I);
    Field.Store->eraseFromParent();
  }
  B.CreateRet(V);
  Exit->eraseFromParent();
  for (auto *I : Dead)
    I->eraseFromParent();
  for (auto &Site : Sites) {
    CallInst *C = Site.Call;
    IRBuilder<> Builder(C);
    SmallVector<Value *, 4> Args(C->arg_begin() + 1, C->arg_end());
    auto *Call = Builder.CreateCall(New, Args);
    Call->setCallingConv(F.getCallingConv());
    Call->setAttributes(Remap(C->getAttributes()));
    if (C->isNoTailCall())
      Call->setTailCallKind(CallInst::TCK_NoTail);
    Call->copyMetadata(*C, {LLVMContext::MD_prof});
    for (auto [L, Index] : Site.Loads) {
      L->replaceAllUsesWith(Builder.CreateExtractValue(Call, Index));
      L->eraseFromParent();
    }
    C->eraseFromParent();
    for (auto *I : Site.Dead)
      I->eraseFromParent();
  }
  F.eraseFromParent();
  return true;
}

bool llvm::promoteZ80FastCallResults(Module &M, const Z80TargetMachine &TM) {
  bool Changed = false;
  for (auto &F : make_early_inc_range(M))
    Changed |= promoteOutput(F, TM);
  return Changed;
}
