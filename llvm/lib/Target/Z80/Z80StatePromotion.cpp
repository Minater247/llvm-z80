//===- Z80StatePromotion.cpp - Promote private state -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "Z80CallingConv.h"
#include "Z80Subtarget.h"
#include "Z80TargetMachine.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/BranchProbabilityInfo.h"
#include "llvm/Analysis/CycleAnalysis.h"
#include "llvm/Analysis/InlineCost.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include <algorithm>
#include <array>

using namespace llvm;
using namespace llvm::PatternMatch;

static cl::opt<bool> EnableStatePromotion(
    "z80-promote-private-state", cl::Hidden, cl::init(true),
    cl::desc("Retain private word state across internal calls"));

static cl::opt<bool> PassConstantAddresses(
    "z80-pass-constant-addresses", cl::Hidden, cl::init(true),
    cl::desc("Pass repeated leaf addresses in alternate registers"));

static cl::opt<bool> CacheBankAddresses(
    "z80-cache-bank-addresses", cl::Hidden, cl::init(true),
    cl::desc("Carry repeated constant byte addresses with private state"));

static cl::opt<unsigned> BankAddressCount(
    "z80-bank-address-count", cl::Hidden, cl::init(2),
    cl::desc("Maximum invariant addresses carried with private state"));

static cl::opt<bool> RegionalBankAddresses(
    "z80-regional-bank-addresses", cl::Hidden, cl::init(true),
    cl::desc("Cache a second byte address within repeated leaf-call regions"));

namespace {
using Functions = SmallSetVector<Function *, 16>;

/// Return the constant 16-bit address of a byte load or store in the default
/// address space, or nullptr when the access has another form.
static ConstantInt *absoluteByteAddress(Instruction &I) {
  Value *P = nullptr;
  if (auto *L = dyn_cast<LoadInst>(&I)) {
    if (L->getType()->isIntegerTy(8))
      P = L->getPointerOperand();
  } else if (auto *S = dyn_cast<StoreInst>(&I)) {
    if (S->getValueOperand()->getType()->isIntegerTy(8))
      P = S->getPointerOperand();
  }
  auto *C = dyn_cast_or_null<ConstantExpr>(P);
  if (!C || C->getOpcode() != Instruction::IntToPtr ||
      C->getType()->getPointerAddressSpace())
    return nullptr;
  auto *Address = dyn_cast<ConstantInt>(C->getOperand(0));
  return Address && Address->getType()->isIntegerTy(16) ? Address : nullptr;
}

// BC and DE admit indirect byte accesses through A. HL also admits memory
// operands for arithmetic, bit tests and immediate stores.
static unsigned indirectHLSaving(const Instruction &I) {
  if (auto *S = dyn_cast<StoreInst>(&I))
    return isa<ConstantInt>(S->getValueOperand()) ? 4 : 0;
  return llvm::any_of(
             I.users(),
             [](const User *U) { return isa<BinaryOperator, ICmpInst>(U); })
             ? 4
             : 0;
}

// Relative block frequencies put repeated accesses and one-time setup costs
// on the same scale. Size estimates count each instruction once.
class BankFrequencies {
  DenseMap<const BasicBlock *, double> Frequencies;

public:
  double relative(BasicBlock &BB) {
    Function &F = *BB.getParent();
    if (F.hasOptSize() || llvm::hasSingleElement(F))
      return 1;
    auto It = Frequencies.find(&BB);
    if (It != Frequencies.end())
      return It->second;
    CycleInfo CI;
    CI.compute(F);
    BranchProbabilityInfo BPI(F, CI);
    BlockFrequencyInfo BFI(F, BPI, CI);
    double Entry = BFI.getEntryFreq().getFrequency();
    for (BasicBlock &B : F)
      Frequencies[&B] = BFI.getBlockFreq(&B).getFrequency() / Entry;
    return Frequencies.lookup(&BB);
  }
};

using BankScores = std::array<double, 3>;
static constexpr MCPhysReg BankPairs[] = {Z80::HL_ALT, Z80::DE_ALT,
                                          Z80::BC_ALT};

static std::string encodeLayout(ArrayRef<MCPhysReg> Regs) {
  std::string Text;
  for (auto R : Regs) {
    if (!Text.empty())
      Text += ',';
    Text += getZ80BankName(R);
  }
  return Text;
}

static unsigned fixedBankOperands(const Function &F, const Z80Subtarget &ST) {
  unsigned Mask = 0;
  for (const Instruction &I : instructions(F)) {
    auto *C = dyn_cast<CallBase>(&I);
    if (!C || !C->isInlineAsm())
      continue;
    auto *Asm = cast<InlineAsm>(C->getCalledOperand());
    const auto *TRI = ST.getRegisterInfo();
    for (const auto &Constraint : Asm->ParseConstraints()) {
      auto Add = [&](StringRef Code) {
        if (!Code.starts_with("{") || Code == "{memory}" || Code == "{cc}")
          return;
        const TargetLowering &TLI = *ST.getTargetLowering();
        auto Reg =
            TLI.getRegForInlineAsmConstraint(TRI, Code, MVT::Other).first;
        if (Reg)
          for (auto [Index, Pair] : llvm::enumerate(BankPairs))
            if (TRI->regsOverlap(Reg, Pair))
              Mask |= 1u << Index;
      };
      for (const auto &Code : Constraint.Codes)
        Add(Code);
      for (const auto &Alt : Constraint.multipleAlternatives)
        for (const auto &Code : Alt.Codes)
          Add(Code);
    }
  }
  return Mask;
}

// At most six assignments exist. BC and DE have equal indirect access costs,
// so retain the incoming preference order when two assignments tie.
static SmallVector<MCPhysReg, 3> chooseLayout(ArrayRef<BankScores> Scores,
                                              std::array<unsigned, 3> Order,
                                              unsigned Unavailable = 0) {
  SmallVector<MCPhysReg, 3> Best;
  double BestScore = -1;
  std::array<unsigned, 3> Permutation = {0, 1, 2};
  do {
    double Score = 0;
    SmallVector<MCPhysReg, 3> Layout;
    for (auto [I, Row] : llvm::enumerate(Scores)) {
      unsigned Pair = Order[Permutation[I]];
      if (Unavailable & (1u << Pair))
        break;
      Score += Row[Pair];
      Layout.push_back(BankPairs[Pair]);
    }
    if (Layout.size() == Scores.size() && Score > BestScore) {
      BestScore = Score;
      Best = std::move(Layout);
    }
  } while (std::next_permutation(Permutation.begin(), Permutation.end()));
  return Best;
}

// A local pair can use the last alternate register across a call. Count call
// sites with a competing word live across them before occupying that pair for
// the entire region. Successor uses extend a value through the block exit.
static unsigned wordPressureAtCalls(BasicBlock &BB, const GlobalVariable &G) {
  if (llvm::none_of(BB, [](const Instruction &I) { return isa<CallBase>(I); }))
    return 0;
  auto IsWord = [&](const Value *V) {
    if (isa<Constant>(V) ||
        (!V->getType()->isPointerTy() && !V->getType()->isIntegerTy(16)))
      return false;
    auto *L = dyn_cast<LoadInst>(V);
    return !L || L->getPointerOperand() != &G;
  };
  SmallPtrSet<const Value *, 16> Live;
  for (Instruction &I : BB)
    if (IsWord(&I) && I.isUsedOutsideOfBlock(&BB))
      Live.insert(&I);
  unsigned Calls = 0;
  for (Instruction &I : llvm::reverse(BB)) {
    Live.erase(&I);
    if (isa<CallBase>(I) && !Live.empty())
      ++Calls;
    if (!isa<PHINode>(I))
      for (const Value *V : I.operand_values())
        if (IsWord(V))
          Live.insert(V);
  }
  return Calls;
}

/// Recognize updates whose arithmetic can execute on an alternate pair.
/// Word increments and byte-wrapping increments retain bank residency,
/// including a constant replacement page. Other masks require primary bytes.
bool isBankUpdate(Value *V, GlobalVariable &G) {
  auto FromState = [&](Value *V) {
    auto *L = dyn_cast<LoadInst>(V);
    return L && L->getPointerOperand() == &G;
  };
  if (isa<ConstantInt>(V) || FromState(V))
    return true;
  Value *Base = nullptr;
  ConstantInt *Step = nullptr;
  if (match(V, m_Add(m_Value(Base), m_ConstantInt(Step))) && FromState(Base))
    return Step->isOne() || Step->isMinusOne();
  Value *High = nullptr, *Low = nullptr;
  ConstantInt *Page = nullptr;
  if (match(V, m_c_Or(m_ConstantInt(Page),
                       m_And(m_Value(Low), m_SpecificInt(0xff)))) &&
      (Page->getZExtValue() & 0xff) == 0 &&
      match(Low, m_Add(m_Value(Base), m_ConstantInt(Step))) && FromState(Base))
    return Step->isOne() || Step->isMinusOne();
  if (!match(V, m_c_Or(m_And(m_Value(High), m_SpecificInt(0xff00)),
                       m_And(m_Value(Low), m_SpecificInt(0xff)))) ||
      !FromState(High) ||
      !match(Low, m_Add(m_Specific(High), m_ConstantInt(Step))))
    return false;
  return Step->isOne() || Step->isMinusOne();
}

// Bound duplication of a small leaf whose bank arguments can stay live
// throughout its caller. Keep explicit inlining restrictions on both sides.
static bool inlineRegionCalls(Function &Leaf, ArrayRef<CallInst *> Calls) {
  if (Calls.size() < 3 || Calls.size() > 8 ||
      Leaf.hasFnAttribute(Attribute::NoInline) ||
      llvm::any_of(Calls, [](CallInst *C) {
        return C->hasFnAttr(Attribute::NoInline) ||
               C->getFunction()->hasOptNone();
      }))
    return false;
  bool Changed = false;
  for (CallInst *C : Calls) {
    InlineFunctionInfo IFI;
    Changed |= InlineFunction(*C, IFI).isSuccess();
  }
  return Changed;
}

// Inlining a polling loop makes the caller's loop non-innermost. Wait for
// strength reduction to choose its counter and for private memory caching
// to price the live ranges across calls before exposing the nested loop.
class Z80InlineBankUpdates : public ModulePass {
public:
  static char ID;
  Z80InlineBankUpdates() : ModulePass(ID) {}
  StringRef getPassName() const override { return "Z80 bank update inlining"; }
  bool runOnModule(Module &M) override;
};

char Z80InlineBankUpdates::ID;

bool Z80InlineBankUpdates::runOnModule(Module &M) {
  bool Changed = false;
  DenseMap<Function *, unsigned> Costs;
  auto LeafCost = [&](Function &Leaf) -> unsigned {
    auto [It, Inserted] = Costs.try_emplace(&Leaf, 0);
    if (Inserted && Leaf.hasLocalLinkage() &&
        Leaf.hasFnAttribute("z80-state-bank") &&
        Leaf.getInstructionCount() <= 32 && isInlineViable(Leaf).isSuccess() &&
        llvm::none_of(instructions(Leaf), [](Instruction &I) {
          return isa<CallBase, AllocaInst>(I);
        }))
      It->second = Leaf.getInstructionCount();
    return It->second;
  };
  for (Function &F : M) {
    if (F.getCallingConv() != CallingConv::Z80_BankState || F.hasOptNone() ||
        F.hasFnAttribute(Attribute::Cold) ||
        !F.hasFnAttribute("z80-state-bank") || F.size() < 2)
      continue;
    SmallVector<CallInst *, 4> Candidates;
    for (BasicBlock &BB : F) {
      CallInst *C = nullptr;
      for (Instruction &I : BB)
        if (isa<CallBase>(I)) {
          if (isa<IntrinsicInst>(I) && !I.mayReadOrWriteMemory() &&
              !I.mayHaveSideEffects())
            continue;
          if (C) {
            C = nullptr;
            break;
          }
          C = dyn_cast<CallInst>(&I);
        }
      if (!C || C->getCallingConv() != CallingConv::Z80_BankState ||
          C->isMustTailCall() || C->hasOperandBundles() ||
          C->hasFnAttr(Attribute::NoInline) || C->hasFnAttr(Attribute::Cold) ||
          !C->getCalledFunction())
        continue;
      Function *Leaf = C->getCalledFunction();
      if (!LeafCost(*Leaf) || getZ80BankLayout(*Leaf) != getZ80BankLayout(F) ||
          F.getFnAttribute("target-features") !=
              Leaf->getFnAttribute("target-features") ||
          (Leaf->hasFnAttribute(Attribute::NullPointerIsValid) &&
           !F.hasFnAttribute(Attribute::NullPointerIsValid)))
        continue;
      Candidates.push_back(C);
    }
    if (Candidates.empty())
      continue;
    CycleInfo CI;
    CI.compute(F);
    BranchProbabilityInfo BPI(F, CI);
    BlockFrequencyInfo BFI(F, BPI, CI);
    SmallVector<CallInst *, 4> Selected;
    for (CallInst *C : Candidates) {
      auto *BB = C->getParent();
      auto Cycle = CI.getCycle(BB);
      if (!Cycle || !CI.isReducible(Cycle))
        continue;
      auto *Header = CI.getHeader(Cycle);
      auto InHeader = [&](Value *V) {
        auto *Phi = dyn_cast<PHINode>(V);
        return Phi && Phi->getParent() == Header;
      };
      // Promotion appends the state argument before the bank addresses.
      auto &Leaf = *C->getCalledFunction();
      auto State =
          llvm::find_if(Leaf.args(), [](auto &A) { return A.hasInRegAttr(); });
      // A loop with a separate entry test consumes its state in the first
      // body block. The update still runs once per iteration.
      bool Guarded = BB->getSinglePredecessor() == Header &&
                     isa<CondBrInst>(Header->getTerminator()) &&
                     llvm::any_of(successors(Header),
                                  [&](BasicBlock *Succ) {
                                    return !CI.contains(Cycle, Succ);
                                  }) &&
                     isa<ICmpInst>(Header->getFirstNonPHIIt()) &&
                     std::next(Header->getFirstNonPHIIt()) ==
                         Header->getTerminator()->getIterator();
      bool StartsIteration = (BB == Header || Guarded) &&
                             State != Leaf.arg_end() &&
                             InHeader(C->getArgOperand(State->getArgNo()));
      auto FeedsLoop = [&](Value *V) {
        if (InHeader(V))
          return true;
        auto *Phi = dyn_cast<PHINode>(V);
        if (!Phi)
          return false;
        auto Child = CI.getCycle(Phi->getParent());
        return Child && CI.getParentCycle(Child) == Cycle &&
               CI.isReducible(Child) && CI.getHeader(Child) == Phi->getParent();
      };
      if (!StartsIteration && !llvm::any_of(C->users(), FeedsLoop))
        continue;
      // An update on a conditional path to a loop header needs stronger
      // frequency evidence to justify the extra code.
      double Trips = BFI.getBlockFreq(BB).getFrequency() /
                     double(BFI.getEntryFreq().getFrequency());
      unsigned Cost = Costs.lookup(C->getCalledFunction());
      if (Trips >= 2 &&
          (!F.hasOptSize() || Trips >= Cost * (StartsIteration ? 0.25 : 2.0)))
        Selected.push_back(C);
    }
    llvm::stable_sort(Selected, [&](auto *A, auto *B) {
      return BFI.getBlockFreq(A->getParent()) >
             BFI.getBlockFreq(B->getParent());
    });
    unsigned Budget = F.hasOptSize() ? 64 : 128;
    for (CallInst *C : Selected) {
      // The expanded body replaces the call.
      unsigned Growth = Costs.lookup(C->getCalledFunction()) - 1;
      if (Growth > Budget)
        continue;
      InlineFunctionInfo IFI;
      if (InlineFunction(*C, IFI).isSuccess()) {
        Budget -= Growth;
        Changed = true;
      }
    }
  }
  return Changed;
}

/// Share two constant addresses across repeated calls to a small leaf.
/// A caller that receives only one address saves the extra pair locally.
static bool specializeAddressRegions(Module &M, const Functions &Bodies) {
  if (!RegionalBankAddresses)
    return false;
  struct Region {
    Function *Caller;
    Function *Leaf;
    ConstantInt *Address;
  };
  SmallVector<Region, 8> Regions;
  bool Changed = false;
  for (Function *Body : Bodies) {
    Function &F = *Body;
    if (F.getCallingConv() != CallingConv::Z80_BankState ||
        !F.hasLocalLinkage() || F.getInstructionCount() > 256)
      continue;
    auto Text = F.getFnAttribute("z80-bank-addresses").getValueAsString();
    if (Text.empty())
      continue;
    Function *Leaf = nullptr;
    SmallVector<CallInst *, 8> Calls;
    bool Valid = true;
    for (Instruction &I : instructions(F))
      if (auto *C = dyn_cast<CallBase>(&I)) {
        auto *Target = C->getCalledFunction();
        if (Target && Target->isIntrinsic() && C->doesNotAccessMemory())
          continue;
        if (!isa<CallInst>(C) || C->isMustTailCall() ||
            C->hasOperandBundles() || !Target || Target->isDeclaration() ||
            Target == &F || (Leaf && Leaf != Target)) {
          Valid = false;
          break;
        }
        Leaf = Target;
        Calls.push_back(cast<CallInst>(C));
      }
    bool Shared = Text.contains(',');
    if (!Valid || Calls.size() < 3 || !Leaf ||
        Leaf->arg_size() != (Shared ? 3 : 2) || !Leaf->hasLocalLinkage() ||
        Leaf->getInstructionCount() > 32 ||
        Leaf->getCallingConv() != CallingConv::Z80_BankState ||
        Leaf->getFnAttribute("z80-bank-addresses").getValueAsString() != Text ||
        llvm::any_of(instructions(Leaf),
                     [](Instruction &I) { return isa<CallBase>(I); }))
      continue;
    SmallVector<ReturnInst *, 4> Returns;
    for (auto &BB : F)
      if (auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator()))
        Returns.push_back(Ret);
    if (Returns.empty())
      continue;
    DominatorTree DT(F);
    unsigned MandatoryCalls = 0;
    for (CallInst *C : Calls)
      if (llvm::all_of(Returns,
                       [&](const auto *Ret) { return DT.dominates(C, Ret); }))
        ++MandatoryCalls;
    if (Shared) {
      if (MandatoryCalls >= 3)
        Changed |= inlineRegionCalls(*Leaf, Calls);
      continue;
    }
    uint64_t Existing = 0;
    if (Text.getAsInteger(10, Existing))
      continue;
    MapVector<ConstantInt *, unsigned> Counts;
    for (Instruction &I : instructions(Leaf))
      if (auto *A = absoluteByteAddress(I))
        if (A->getZExtValue() != Existing)
          ++Counts[A];
    ConstantInt *Address = nullptr;
    unsigned Best = 1;
    for (auto [A, Uses] : Counts)
      if (Uses > Best) {
        Address = A;
        Best = Uses;
      }
    // Each indirect byte access saves six T states. Establishing the pair takes
    // 18, and preserving it across this region takes another 37. Charge
    // those once per caller invocation before specializing its leaf calls.
    // Calls in mutually exclusive handlers cannot repay a shared setup.
    if (Address && MandatoryCalls * Best * 6 > 55)
      Regions.push_back({&F, Leaf, Address});
  }
  DenseMap<Function *, Function *> Versions;
  for (auto [Caller, Leaf, Address] : Regions) {
    auto Layout = getZ80BankLayout(*Leaf);
    for (MCPhysReg R : BankPairs)
      if (!llvm::is_contained(Layout, R)) {
        Layout.push_back(R);
        break;
      }
    Caller->addFnAttr("z80-save-region-bank", getZ80BankName(Layout.back()));
    Function *Version = Versions.lookup(Leaf);
    if (!Version) {
      auto *Ty = Address->getType();
      SmallVector<Type *> Params(Leaf->getFunctionType()->params());
      Params.push_back(Ty);
      Version = Function::Create(
          FunctionType::get(Leaf->getReturnType(), Params, false),
          Leaf->getLinkage(), Leaf->getAddressSpace(),
          Leaf->getName() + ".address", &M);
      Version->copyAttributesFrom(Leaf);
      ValueToValueMapTy Map;
      auto Dest = Version->arg_begin();
      for (Argument &A : Leaf->args()) {
        Dest->setName(A.getName());
        Map[&A] = &*Dest++;
      }
      Dest->setName("region.address");
      SmallVector<ReturnInst *, 4> Returns;
      CloneFunctionInto(Version, Leaf, Map,
                        CloneFunctionChangeType::LocalChangesOnly, Returns);
      Version->addParamAttr(2, Attribute::InReg);
      Version->addFnAttr("z80-bank-layout", encodeLayout(Layout));
      Version->addFnAttr(
          "z80-bank-addresses",
          Leaf->getFnAttribute("z80-bank-addresses").getValueAsString().str() +
              "," + std::to_string(Address->getZExtValue()));
      IRBuilder<> Entry(&*Version->getEntryBlock().getFirstInsertionPt());
      Value *Pointer = Entry.CreateIntToPtr(
          &*Dest, PointerType::getUnqual(M.getContext()), "region.pointer");
      for (Instruction &I : instructions(Version))
        if (absoluteByteAddress(I) == Address)
          I.setOperand(isa<LoadInst>(I) ? 0 : 1, Pointer);
      Versions[Leaf] = Version;
    }
    for (Instruction &I : make_early_inc_range(instructions(Caller)))
      if (auto *C = dyn_cast<CallInst>(&I)) {
        if (C->getCalledFunction() != Leaf)
          continue;
        SmallVector<Value *> Args(C->args());
        Args.push_back(Address);
        IRBuilder<> B(C);
        auto *N = B.CreateCall(Version, Args);
        N->setCallingConv(Version->getCallingConv());
        N->setAttributes(C->getAttributes());
        N->addParamAttr(2, Attribute::InReg);
        N->setTailCallKind(C->getTailCallKind());
        N->setDebugLoc(C->getDebugLoc());
        C->replaceAllUsesWith(N);
        C->eraseFromParent();
      }
  }
  for (auto [Leaf, Version] : Versions) {
    SmallVector<CallInst *, 8> Calls;
    Function *Caller = nullptr;
    bool Local = true;
    for (User *U : Version->users()) {
      auto *C = dyn_cast<CallInst>(U);
      if (!C || C->getCalledFunction() != Version ||
          (Caller && C->getFunction() != Caller)) {
        Local = false;
        break;
      }
      Caller = C->getFunction();
      Calls.push_back(C);
    }
    if (Local)
      inlineRegionCalls(*Version, Calls);
    if (Version->use_empty())
      Version->eraseFromParent();
  }
  return Changed || !Regions.empty();
}

/// Pass repeated constant addresses to local leaves in alternate registers.
/// Callers supply the addresses explicitly, allowing register allocation to
/// retain them across calls when profitable.
static bool specializeAddressArguments(Module &M, const Z80TargetMachine &TM) {
  auto Eligible = [&](const Function &F) {
    const auto &ST = *TM.getSubtargetImpl(F);
    return ST.useAlternateRegs() && ST.is16Bit() && !ST.hasEZ80Ops() &&
           !F.hasOptNone() && !F.hasFnAttribute(Attribute::Naked);
  };
  // Expose a small forwarding wrapper's own address uses alongside its
  // leaf's accesses. The next specialization round can then carry both
  // through the wrapper instead of rematerializing them on every call.
  SmallVector<CallInst *, 8> Wrappers;
  for (Function &F : M) {
    if (!F.hasLocalLinkage() || F.getCallingConv() != CallingConv::Fast ||
        !Eligible(F) || F.hasFnAttribute("interrupt") || F.hasOptNone() ||
        F.getInstructionCount() > 12 ||
        F.hasFnAttribute("z80-address-arguments"))
      continue;
    CallInst *Only = nullptr;
    bool Valid = true;
    for (Instruction &I : instructions(F))
      if (auto *C = dyn_cast<CallBase>(&I)) {
        if (Only || !isa<CallInst>(C) || C->isMustTailCall() ||
            C->hasOperandBundles() || C->hasFnAttr(Attribute::NoInline)) {
          Valid = false;
          break;
        }
        Only = cast<CallInst>(C);
      }
    Function *Callee = Only ? Only->getCalledFunction() : nullptr;
    if (Valid && Callee && Callee->hasFnAttribute("z80-address-arguments") &&
        !Callee->hasFnAttribute(Attribute::NoInline) &&
        Callee->getInstructionCount() <= 32)
      Wrappers.push_back(Only);
  }
  bool Inlined = false;
  for (auto *Call : Wrappers) {
    InlineFunctionInfo IFI;
    Inlined |= InlineFunction(*Call, IFI).isSuccess();
  }
  BankFrequencies Frequencies;
  using AddressCounts = SmallVector<std::pair<ConstantInt *, double>, 4>;
  MapVector<Function *, AddressCounts> Leaves;
  for (Function &F : M) {
    if (!F.hasLocalLinkage() || F.isDeclaration() || F.isVarArg() ||
        F.getCallingConv() != CallingConv::Fast || !Eligible(F) ||
        F.hasFnAttribute("interrupt") || F.hasFnAttribute("z80-state-bank") ||
        F.hasFnAttribute("z80-preserve-state-bank") ||
        F.hasFnAttribute("z80-address-arguments") || F.hasPersonalityFn() ||
        F.getInstructionCount() > 64 || F.getNumUses() < 3 ||
        F.getAttributes().hasRetAttr(Attribute::InReg) ||
        llvm::any_of(F.args(), [](Argument &A) { return A.hasInRegAttr(); }))
      continue;
    MapVector<ConstantInt *, double> Counts;
    bool Leaf = true;
    for (Instruction &I : instructions(F)) {
      if (auto *C = dyn_cast<CallBase>(&I)) {
        if (!C->isInlineAsm()) {
          Leaf = false;
          break;
        }
      } else if (auto *A = absoluteByteAddress(I)) {
        Counts[A] += Frequencies.relative(*I.getParent());
      }
    }
    if (Leaf && !Counts.empty() && llvm::all_of(F.users(), [&](User *U) {
          auto *C = dyn_cast<CallInst>(U);
          return C && C->getCalledFunction() == &F && !C->isMustTailCall() &&
                 !C->hasOperandBundles() && Eligible(*C->getFunction());
        })) {
      auto &Ranked = Leaves[&F];
      Ranked.assign(Counts.begin(), Counts.end());
      llvm::stable_sort(Ranked, [](const auto &L, const auto &R) {
        return L.second > R.second;
      });
    }
  }
  bool Changed = Inlined;
  struct LeafPlan {
    SmallVector<ConstantInt *, 3> Addresses;
    SmallVector<BankScores, 3> Scores;
    SmallVector<MCPhysReg, 3> Layout;
    unsigned Unavailable = 0;
  };
  MapVector<Function *, LeafPlan> Plans;
  DenseMap<Function *, SmallPtrSet<ConstantInt *, 4>> Available;
  for (auto &[F, Counts] : Leaves) {
    auto &Plan = Plans[F];
    Plan.Unavailable = fixedBankOperands(*F, *TM.getSubtargetImpl(*F));
    unsigned Capacity = 3u - llvm::popcount(Plan.Unavailable);
    for (auto [A, Count] : Counts) {
      if (Count < 2 || Plan.Addresses.size() == Capacity)
        break;
      Plan.Addresses.push_back(A);
      for (User *U : F->users())
        Available[cast<CallInst>(U)->getFunction()].insert(A);
    }
  }
  for (auto &[F, Plan] : Plans) {
    for (auto &Entry : Leaves[F]) {
      if (Plan.Addresses.size() == 3u - llvm::popcount(Plan.Unavailable))
        break;
      ConstantInt *A = Entry.first;
      if (Entry.second < 2 &&
          llvm::all_of(
              F->users(),
              [&](User *U) {
                return Available[cast<CallInst>(U)->getFunction()].contains(A);
              }))
        Plan.Addresses.push_back(A);
    }
    Plan.Scores.resize(Plan.Addresses.size(), BankScores{});
    for (Instruction &I : instructions(F)) {
      auto It = llvm::find(Plan.Addresses, absoluteByteAddress(I));
      if (It != Plan.Addresses.end())
        Plan.Scores[It - Plan.Addresses.begin()][0] +=
            Frequencies.relative(*I.getParent()) * indirectHLSaving(I);
    }
    Plan.Layout = chooseLayout(Plan.Scores, {0, 1, 2}, Plan.Unavailable);
  }
  // Adjacent calls can reuse the same preserved address without another
  // immediate load and bank exchange.
  DenseMap<Function *, MapVector<Function *, double>> Neighbors;
  for (const auto &Entry : Available)
    for (BasicBlock &BB : *Entry.first) {
      Function *Prev = nullptr;
      for (Instruction &I : BB)
        if (auto *C = dyn_cast<CallBase>(&I)) {
          Function *Next = C->getCalledFunction();
          if (Next && Plans.contains(Next)) {
            if (Prev && Prev != Next) {
              double Weight = Frequencies.relative(BB);
              Neighbors[Prev][Next] += Weight;
              Neighbors[Next][Prev] += Weight;
            }
            Prev = Next;
          } else {
            Prev = nullptr;
          }
        }
    }
  for (unsigned Round = 0; Round != 3; ++Round) {
    bool Moved = false;
    for (auto &[F, Plan] : Plans) {
      auto It = Neighbors.find(F);
      if (It == Neighbors.end())
        continue;
      auto Scores = Plan.Scores;
      for (auto &Row : Scores)
        for (auto &Value : Row)
          Value = F->hasOptSize() ? Value / 4 : Value * F->getNumUses();
      for (auto [Other, Weight] : It->second) {
        const auto &N = Plans[Other];
        for (auto [A, R] : llvm::zip(N.Addresses, N.Layout)) {
          auto J = llvm::find(Plan.Addresses, A);
          if (J != Plan.Addresses.end())
            Scores[J - Plan.Addresses.begin()]
                  [llvm::find(BankPairs, R) - BankPairs] +=
                (F->hasOptSize() ? 5 : 18) * Weight;
        }
      }
      auto Layout = chooseLayout(Scores, {0, 1, 2}, Plan.Unavailable);
      Moved |= Layout != Plan.Layout;
      Plan.Layout = std::move(Layout);
    }
    if (!Moved)
      break;
  }
  for (auto &[F, Plan] : Plans) {
    auto &Addresses = Plan.Addresses;
    if (Addresses.empty())
      continue;
    SmallVector<Type *> Params(F->getFunctionType()->params());
    Params.append(Addresses.size(), Type::getInt16Ty(M.getContext()));
    Function *N = Function::Create(
        FunctionType::get(F->getReturnType(), Params, false), F->getLinkage(),
        F->getAddressSpace(), F->getName() + ".addresses", &M);
    N->copyAttributesFrom(F);
    ValueToValueMapTy Map;
    auto Dest = N->arg_begin();
    for (Argument &A : F->args()) {
      Dest->setName(A.getName());
      Map[&A] = &*Dest++;
    }
    SmallVector<ReturnInst *, 4> Returns;
    CloneFunctionInto(N, F, Map, CloneFunctionChangeType::LocalChangesOnly,
                      Returns);
    IRBuilder<> Entry(&*N->getEntryBlock().getFirstInsertionPt());
    SmallVector<Value *, 2> Pointers;
    std::string Text;
    for (unsigned I = 0; I != Addresses.size(); ++I) {
      Argument *A = N->getArg(F->arg_size() + I);
      A->setName("constant.address");
      N->addParamAttr(A->getArgNo(), Attribute::InReg);
      Pointers.push_back(
          Entry.CreateIntToPtr(A, PointerType::getUnqual(M.getContext())));
      if (!Text.empty())
        Text += ',';
      Text += std::to_string(Addresses[I]->getZExtValue());
    }
    N->addFnAttr("z80-bank-layout", encodeLayout(Plan.Layout));
    N->addFnAttr("z80-address-arguments", Text);
    for (Instruction &I : instructions(N))
      if (auto *A = absoluteByteAddress(I)) {
        auto Found = llvm::find(Addresses, A);
        if (Found != Addresses.end())
          I.setOperand(isa<LoadInst>(I) ? 0 : 1,
                       Pointers[Found - Addresses.begin()]);
      }
    while (!F->use_empty()) {
      auto *C = cast<CallInst>(*F->user_begin());
      SmallVector<Value *> Args(C->args());
      Args.append(Addresses.begin(), Addresses.end());
      IRBuilder<> B(C);
      auto *Call = B.CreateCall(N, Args);
      Call->setCallingConv(N->getCallingConv());
      Call->setAttributes(C->getAttributes());
      for (unsigned I = F->arg_size(); I != Args.size(); ++I)
        Call->addParamAttr(I, Attribute::InReg);
      Call->setTailCallKind(C->getTailCallKind());
      Call->setDebugLoc(C->getDebugLoc());
      C->replaceAllUsesWith(Call);
      C->eraseFromParent();
    }
    N->takeName(F);
    F->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

struct StateCallGraph {
  DenseMap<Function *, SmallVector<Function *, 8>> Calls, Callers;
  Functions Barriers, Unsupported, Claimed;
  BankFrequencies Frequencies;
};

/// Specialize internal call chains to carry private state and constant
/// addresses in alternate registers.
class Z80StatePromotion : public ModulePass {
  const Z80TargetMachine &TM;

  bool eligible(const Function &F) const {
    const auto &ST = *TM.getSubtargetImpl(F);
    return ST.useAlternateRegs() && ST.is16Bit() && !ST.hasEZ80Ops() &&
           !F.isDeclaration() && !F.isVarArg() && !F.hasOptNone() &&
           !F.hasFnAttribute(Attribute::Naked) && !F.hasPersonalityFn() &&
           (F.getCallingConv() == CallingConv::C ||
            F.getCallingConv() == CallingConv::Fast);
  }

  bool canSpecialize(const Function &F) const {
    return eligible(F) && F.hasLocalLinkage() &&
           F.getCallingConv() == CallingConv::Fast &&
           !F.hasFnAttribute("interrupt");
  }

public:
  static char ID;
  explicit Z80StatePromotion(const Z80TargetMachine &TM)
      : ModulePass(ID), TM(TM) {}
  StringRef getPassName() const override {
    return "Z80 Private State Promotion";
  }
  bool runOnModule(Module &M) override;
  bool promoteState(Module &M);
  bool promoteWord(GlobalVariable &G, const Functions &Touched,
                   StateCallGraph &Graph);
};
} // namespace

char Z80StatePromotion::ID;

/// Promote private state and repeated leaf addresses across local calls.
/// Synchronize mutable state at memory barriers. Constant address arguments
/// follow ordinary call liveness.
bool Z80StatePromotion::runOnModule(Module &M) {
  bool Changed = promoteState(M);
  if (PassConstantAddresses) {
    // The second bounded round includes wrappers exposed by the first.
    Changed |= specializeAddressArguments(M, TM);
    Changed |= specializeAddressArguments(M, TM);
  }
  return Changed;
}

// A promoted global has only direct load and store users. Its address
// cannot reach a memory intrinsic through either pointer argument.
static bool requiresStateSync(const CallBase &CB) {
  if (auto *Mem = dyn_cast<MemIntrinsic>(&CB))
    return Mem->isVolatile();
  return !CB.getCalledFunction() || !CB.doesNotAccessMemory() ||
         !CB.hasFnAttr(Attribute::NoCallback) || !CB.doesNotThrow();
}

// A promoted call returns its state in an alternate pair. The other
// components must fit in the primary return registers independently.
static bool canReturnWithState(const Function &F) {
  Type *T = F.getReturnType();
  if (T->isVoidTy())
    return true;
  if (F.getAttributes().hasRetAttr(Attribute::InReg) ||
      llvm::any_of(F.args(),
                   [](const Argument &A) { return A.hasReturnedAttr(); }))
    return false;
  auto Scalar = [](Type *Ty) {
    return Ty->isIntegerTy(8) || Ty->isIntegerTy(16) ||
           (Ty->isPointerTy() && !Ty->getPointerAddressSpace());
  };
  if (auto *ST = dyn_cast<StructType>(T))
    return ST->getNumElements() && ST->getNumElements() <= 3 &&
           llvm::all_of(ST->elements(), Scalar);
  return Scalar(T);
}

/// Carry a private word and frequent constant addresses through internal calls.
/// Calls that may observe memory synchronize the word with its original global.
/// Escaping addresses, atomic accesses and unsupported call sites retain
/// memory.
bool Z80StatePromotion::promoteState(Module &M) {
  if (!EnableStatePromotion ||
      llvm::none_of(M, [&](Function &F) { return eligible(F); }))
    return false;

  StateCallGraph Graph;
  auto &Calls = Graph.Calls;
  auto &Callers = Graph.Callers;
  auto &Barriers = Graph.Barriers;
  auto &Unsupported = Graph.Unsupported;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    for (Instruction &I : instructions(F)) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      if (!isa<CallInst>(CB) || CB->hasOperandBundles() || CB->isMustTailCall())
        Unsupported.insert(&F);
      Function *Callee = CB->getCalledFunction();
      if (Callee && !Callee->isDeclaration()) {
        Calls[&F].push_back(Callee);
        Callers[Callee].push_back(&F);
      } else if (requiresStateSync(*CB))
        Barriers.insert(&F);
    }
  }
  auto Propagate = [&](Functions &Set) {
    for (unsigned I = 0; I < Set.size(); ++I)
      for (Function *F : Callers[Set[I]])
        Set.insert(F);
  };
  Propagate(Barriers);

  struct Candidate {
    GlobalVariable *Word;
    Functions Touched;
    double AccessBenefit;
  };
  SmallVector<Candidate> Words;
  for (GlobalVariable &G : M.globals()) {
    if (!G.hasLocalLinkage() || G.isConstant() || G.isThreadLocal() ||
        G.getAddressSpace() || !G.getValueType()->isIntegerTy(16))
      continue;
    Functions Touched;
    unsigned Loads = 0, Stores = 0;
    double AccessBenefit = 0;
    bool Valid = true;
    for (User *U : G.users()) {
      auto *I = dyn_cast<Instruction>(U);
      auto *L = dyn_cast<LoadInst>(U);
      auto *S = dyn_cast<StoreInst>(U);
      if (!I || (!L && !S) ||
          (L && (!L->isSimple() || L->getType() != G.getValueType())) ||
          (S && (!S->isSimple() || S->getPointerOperand() != &G ||
                 S->getValueOperand()->getType() != G.getValueType()))) {
        Valid = false;
        break;
      }
      Touched.insert(I->getFunction());
      // The state convention supports updates that can execute in the
      // alternate bank. An unsupported byte update would require primary-bank
      // transfers throughout the call chain.
      if (S && eligible(*I->getFunction()) &&
          I->getFunction()->hasLocalLinkage() &&
          !I->getFunction()->hasFnAttribute("interrupt") &&
          !isBankUpdate(S->getValueOperand(), G)) {
        Valid = false;
        break;
      }
      Function &F = *I->getFunction();
      if (canSpecialize(F) && canReturnWithState(F))
        AccessBenefit += Graph.Frequencies.relative(*I->getParent()) *
                         (F.hasOptSize() ? 1 : F.getNumUses());
      Loads += L != nullptr;
      Stores += S != nullptr;
    }
    if (!Valid || !Loads || !Stores)
      continue;
    Propagate(Touched);
    unsigned Score = 0;
    for (Function *F : Touched)
      if (canSpecialize(*F) && canReturnWithState(*F))
        Score += F->getNumUses();
    // Amortize the entry/exit transfers over a repeatedly called helper chain.
    if (Score >= 4)
      Words.push_back({&G, std::move(Touched), AccessBenefit});
  }
  llvm::stable_sort(Words, [](const Candidate &A, const Candidate &B) {
    return A.AccessBenefit > B.AccessBenefit;
  });
  bool Changed = false;
  for (const Candidate &Word : Words)
    if (llvm::none_of(Word.Touched,
                      [&](Function *F) { return Graph.Claimed.contains(F); }))
      Changed |= promoteWord(*Word.Word, Word.Touched, Graph);
  return Changed;
}

bool Z80StatePromotion::promoteWord(GlobalVariable &G,
                                    const Functions &SelectedTouched,
                                    StateCallGraph &Graph) {
  Module &M = *G.getParent();
  auto &Calls = Graph.Calls;
  auto &Unsupported = Graph.Unsupported;
  auto &Barriers = Graph.Barriers;
  Type *Ty = G.getValueType();
  Functions Candidates, Roots;
  for (Function *F : SelectedTouched) {
    bool Safe = eligible(*F) && !Unsupported.contains(F) &&
                (F->getReturnType()->isVoidTy() ||
                 (canSpecialize(*F) && canReturnWithState(*F)));
    // Root callers keep their ordinary interface and synchronize memory around
    // opaque calls, including inline assembly barriers. Specialized internal
    // callees use the bank-state interface. Interrupt entries remain roots
    // even with local linkage because their hardware entry signature is fixed
    // and their register saves protect foreground state.
    if (canSpecialize(*F))
      for (Instruction &I : instructions(F))
        if (auto *CB = dyn_cast<CallBase>(&I))
          Safe &= !CB->isInlineAsm();
    if (!Safe)
      continue;
    if (canSpecialize(*F)) {
      Safe = llvm::all_of(F->users(), [&](User *U) {
        auto *C = dyn_cast<CallInst>(U);
        return C && C->getCalledFunction() == F && !C->isMustTailCall() &&
               C->getFunctionType() == F->getFunctionType() &&
               !C->getReturnedArgOperand() && !C->hasOperandBundles() &&
               eligible(*C->getFunction());
      });
      if (Safe && llvm::none_of(F->args(), [](Argument &A) {
            return A.hasInRegAttr() || A.hasAttribute(Attribute::StructRet);
          }))
        Candidates.insert(F);
    } else
      Roots.insert(F);
  }
  bool Changed;
  do {
    Changed = false;
    for (Function *F :
         SmallVector<Function *>(Candidates.begin(), Candidates.end()))
      if (llvm::any_of(Calls[F], [&](Function *C) {
            return SelectedTouched.contains(C) && !Candidates.contains(C);
          })) {
        Candidates.remove(F);
        Changed = true;
      }
  } while (Changed);
  if (Candidates.empty())
    return false;
  for (Function *F : SmallVector<Function *>(Roots.begin(), Roots.end()))
    if (llvm::any_of(Calls[F], [&](Function *C) {
          return SelectedTouched.contains(C) && !Candidates.contains(C);
        }))
      Roots.remove(F);
  Functions Cached = Candidates;
  Cached.insert(Roots.begin(), Roots.end());
  Functions Protected = Cached;
  for (unsigned I = 0; I < Protected.size(); ++I)
    for (Function *C : Calls[Protected[I]]) {
      // A foreign subtarget or escaping helper cannot promise the state bank.
      if (Graph.Claimed.contains(C) || !eligible(*C) || !C->hasLocalLinkage())
        return false;
      Protected.insert(C);
    }

  unsigned Unavailable = 0;
  for (Function *F : Protected)
    if (!Cached.contains(F) && Barriers.contains(F))
      Unavailable |= fixedBankOperands(*F, *TM.getSubtargetImpl(*F));
  unsigned NumPairs = 3u - llvm::popcount(Unavailable);
  if (!NumPairs)
    return false;
  Graph.Claimed.insert(Protected.begin(), Protected.end());
  Functions Versions;
  for (Function *F : Candidates)
    if (Calls[F].empty() && F->getInstructionCount() <= 32 &&
        llvm::any_of(G.users(),
                     [&](User *U) {
                       return cast<Instruction>(U)->getFunction() == F;
                     }) &&
        llvm::any_of(F->users(), [&](User *U) {
          return !Cached.contains(cast<Instruction>(U)->getFunction());
        }))
      Versions.insert(F);

  bool Bytes =
      llvm::all_of(Candidates, [](Function *F) { return F->hasOptSize(); });
  BankScores StateScore{};
  // Loading and synchronizing a word through HL saves an opcode prefix.
  StateScore[0] = 4 * (Roots.size() + Versions.size());
  for (User *U : G.users()) {
    auto *L = dyn_cast<LoadInst>(U);
    if (!L || !Candidates.contains(L->getFunction()))
      continue;
    for (User *Use : L->users()) {
      auto *Ptr = dyn_cast<IntToPtrInst>(Use);
      if (!Ptr)
        continue;
      for (User *Access : Ptr->users())
        if (auto *I = dyn_cast<Instruction>(Access))
          StateScore[0] += Graph.Frequencies.relative(*I->getParent()) *
                           (Bytes ? 1 : L->getFunction()->getNumUses()) *
                           indirectHLSaving(*I);
    }
  }
  SmallVector<BankScores, 3> Scores = {StateScore};
  SmallVector<ConstantInt *, 2> Addresses;
  if (CacheBankAddresses && BankAddressCount) {
    struct Uses {
      double Accesses = 0, HLSaving = 0, LeafSaving = 0;
    };
    MapVector<ConstantInt *, Uses> Counts;
    Functions InterruptPath;
    for (Function *F : Roots)
      if (F->hasFnAttribute("interrupt"))
        InterruptPath.insert(F);
    for (unsigned I = 0; I < InterruptPath.size(); ++I)
      for (Function *Callee : Calls[InterruptPath[I]])
        if (Candidates.contains(Callee))
          InterruptPath.insert(Callee);
    unsigned PressuredCallers = 0;
    double Pressure = 0;
    for (Function *F : Candidates) {
      unsigned Uses = Bytes ? 1 : F->getNumUses();
      bool Pressured = false;
      unsigned InterruptSites = 0;
      if (InterruptPath.contains(F) && Calls[F].empty())
        for (Function *Caller : Graph.Callers[F])
          InterruptSites += InterruptPath.contains(Caller);
      for (BasicBlock &BB : *F) {
        double Weight = Uses * Graph.Frequencies.relative(BB);
        unsigned LiveCalls = wordPressureAtCalls(BB, G);
        Pressured |= LiveCalls != 0;
        Pressure += Weight * LiveCalls;
        for (Instruction &I : BB) {
          if (auto *A = absoluteByteAddress(I)) {
            Counts[A].Accesses += Weight;
            // An extra BC or DE address still needs A for an access
            // that could use an immediate or memory operand through HL.
            unsigned HL = indirectHLSaving(I);
            Counts[A].LeafSaving += InterruptSites * (6 - HL);
            Counts[A].HLSaving += Weight * HL;
          }
        }
      }
      PressuredCallers += Pressured;
    }
    double HLSaving = StateScore[0];
    for (unsigned Slot = 0;
         Slot < std::min(NumPairs - 1, unsigned(BankAddressCount)); ++Slot) {
      ConstantInt *Best = nullptr;
      double BestSaving = 0;
      for (auto [Address, Cost] : Counts) {
        if (llvm::is_contained(Addresses, Address))
          continue;
        double Saving = Cost.Accesses * (Bytes ? 2 : 6);
        if (!(Unavailable & 1) && Cost.HLSaving > HLSaving)
          Saving += (Cost.HLSaving - HLSaving) / (Bytes ? 4 : 1);
        if (Saving > BestSaving) {
          Best = Address;
          BestSaving = Saving;
        }
      }
      // A constant needs one load and two exchanges. Occupying the last pair
      // also exposes local words to a spill and reload in nested callers.
      if (!Best)
        break;
      double Cost =
          (Bytes ? 5u : 18u) + (Slot ? (Bytes ? 12u : 76u) * Pressure : 0);
      // In an interrupt, repeated leaf calls also contribute to latency.
      // Budget 18 T states for setup and 37 for saving and restoring the pair.
      // A word spilled across a series of calls can stay in its slot until
      // the caller uses it again. Estimate one such spill per affected caller.
      double InterruptCost = 55 * Roots.size() + 76 * PressuredCallers;
      if (BestSaving <= Cost &&
          (!Slot || Counts[Best].LeafSaving <= InterruptCost))
        break;
      Addresses.push_back(Best);
      HLSaving = std::max(HLSaving, Counts[Best].HLSaving);
      Scores.push_back({Counts[Best].HLSaving, 0, 0});
    }
  }
  auto Layout = chooseLayout(Scores, {2, 0, 1}, Unavailable);
  auto LayoutText = encodeLayout(Layout);
  std::string AddressText;
  for (auto *A : Addresses) {
    if (!AddressText.empty())
      AddressText += ',';
    AddressText += std::to_string(A->getZExtValue());
  }

  DenseMap<Function *, Function *> Replacements;
  DenseMap<Function *, AllocaInst *> Slots;
  DenseMap<Function *, SmallVector<Value *, 2>> AddressValues;
  for (Function *F : Candidates) {
    SmallVector<Type *> Params(F->getFunctionType()->params());
    Params.push_back(Ty);
    Params.append(Addresses.size(), Ty);
    Type *ResultTy = Ty;
    if (!F->getReturnType()->isVoidTy())
      ResultTy = StructType::get(Ty, F->getReturnType());
    auto *N = Function::Create(FunctionType::get(ResultTy, Params, false),
                               F->getLinkage(), F->getAddressSpace(),
                               F->getName() + ".state", &M);
    N->copyAttributesFrom(F);
    ValueToValueMapTy Map;
    auto Dest = N->arg_begin();
    for (Argument &A : F->args()) {
      Dest->setName(A.getName());
      Map[&A] = &*Dest++;
    }
    Dest->setName("cached.state");
    SmallVector<ReturnInst *, 8> Returns;
    CloneFunctionInto(N, F, Map, CloneFunctionChangeType::LocalChangesOnly,
                      Returns);
    N->setCallingConv(CallingConv::Z80_BankState);
    if (ResultTy == Ty)
      N->addRetAttr(Attribute::InReg);
    else
      N->setAttributes(N->getAttributes().removeAttributesAtIndex(
          M.getContext(), AttributeList::ReturnIndex));
    for (unsigned I = F->arg_size(); I != Params.size(); ++I)
      N->addParamAttr(I, Attribute::InReg);
    Replacements[F] = N;
    if (!Versions.contains(F))
      N->takeName(F);
  }
  Functions Bodies;
  for (Function *F : Cached) {
    Function *N = Replacements.lookup(F);
    if (!N)
      N = F;
    Bodies.insert(N);
    IRBuilder<> B(&*N->getEntryBlock().getFirstInsertionPt());
    auto *Slot = B.CreateAlloca(Ty, nullptr, "cached.slot");
    Slots[N] = Slot;
    // Rewrite the original accesses before creating synchronization accesses.
    for (Instruction &I : instructions(N))
      for (Use &U : I.operands())
        if (U == &G)
          U = Slot;
    Value *Initial = Candidates.contains(F)
                         ? static_cast<Value *>(N->getArg(F->arg_size()))
                         : B.CreateLoad(Ty, &G, "cached.entry");
    B.CreateStore(Initial, Slot);
    for (BasicBlock &BB : *N)
      if (auto *R = dyn_cast<ReturnInst>(BB.getTerminator())) {
        IRBuilder<> Exit(R);
        Value *Result = Exit.CreateLoad(Ty, Slot);
        if (Candidates.contains(F)) {
          if (Value *Ordinary = R->getReturnValue()) {
            Result = Exit.CreateInsertValue(
                PoisonValue::get(N->getReturnType()), Result, 0);
            Result = Exit.CreateInsertValue(Result, Ordinary, 1);
          }
          Exit.CreateRet(Result);
          R->eraseFromParent();
        } else
          Exit.CreateStore(Result, &G);
      }
    N->addFnAttr("z80-state-bank", getZ80BankName(Layout.front()));
    N->addFnAttr("z80-bank-layout", LayoutText);
    if (!Addresses.empty()) {
      N->addFnAttr("z80-bank-addresses", AddressText);
      auto &Values = AddressValues[N];
      for (unsigned I = 0; I != Addresses.size(); ++I)
        Values.push_back(
            Candidates.contains(F)
                ? static_cast<Value *>(N->getArg(F->arg_size() + 1 + I))
                : Addresses[I]);
      // Leaf bodies can consume resident addresses directly. In callers,
      // literal addresses remain available to instruction selection so
      // unrelated local accesses can use absolute addressing.
      bool Leaf = llvm::none_of(instructions(N), [](const Instruction &I) {
        return isa<CallBase>(I);
      });
      if (Candidates.contains(F) && Leaf)
        for (Instruction &I : instructions(N))
          if (auto *A = absoluteByteAddress(I)) {
            auto Found = llvm::find(Addresses, A);
            if (Found != Addresses.end()) {
              IRBuilder<> At(&I);
              I.setOperand(
                  isa<LoadInst>(I) ? 0 : 1,
                  At.CreateIntToPtr(Values[Found - Addresses.begin()],
                                    PointerType::getUnqual(M.getContext())));
            }
          }
    }
    N->setMemoryEffects(MemoryEffects::unknown());
  }
  for (Function *F : Protected)
    if (!Cached.contains(F)) {
      F->addFnAttr("z80-preserve-state-bank", getZ80BankName(Layout.front()));
      F->addFnAttr("z80-bank-layout", LayoutText);
      if (!Addresses.empty())
        F->addFnAttr("z80-bank-addresses", AddressText);
    }

  Functions CallSites = Bodies;
  for (Function *Callee : Candidates)
    for (Function *Caller : Graph.Callers[Callee])
      if (!Candidates.contains(Caller))
        CallSites.insert(Caller);
  for (Function *Caller : CallSites) {
    Function &F = *Caller;
    auto *Slot = Slots.lookup(&F);
    for (Instruction &I : make_early_inc_range(instructions(F))) {
      auto *C = dyn_cast<CallInst>(&I);
      if (!C)
        continue;
      Function *Callee = C->getCalledFunction();
      Function *Replacement = Replacements.lookup(Callee);
      IRBuilder<> B(C);
      if (Replacement && (Slot || !Versions.contains(Callee))) {
        Value *Address = Slot ? static_cast<Value *>(Slot) : &G;
        SmallVector<Value *> Args(C->args());
        Args.push_back(B.CreateLoad(Ty, Address));
        for (unsigned I = 0; I != Addresses.size(); ++I)
          Args.push_back(Slot ? AddressValues[&F][I] : Addresses[I]);
        auto *N = B.CreateCall(Replacement, Args);
        N->setCallingConv(Replacement->getCallingConv());
        N->setAttributes(C->getAttributes());
        if (C->getType()->isVoidTy())
          N->addRetAttr(Attribute::InReg);
        else
          N->setAttributes(N->getAttributes().removeAttributesAtIndex(
              M.getContext(), AttributeList::ReturnIndex));
        for (unsigned I = C->arg_size(); I != Args.size(); ++I)
          N->addParamAttr(I, Attribute::InReg);
        N->setMemoryEffects(MemoryEffects::unknown());
        N->setDebugLoc(C->getDebugLoc());
        N->setTailCallKind(C->getTailCallKind());
        Value *State = N;
        if (!C->getType()->isVoidTy()) {
          State = B.CreateExtractValue(N, 0);
          C->replaceAllUsesWith(B.CreateExtractValue(N, 1));
        }
        B.CreateStore(State, Address);
        C->eraseFromParent();
      } else if (Slot && (!Callee || Barriers.contains(Callee) ||
                          (Callee->isDeclaration() && requiresStateSync(*C)))) {
        B.CreateStore(B.CreateLoad(Ty, Slot), &G);
        B.SetInsertPoint(C->getNextNode());
        B.CreateStore(B.CreateLoad(Ty, &G), Slot);
      }
    }
  }
  for (Function *F : Candidates)
    if (!Versions.contains(F))
      F->dropAllReferences();
  for (Function *F : Candidates)
    if (!Versions.contains(F))
      F->eraseFromParent();
  for (Function *F : Bodies) {
    DominatorTree DT(*F);
    PromoteMemToReg({Slots.lookup(F)}, DT);
  }
  // Specialization can leave the memory-based leaf with a single caller.
  // Fold that remaining call into its caller after the banked calls have
  // moved to their new version. This also exposes accesses between inline
  // assembly memory barriers without carrying cached state across them.
  for (Function *F : Versions) {
    if (!F->hasOneUse() || F->hasFnAttribute(Attribute::NoInline))
      continue;
    auto *C = dyn_cast<CallInst>(*F->user_begin());
    if (!C || C->getCalledFunction() != F ||
        C->hasFnAttr(Attribute::NoInline) || C->getFunction()->hasOptNone())
      continue;
    InlineFunctionInfo IFI;
    if (InlineFunction(*C, IFI).isSuccess() && F->use_empty())
      F->eraseFromParent();
  }
  specializeAddressRegions(M, Bodies);
  return true;
}

ModulePass *llvm::createZ80StatePromotion(const Z80TargetMachine &TM) {
  return new Z80StatePromotion(TM);
}

ModulePass *llvm::createZ80InlineBankUpdates() {
  return new Z80InlineBankUpdates();
}
