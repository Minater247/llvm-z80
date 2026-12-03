//===- Z80PrepareLoops.cpp - Reduce repeated loop arithmetic ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "Z80Subtarget.h"
#include "Z80TargetMachine.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Transforms/Utils/LoopRotationUtils.h"
#include "llvm/Transforms/Utils/LoopUtils.h"

using namespace llvm;

static cl::opt<bool> PrepareLoopMasks(
    "z80-prepare-loop-masks", cl::Hidden, cl::init(true),
    cl::desc("Advance bounded loop masks with single-bit shifts"));

static cl::opt<bool> RotateCountedLoops(
    "z80-rotate-counted-loops", cl::Hidden, cl::init(true),
    cl::desc("Test nonempty countdown loops after their bodies"));

static cl::opt<bool> RebaseForwardCursors(
    "z80-rebase-forward-cursors", cl::Hidden, cl::init(true),
    cl::desc("Keep forward byte-stream induction at its first address"));

static cl::opt<bool> NarrowShiftRecurrences(
    "z80-narrow-shift-recurrences", cl::Hidden, cl::init(true),
    cl::desc("Use byte arithmetic for bounded right-shift recurrences"));

static cl::opt<bool> NarrowCounterRecurrences(
    "z80-narrow-counter-recurrences", cl::Hidden, cl::init(true),
    cl::desc("Use byte arithmetic for bounded counter recurrences"));

static cl::opt<bool> ReuseLoopExitOffsets(
    "z80-reuse-loop-exit-offsets", cl::Hidden, cl::init(true),
    cl::desc("Use advanced cursors for constant offsets after loop exits"));

static cl::opt<bool> ReuseExitComparisons(
    "z80-reuse-exit-comparisons", cl::Hidden, cl::init(true),
    cl::desc("Test advanced exit cursors against a common constant"));

/// Test an available page-local cursor instead of retaining its previous value.
/// Translate equality constants modulo the low-bit mask and preserve wrapping
/// updates. The replacement must dominate the test and remain live beyond it.
static bool reusePageCursorComparisons(Function &F) {
  SmallVector<ICmpInst *, 16> Tests;
  for (Instruction &I : instructions(F)) {
    auto *Cmp = dyn_cast<ICmpInst>(&I);
    if (!Cmp || !Cmp->isEquality() || Tests.size() == 32)
      continue;
    auto *Mask = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
    auto *Bits = Mask && Mask->getOpcode() == Instruction::And
                     ? dyn_cast<ConstantInt>(Mask->getOperand(1))
                     : nullptr;
    auto *Expected = dyn_cast<ConstantInt>(Cmp->getOperand(1));
    if (Bits && Bits->getType()->isIntegerTy(16) && Bits->getValue().isMask() &&
        Expected && Mask->hasOneUse() &&
        !(Expected->getValue() & ~Bits->getValue()))
      Tests.push_back(Cmp);
  }
  if (Tests.empty())
    return false;
  std::optional<DominatorTree> DT;
  bool Changed = false;
  for (auto *Cmp : Tests) {
    auto *Mask = cast<BinaryOperator>(Cmp->getOperand(0));
    auto *Bits = cast<ConstantInt>(Mask->getOperand(1));
    auto *Expected = cast<ConstantInt>(Cmp->getOperand(1));
    Value *Base = Mask->getOperand(0);
    SmallVector<BinaryOperator *, 8> Adds;
    unsigned Budget = 64;
    for (User *U : Base->users()) {
      if (!Budget)
        break;
      --Budget;
      auto *Add = dyn_cast<BinaryOperator>(U);
      auto *Amount = Add && Add->getOpcode() == Instruction::Add &&
                             Add->getOperand(0) == Base
                         ? dyn_cast<ConstantInt>(Add->getOperand(1))
                         : nullptr;
      if (Amount && Amount->getSExtValue() >= -32 &&
          Amount->getSExtValue() <= 32)
        Adds.push_back(Add);
    }
    BinaryOperator *Replacement = nullptr, *Step = nullptr;
    for (auto *Add : Adds) {
      for (User *U : Add->users()) {
        if (!Budget)
          break;
        --Budget;
        auto *Low = dyn_cast<BinaryOperator>(U);
        if (!Low || Low->getOpcode() != Instruction::And ||
            Low->getOperand(1) != Bits)
          continue;
        for (User *LU : Low->users()) {
          if (!Budget)
            break;
          --Budget;
          auto *Next = dyn_cast<BinaryOperator>(LU);
          if (!Next || Next->getOpcode() != Instruction::Or)
            continue;
          Value *Other = Next->getOperand(Next->getOperand(0) == Low ? 1 : 0);
          auto *High = dyn_cast<BinaryOperator>(Other);
          auto *HighBits = High && High->getOpcode() == Instruction::And &&
                                   High->getOperand(0) == Base
                               ? dyn_cast<ConstantInt>(High->getOperand(1))
                               : nullptr;
          if (!HighBits || HighBits->getValue() != ~Bits->getValue())
            continue;
          if (!DT)
            DT.emplace(F);
          if (!DT->dominates(Next, Cmp))
            continue;
          for (User *NU : Next->users()) {
            if (!Budget)
              break;
            --Budget;
            auto *Use = dyn_cast<Instruction>(NU);
            if (Use && Use->getParent() == Cmp->getParent() &&
                Cmp->comesBefore(Use)) {
              Replacement = Next;
              Step = Add;
              break;
            }
          }
          if (Replacement)
            break;
        }
        if (Replacement)
          break;
      }
      if (Replacement)
        break;
    }
    if (!Replacement)
      continue;
    auto *Amount = cast<ConstantInt>(Step->getOperand(1));
    Step->dropPoisonGeneratingFlags();
    IRBuilder<> B(Cmp);
    Cmp->setOperand(0, B.CreateAnd(Replacement, Bits, "cursor.test"));
    Cmp->setOperand(1, ConstantInt::get(F.getContext(), (Expected->getValue() +
                                                         Amount->getValue()) &
                                                            Bits->getValue()));
    Mask->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

/// Rebase masked cursor equality tests when every incoming edge yields the
/// same translated constant. Return whether any comparisons changed.
static bool reuseExitComparisons(Function &F) {
  bool Changed = false;
  SmallPtrSet<Instruction *, 32> Dead;
  unsigned Budget = 32;
  for (BasicBlock &BB : F) {
    SmallVector<PHINode *, 16> Phis;
    for (PHINode &P : BB.phis())
      if (P.getType()->isIntegerTy(16) && P.getNumIncomingValues() <= 4 &&
          Phis.size() < 32)
        Phis.push_back(&P);
    if (Phis.size() < 2)
      continue;
    for (Instruction &I : BB) {
      auto *Cmp = dyn_cast<ICmpInst>(&I);
      if (!Cmp || !Cmp->isEquality() || !Budget)
        continue;
      auto *Mask = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
      auto *Bits = Mask && Mask->getOpcode() == Instruction::And
                       ? dyn_cast<ConstantInt>(Mask->getOperand(1))
                       : nullptr;
      auto *Base = Bits ? dyn_cast<PHINode>(Mask->getOperand(0)) : nullptr;
      if (!Base || Base->getParent() != &BB || !Base->hasOneUse() ||
          !Mask->hasOneUse() || !Bits->getType()->isIntegerTy(16) ||
          !Bits->getValue().isMask() || Base->getNumIncomingValues() > 4)
        continue;
      auto *Expected = dyn_cast<PHINode>(Cmp->getOperand(1));
      auto *Constant = dyn_cast<ConstantInt>(Cmp->getOperand(1));
      if ((!Expected || Expected->getParent() != &BB ||
           Expected->getNumIncomingValues() != Base->getNumIncomingValues()) &&
          !Constant)
        continue;
      --Budget;
      for (auto *Candidate : Phis) {
        if (Candidate == Base || Candidate == Expected ||
            Candidate->getNumIncomingValues() != Base->getNumIncomingValues())
          continue;
        std::optional<uint64_t> Test;
        SmallVector<BinaryOperator *, 4> Adds;
        bool Valid = true;
        for (unsigned N = 0; N != Base->getNumIncomingValues(); ++N) {
          auto *Pred = Base->getIncomingBlock(N);
          Value *Old = Base->getIncomingValue(N);
          auto *C = Constant;
          if (!C) {
            int Index = Expected->getBasicBlockIndex(Pred);
            C = Index < 0 ? nullptr : dyn_cast<ConstantInt>(
                                          Expected->getIncomingValue(Index));
          }
          int Index = Candidate->getBasicBlockIndex(Pred);
          auto *Add = Index < 0 ? nullptr : dyn_cast<BinaryOperator>(
                                              Candidate->getIncomingValue(Index));
          auto *Amount = Add && Add->getOpcode() == Instruction::Add &&
                                 Add->getOperand(0) == Old
                             ? dyn_cast<ConstantInt>(Add->getOperand(1))
                             : nullptr;
          if (!C || (C->getZExtValue() & ~Bits->getZExtValue()) || !Amount ||
              Amount->getSExtValue() < -32 || Amount->getSExtValue() > 32) {
            Valid = false;
            break;
          }
          uint64_t Value = (C->getZExtValue() + Amount->getSExtValue()) &
                           Bits->getZExtValue();
          if (Test && *Test != Value) {
            Valid = false;
            break;
          }
          Test = Value;
          Adds.push_back(Add);
        }
        if (!Valid || !Test)
          continue;
        // The comparison may observe overflow that other uses leave unobserved.
        for (auto *Add : Adds)
          Add->dropPoisonGeneratingFlags();
        IRBuilder<> B(Cmp);
        Cmp->setOperand(0, B.CreateAnd(Candidate, Bits, "cursor.test"));
        Cmp->setOperand(1, B.getInt16(*Test));
        Dead.insert(Mask);
        Dead.insert(Base);
        if (Expected)
          Dead.insert(Expected);
        Changed = true;
        break;
      }
    }
  }
  SmallVector<Instruction *, 32> Remove(Dead.begin(), Dead.end());
  for (unsigned Pass = 0; Pass != 2; ++Pass)
    for (auto *&I : Remove)
      if (I && I->use_empty()) {
        I->eraseFromParent();
        I = nullptr;
      }
  return Changed;
}

/// Preserve wide observations of a byte counter while narrowing its exit PHIs
/// and comparisons with other unsigned byte values. Byte must equal Wide
/// after zero extension.
static void replaceByteCounterUses(Instruction *Wide, Value *Byte) {
  SmallVector<std::pair<Instruction *, Value *>, 8> Worklist{{Wide, Byte}};
  SmallPtrSet<ICmpInst *, 8> Comparisons;
  for (unsigned I = 0; I != Worklist.size(); ++I) {
    auto [Old, Narrow] = Worklist[I];
    for (User *U : Old->users()) {
      if (auto *Cmp = dyn_cast<ICmpInst>(U))
        Comparisons.insert(Cmp);
      auto *Phi = dyn_cast<PHINode>(U);
      if (!Phi || Phi->getNumIncomingValues() != 1 || Worklist.size() == 32)
        continue;
      auto *NewPhi = PHINode::Create(
          Narrow->getType(), 1, Phi->getName() + ".byte", Phi->getIterator());
      NewPhi->addIncoming(Narrow, Phi->getIncomingBlock(0));
      NewPhi->setDebugLoc(Phi->getDebugLoc());
      Worklist.emplace_back(Phi, NewPhi);
    }
    IRBuilder<> At(isa<PHINode>(Old) ? Old->getParent()->getFirstNonPHIIt()
                                     : Old->getIterator());
    Old->replaceAllUsesWith(At.CreateZExt(Narrow, Old->getType()));
    Old->eraseFromParent();
  }
  for (auto *Cmp : Comparisons) {
    auto GetByte = [&](Value *V) -> Value * {
      if (auto *Ext = dyn_cast<ZExtInst>(V))
        if (Ext->getSrcTy()->isIntegerTy(8))
          return Ext->getOperand(0);
      if (auto *C = dyn_cast<ConstantInt>(V))
        if (C->getValue().ule(255))
          return ConstantInt::get(Type::getInt8Ty(Cmp->getContext()),
                                  C->getZExtValue());
      return nullptr;
    };
    Value *LHS = GetByte(Cmp->getOperand(0));
    Value *RHS = GetByte(Cmp->getOperand(1));
    if (!LHS || !RHS)
      continue;
    IRBuilder<> At(Cmp);
    Cmp->replaceAllUsesWith(
        At.CreateICmp(Cmp->getUnsignedPredicate(), LHS, RHS));
    Cmp->eraseFromParent();
  }
}

/// Reduce recurrences whose values remain within an unsigned byte.
/// Preserve wider observations with zero extension, including early exits.
/// Constant shifts of at least eight bits produce zero on the next iteration.
static bool narrowByteRecurrences(Function &F, bool Shifts) {
  std::optional<DominatorTree> DT;
  SmallVector<PHINode *, 8> Candidates;
  for (BasicBlock &BB : F) {
    if (Candidates.size() == 32)
      break;
    for (PHINode &P : BB.phis()) {
      auto *Ty = dyn_cast<IntegerType>(P.getType());
      if (Ty && Ty->getBitWidth() > 8 && Ty->getBitWidth() <= 32 &&
          P.getNumIncomingValues() == 2) {
        Candidates.push_back(&P);
        if (Candidates.size() == 32)
          break;
      }
    }
  }
  bool Changed = false;
  for (PHINode *P : Candidates) {
    BinaryOperator *Step = nullptr;
    Value *Initial = nullptr, *Amount = nullptr;
    if (!matchSimpleRecurrence(P, Step, Initial, Amount) ||
        Step->getOperand(0) != P)
      continue;
    auto *C = dyn_cast<ConstantInt>(Amount);
    unsigned Width = P->getType()->getIntegerBitWidth();
    if (!C || C->isZero() ||
        computeKnownBits(Initial, F.getDataLayout()).countMinLeadingZeros() <
            Width - 8)
      continue;

    bool IsShift = Step->getOpcode() == Instruction::LShr ||
                   Step->getOpcode() == Instruction::AShr;
    if (IsShift) {
      if (!Shifts || C->getValue().uge(Width))
        continue;
    } else if (C->isNegative()) {
      if (Shifts || Step->getOpcode() != Instruction::Add ||
          (-C->getValue()).ugt(255))
        continue;
      // A guarded decrement preserves the initial byte bound. Without the
      // guard, underflow would make the upper bytes observable.
      auto *Decrement = ConstantInt::get(P->getType(), -C->getValue());
      const Instruction *Context = Step;
      bool Guarded = false;
      for (unsigned Depth = 0; Depth != 8; ++Depth) {
        if (isImpliedByDomCondition(ICmpInst::ICMP_UGE, P, Decrement, Context,
                                    F.getDataLayout()) == true) {
          Guarded = true;
          break;
        }
        auto *Pred = Context->getParent()->getSinglePredecessor();
        if (!Pred || Pred == P->getParent())
          break;
        Context = Pred->getTerminator();
      }
      if (!Guarded)
        continue;
    } else {
      if (Shifts || Step->getOpcode() != Instruction::Add ||
          C->getValue().ugt(255))
        continue;
      if (!DT)
        DT.emplace(F);
      bool Guarded = false;
      auto *Node = DT->getNode(Step->getParent());
      for (unsigned Depth = 0; Node && Depth != 8;
           ++Depth, Node = Node->getIDom()) {
        auto *Branch = dyn_cast<CondBrInst>(Node->getBlock()->getTerminator());
        auto *Cmp =
            Branch ? dyn_cast<ICmpInst>(Branch->getCondition()) : nullptr;
        if (!Cmp)
          continue;
        for (unsigned Taken = 0; Taken != 2; ++Taken) {
          if (!DT->dominates(
                  BasicBlockEdge(Node->getBlock(), Branch->getSuccessor(Taken)),
                  Step->getParent()))
            continue;
          auto Pred =
              Taken == 0 ? Cmp->getPredicate() : Cmp->getInversePredicate();
          Value *Bound = Cmp->getOperand(1);
          if (Cmp->getOperand(1) == P) {
            Pred = CmpInst::getSwappedPredicate(Pred);
            Bound = Cmp->getOperand(0);
          } else if (Cmp->getOperand(0) != P) {
            continue;
          }
          // The strict upper bound reserves room for the increment, including
          // the value observed after the final iteration.
          if (Pred == ICmpInst::ICMP_ULT &&
              computeKnownBits(Bound, F.getDataLayout())
                  .getMaxValue()
                  .ule(256 - C->getZExtValue()))
            Guarded = true;
        }
        if (Guarded)
          break;
      }
      if (!Guarded)
        continue;
    }

    // Arithmetic right shifts become logical shifts because the original
    // sign bit is zero, whereas bit seven of the narrowed value may be set.
    unsigned EntryIndex = P->getIncomingValue(0) == Initial ? 0 : 1;
    Instruction *EntryTerm = P->getIncomingBlock(EntryIndex)->getTerminator();
    if (Initial == EntryTerm)
      continue;
    IRBuilder<> AtEntry(EntryTerm);
    Value *Start = AtEntry.CreateTrunc(Initial, AtEntry.getInt8Ty());
    auto *Byte = PHINode::Create(AtEntry.getInt8Ty(), 2, P->getName() + ".byte",
                                 P->getIterator());
    Byte->setDebugLoc(P->getDebugLoc());
    Byte->addIncoming(Start, P->getIncomingBlock(EntryIndex));
    IRBuilder<> AtStep(Step);
    Value *Next =
        !IsShift ? AtStep.CreateAdd(Byte, AtStep.getInt8(C->getSExtValue()),
                                    Step->getName() + ".byte")
        : C->getZExtValue() >= 8
            ? AtStep.getInt8(0)
            : AtStep.CreateLShr(Byte, AtStep.getInt8(C->getZExtValue()),
                                Step->getName() + ".byte", Step->isExact());
    Byte->addIncoming(Next, P->getIncomingBlock(1 - EntryIndex));
    replaceByteCounterUses(P, Byte);
    replaceByteCounterUses(Step, Next);
    Changed = true;
  }
  return Changed;
}

/// Rebase forward byte streams on their first accessed address. Accept word
/// induction over groups of 4 to 32 bytes loaded in address order. Preserve
/// wrapping addresses, early-exit values and memory-operation order.
static bool rebaseForwardCursors(LoopInfo &LI, DominatorTree &DT) {
  bool Changed = false;
  unsigned Budget = 32;
  for (Loop *L : LI.getLoopsInPreorder()) {
    if (!Budget--)
      break;
    auto *Entry = L->getLoopPreheader(), *Latch = L->getLoopLatch();
    if (!Entry || !Latch || L->getNumBlocks() > 4)
      continue;
    for (auto &Phi : L->getHeader()->phis()) {
      if (!Phi.getType()->isIntegerTy(16) || Phi.getNumIncomingValues() != 2)
        continue;
      auto *Step =
          dyn_cast<BinaryOperator>(Phi.getIncomingValueForBlock(Latch));
      auto *Amount =
          Step ? dyn_cast<ConstantInt>(Step->getOperand(1)) : nullptr;
      if (!Step || Step->getOpcode() != Instruction::Add ||
          Step->getOperand(0) != &Phi || !Amount || !Step->hasOneUse())
        continue;
      int64_t Stride = Amount->getSExtValue();
      if (Stride < 4 || Stride > 32)
        continue;
      SmallVector<BinaryOperator *, 16> Offsets;
      SmallVector<std::pair<Instruction *, int64_t>, 16> Pointers;
      SmallVector<LoadInst *, 64> Loads(2 * Stride - 1, nullptr);
      SmallPtrSet<IntToPtrInst *, 16> SeenPointers;
      bool Legal = true;
      unsigned Uses = 0;
      for (User *U : Phi.users()) {
        if (U == Step)
          continue;
        if (++Uses > 64) {
          Legal = false;
          break;
        }
        Value *Address = U;
        int64_t Offset = 0;
        if (auto *Add = dyn_cast<BinaryOperator>(U)) {
          auto *C = dyn_cast<ConstantInt>(Add->getOperand(1));
          if (Add->getOpcode() != Instruction::Add ||
              Add->getOperand(0) != &Phi || !C || C->getSExtValue() >= Stride ||
              C->getSExtValue() <= -Stride) {
            Legal = false;
            break;
          }
          Offset = C->getSExtValue();
          Offsets.push_back(Add);
        } else if (auto *P = dyn_cast<IntToPtrInst>(U)) {
          Address = &Phi;
        } else {
          Legal = false;
          break;
        }
        for (User *AU : Address->users()) {
          auto *P = dyn_cast<IntToPtrInst>(AU);
          if (!P || !SeenPointers.insert(P).second)
            continue;
          Pointers.emplace_back(P, Offset);
          SmallVector<std::pair<User *, int64_t>, 16> MemoryUsers;
          for (User *PU : P->users()) {
            if (auto *GEP = dyn_cast<GetElementPtrInst>(PU)) {
              auto *C = GEP->getNumIndices() == 1
                            ? dyn_cast<ConstantInt>(GEP->getOperand(1))
                            : nullptr;
              if (!GEP->getSourceElementType()->isIntegerTy(8) || !C ||
                  !C->getValue().isSignedIntN(16)) {
                Legal = false;
                break;
              }
              Pointers.emplace_back(GEP, Offset + C->getSExtValue());
              for (User *GU : GEP->users()) {
                if (MemoryUsers.size() == 64) {
                  Legal = false;
                  break;
                }
                MemoryUsers.emplace_back(GU, Offset + C->getSExtValue());
              }
            } else {
              MemoryUsers.emplace_back(PU, Offset);
            }
            if (!Legal || MemoryUsers.size() == 64) {
              Legal = false;
              break;
            }
          }
          if (!Legal)
            break;
          for (auto [PU, At] : MemoryUsers) {
            auto *Load = dyn_cast<LoadInst>(PU);
            if (Load && !L->contains(Load))
              continue;
            if (!Load || !Load->getType()->isIntegerTy(8) ||
                P->getAddressSpace() || At >= Stride ||
                At <= -Stride ||
                (Loads[At + Stride - 1] && Loads[At + Stride - 1] != Load)) {
              Legal = false;
              break;
            }
            Loads[At + Stride - 1] = Load;
          }
        }
        if (!Legal)
          break;
      }
      if (!Legal)
        continue;
      auto First = llvm::find_if(Loads, [](auto *Load) { return Load; });
      int64_t FirstOffset = First - Loads.begin() - (Stride - 1);
      Loads.erase(Loads.begin(), First);
      if (Loads.size() < unsigned(Stride) ||
          llvm::any_of(ArrayRef(Loads).take_front(Stride),
                       [](auto *Load) { return !Load; }) ||
          llvm::any_of(ArrayRef(Loads).drop_front(Stride),
                       [](auto *Load) { return Load; }))
        continue;
      Loads.resize(Stride);
      for (unsigned I = 1; I < Loads.size(); ++I)
        Legal &= DT.dominates(Loads[I - 1], Loads[I]);
      if (!Legal || !DT.dominates(Loads.back(), Latch->getTerminator()))
        continue;
      // LSR's signed-offset preference can retain the last address through
      // the whole group. Starting at the first byte lets unit increments
      // consume the old cursor instead of reconstructing it on each trip.
      IRBuilder<> AtEntry(Entry->getTerminator());
      Value *Initial = Phi.getIncomingValueForBlock(Entry);
      Phi.setIncomingValueForBlock(
          Entry, AtEntry.CreateAdd(Initial, AtEntry.getInt16(FirstOffset),
                                   "stream.start"));
      SmallVector<Value *, 33> Addresses;
      Addresses.push_back(&Phi);
      for (auto *Load : Loads) {
        IRBuilder<> At(Load);
        Load->setOperand(0, At.CreateIntToPtr(Addresses.back(),
                                              Load->getPointerOperandType()));
        At.SetInsertPoint(Load->getParent(), std::next(Load->getIterator()));
        Addresses.push_back(
            At.CreateAdd(Addresses.back(), At.getInt16(1), "stream.next"));
      }
      Phi.setIncomingValueForBlock(Latch, Addresses.back());
      Step->eraseFromParent();
      auto AddressAt = [&](Instruction *At, int64_t Offset) -> Value * {
        int64_t Index = Offset - FirstOffset;
        unsigned Base = std::min<int64_t>(std::max<int64_t>(Index, 0), Stride);
        while (Base && !DT.dominates(cast<Instruction>(Addresses[Base]), At))
          --Base;
        IRBuilder<> B(At);
        return B.CreateAdd(Addresses[Base], B.getInt16(Index - Base),
                           "stream.address");
      };
      for (auto [P, Offset] : llvm::reverse(Pointers)) {
        if (!P->use_empty()) {
          IRBuilder<> At(P);
          P->replaceAllUsesWith(
              At.CreateIntToPtr(AddressAt(P, Offset), P->getType()));
        }
        P->eraseFromParent();
      }
      for (auto *Add : Offsets) {
        if (!Add->use_empty()) {
          int64_t Offset = cast<ConstantInt>(Add->getOperand(1))->getSExtValue();
          Add->replaceAllUsesWith(AddressAt(Add, Offset));
        }
        Add->eraseFromParent();
      }
      Changed = true;
    }
  }
  return Changed;
}

/// Compute a merged exit offset from addresses already advanced in each loop.
/// Preserve wrapping word arithmetic and each incoming edge's value. Reuse
/// only dominating additions within 32 bytes of the requested offset.
static bool reuseLoopExitOffsets(ArrayRef<PHINode *> Phis, LoopInfo &LI,
                                 DominatorTree &DT) {
  bool Changed = false;
  for (auto *Phi : Phis) {
    if (!Phi->hasOneUse())
      continue;
    auto *Add = dyn_cast<BinaryOperator>(*Phi->user_begin());
    auto *Amount = Add ? dyn_cast<ConstantInt>(Add->getOperand(1)) : nullptr;
    if (!Add || Add->getOpcode() != Instruction::Add ||
        Add->getOperand(0) != Phi || !Amount || Amount->isZero())
      continue;
    int64_t Offset = Amount->getSExtValue();
    if (Offset < -32 || Offset > 32)
      continue;
    SmallVector<std::pair<Value *, int64_t>, 4> Bases;
    bool Improved = false;
    bool Legal = true;
    for (unsigned I = 0; I != Phi->getNumIncomingValues(); ++I) {
      Value *Base = Phi->getIncomingValue(I);
      Instruction *At = Phi->getIncomingBlock(I)->getTerminator();
      auto *Def = dyn_cast<Instruction>(Base);
      if (Def && (Def == At || !DT.dominates(Def, At))) {
        Legal = false;
        break;
      }
      auto *Loop = Def ? LI.getLoopFor(Def->getParent()) : nullptr;
      Value *Best = Base;
      int64_t Delta = Offset;
      if (Loop && !Loop->contains(Phi->getParent())) {
        unsigned Budget = 64;
        for (User *U : Base->users()) {
          if (!Budget--)
            break;
          auto *Candidate = dyn_cast<BinaryOperator>(U);
          auto *C = Candidate
                        ? dyn_cast<ConstantInt>(Candidate->getOperand(1))
                        : nullptr;
          if (!Candidate || Candidate->getOpcode() != Instruction::Add ||
              Candidate->getOperand(0) != Base || !C ||
              !DT.dominates(Candidate, At))
            continue;
          int64_t Distance = Offset - C->getSExtValue();
          if (std::abs(Distance) < std::abs(Delta)) {
            Best = Candidate;
            Delta = Distance;
          }
        }
      }
      Improved |= Best != Base;
      Bases.emplace_back(Best, Delta);
    }
    if (!Legal || !Improved)
      continue;
    auto *Exit = PHINode::Create(Phi->getType(), Bases.size(), "cursor.exit",
                                 Phi->getIterator());
    Exit->setDebugLoc(Add->getDebugLoc());
    DenseMap<BasicBlock *, Value *> Incoming;
    for (unsigned I = 0; I != Bases.size(); ++I) {
      auto [Base, Delta] = Bases[I];
      // An earlier addition may carry stronger overflow promises than the exit
      // expression. Remove those promises so the new use receives the wrapping
      // result rather than poison.
      if (Base != Phi->getIncomingValue(I))
        cast<BinaryOperator>(Base)->dropPoisonGeneratingFlags();
      BasicBlock *Pred = Phi->getIncomingBlock(I);
      auto &Value = Incoming[Pred];
      if (!Value) {
        IRBuilder<> B(Pred->getTerminator());
        B.SetCurrentDebugLocation(Add->getDebugLoc());
        Value = B.CreateAdd(Base, B.getInt16(Delta), "cursor.end");
      }
      Exit->addIncoming(Value, Pred);
    }
    Add->replaceAllUsesWith(Exit);
    Add->eraseFromParent();
    Phi->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

namespace {
class Z80NarrowCounters : public FunctionPass {
  const Z80TargetMachine &TM;

public:
  static char ID;
  explicit Z80NarrowCounters(const Z80TargetMachine &TM)
      : FunctionPass(ID), TM(TM) {}
  StringRef getPassName() const override { return "Z80 counter widths"; }
  bool runOnFunction(Function &F) override {
    const auto &ST = *TM.getSubtargetImpl(F);
    return NarrowCounterRecurrences && !skipFunction(F) && ST.is16Bit() &&
           !ST.hasEZ80Ops() && narrowByteRecurrences(F, false);
  }
};

/// Reduce repeated address and counter arithmetic in word-sized loops.
class Z80PrepareLoops : public FunctionPass {
  const Z80TargetMachine &TM;

public:
  static char ID;
  explicit Z80PrepareLoops(const Z80TargetMachine &TM)
      : FunctionPass(ID), TM(TM) {}
  StringRef getPassName() const override { return "Z80 loop arithmetic"; }
  bool runOnFunction(Function &F) override;
};
} // namespace

/// Reduce repeated address, mask and countdown arithmetic in word-sized loops.
/// Forward byte streams advance from their first address. Proven nonempty
/// countdowns test at the end of each iteration. Bounded shift counts admit
/// incremental masks, using bytes when every mask fits. Empty loops and
/// conditional memory accesses retain their execution conditions.
bool Z80PrepareLoops::runOnFunction(Function &F) {
  const auto &ST = *TM.getSubtargetImpl(F);
  if ((!PrepareLoopMasks && !RotateCountedLoops && !RebaseForwardCursors &&
       !NarrowShiftRecurrences && !ReuseLoopExitOffsets &&
       !ReuseExitComparisons) ||
      skipFunction(F) || !ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  bool Changed = false;
  if (ReuseExitComparisons) {
    Changed |= reuseExitComparisons(F);
    Changed |= reusePageCursorComparisons(F);
  }
  // Rotate the original loop before adding extensions for its wider users.
  // Such extensions can otherwise obscure the isolated countdown test.
  auto Finish = [&] {
    return (NarrowShiftRecurrences && narrowByteRecurrences(F, true)) ||
           Changed;
  };
  SmallVector<BinaryOperator *, 8> Shifts;
  for (Instruction &I : instructions(F))
    if (auto *B = dyn_cast<BinaryOperator>(&I))
      if (B->getOpcode() == Instruction::Shl &&
          (B->getType()->isIntegerTy(8) || B->getType()->isIntegerTy(16)) &&
          isa<ConstantInt>(B->getOperand(0)) &&
          !isa<ConstantInt>(B->getOperand(1))) {
        if (Shifts.size() == 32)
          return Finish();
        Shifts.push_back(B);
      }
  bool MayRotate = RotateCountedLoops && llvm::any_of(F, [](BasicBlock &BB) {
                     return !BB.phis().empty() &&
                            isa<ICmpInst>(BB.getFirstNonPHIIt()) &&
                            std::next(BB.getFirstNonPHIIt()) ==
                                BB.getTerminator()->getIterator();
                   });
  bool MayRebase =
      RebaseForwardCursors && llvm::any_of(F, [](BasicBlock &BB) {
        return llvm::any_of(BB.phis(), [](const PHINode &P) {
          return P.getType()->isIntegerTy(16) &&
                 P.getNumIncomingValues() == 2 &&
                 llvm::any_of(P.incoming_values(), [&](const auto &Incoming) {
                   auto *Step = dyn_cast<BinaryOperator>(Incoming.get());
                   auto *C = Step ? dyn_cast<ConstantInt>(Step->getOperand(1))
                                  : nullptr;
                   return Step && Step->getOpcode() == Instruction::Add &&
                          Step->getOperand(0) == &P && C &&
                          C->getSExtValue() >= 4 && C->getSExtValue() <= 32;
                 });
        });
      });
  SmallVector<PHINode *, 8> ExitPhis;
  if (ReuseLoopExitOffsets)
    for (BasicBlock &BB : F)
      for (PHINode &P : BB.phis())
        if (ExitPhis.size() < 32 && P.getType()->isIntegerTy(16) &&
            P.hasOneUse() && P.getNumIncomingValues() <= 4) {
          auto *Add = dyn_cast<BinaryOperator>(*P.user_begin());
          auto *C = Add ? dyn_cast<ConstantInt>(Add->getOperand(1)) : nullptr;
          if (Add && Add->getOpcode() == Instruction::Add &&
              Add->getOperand(0) == &P && C && !C->isZero() &&
              C->getSExtValue() >= -32 && C->getSExtValue() <= 32)
            ExitPhis.push_back(&P);
        }
  if ((!PrepareLoopMasks || Shifts.empty()) && !MayRotate && !MayRebase &&
      ExitPhis.empty())
    return Finish();
  DominatorTree DT(F);
  LoopInfo LI(DT);
  Changed |= MayRebase && rebaseForwardCursors(LI, DT);
  Changed |= reuseLoopExitOffsets(ExitPhis, LI, DT);
  if (!MayRotate && (!PrepareLoopMasks || Shifts.empty()))
    return Finish();
  AssumptionCache AC(F);
  TargetLibraryInfoImpl TLII(TM.getTargetTriple());
  TargetLibraryInfo TLI(TLII, &F);
  ScalarEvolution SE(F, TLI, AC, DT, LI);
  if (MayRotate) {
    auto TTI = TM.getTargetTransformInfo(F);
    const SimplifyQuery SQ(F.getDataLayout(), &TLI, &DT, &AC);
    unsigned Budget = 32;
    for (Loop *L : LI.getLoopsInPreorder()) {
      if (!Budget--)
        break;
      BasicBlock *Header = L->getHeader();
      auto *Branch = dyn_cast<CondBrInst>(Header->getTerminator());
      if (!L->getLoopPreheader() || !L->getLoopLatch() || !Branch ||
          std::next(Header->getFirstNonPHIIt()) !=
              Header->getTerminator()->getIterator())
        continue;
      auto *Cmp = dyn_cast<ICmpInst>(Branch->getCondition());
      if (!Cmp || !Cmp->isEquality() || Cmp->getParent() != Header ||
          !Cmp->hasOneUse())
        continue;
      auto *Counter = dyn_cast<PHINode>(Cmp->getOperand(0));
      auto *Zero = dyn_cast<ConstantInt>(Cmp->getOperand(1));
      if (!Counter || Counter->getParent() != Header || !Zero ||
          !Zero->isZero() || Counter->getNumIncomingValues() != 2 ||
          (!Counter->getType()->isIntegerTy(8) &&
           !Counter->getType()->isIntegerTy(16)))
        continue;
      unsigned Body = Cmp->getPredicate() == ICmpInst::ICMP_EQ ? 1 : 0;
      if (!L->contains(Branch->getSuccessor(Body)) ||
          L->contains(Branch->getSuccessor(1 - Body)))
        continue;
      Value *Initial = Counter->getIncomingValueForBlock(L->getLoopPreheader());
      auto *Step = dyn_cast<BinaryOperator>(
          Counter->getIncomingValueForBlock(L->getLoopLatch()));
      auto *Amount = Step ? dyn_cast<ConstantInt>(Step->getOperand(1)) : nullptr;
      if (!Step || Step->getOpcode() != Instruction::Add ||
          Step->getOperand(0) != Counter || !Amount ||
          !Amount->isMinusOne() || !SE.isKnownNonZero(SE.getSCEV(Initial)))
        continue;
      // The first test is known to enter the body. Rotating this two-
      // instruction header removes its repeated jump and exposes the
      // decrement flags, without duplicating body work or memory accesses.
      if (formDedicatedExitBlocks(L, &DT, &LI, nullptr, false)) {
        SE.forgetTopmostLoop(L);
        Changed = true;
      }
      Changed |= LoopRotation(L, &LI, &TTI, &AC, &DT, &SE, nullptr, SQ, true, 2,
                              true);
    }
  }
  if (!PrepareLoopMasks)
    return Finish();
  for (BinaryOperator *Shift : Shifts) {
    const SCEV *Count = SE.getSCEV(Shift->getOperand(1));
    auto *AR = dyn_cast<SCEVAddRecExpr>(Count);
    if (!AR || !AR->isAffine())
      continue;
    auto *Start = dyn_cast<SCEVConstant>(AR->getStart());
    auto *Step = dyn_cast<SCEVConstant>(AR->getStepRecurrence(SE));
    if (!Start || !Step || !Step->getAPInt().isOne())
      continue;
    const Loop *L = AR->getLoop();
    BasicBlock *Entry = L->getLoopPreheader(), *Latch = L->getLoopLatch();
    if (!Entry || !Latch || !L->contains(Shift))
      continue;
    unsigned Width = Shift->getType()->getIntegerBitWidth();
    APInt Max = SE.getUnsignedRange(Count).getUnsignedMax();
    if (Max.uge(Width) || Start->getAPInt().uge(Width))
      continue;
    // Short count ranges need few shifts in total. Keeping their mask live
    // through the loop body can cost more spills than those shifts save.
    if (Max.getZExtValue() <= Start->getAPInt().getZExtValue() + 2)
      continue;
    APInt Base = cast<ConstantInt>(Shift->getOperand(0))->getValue();
    if (Base.isZero())
      continue;
    unsigned Bits = Base.getActiveBits() + Max.getZExtValue() <= 8 ? 8 : Width;
    Type *Ty = IntegerType::get(F.getContext(), Bits);
    APInt Initial =
        Base.shl(Start->getAPInt().getZExtValue()).zextOrTrunc(Bits);
    auto *Mask = PHINode::Create(Ty, 2, "loop.mask",
                                L->getHeader()->getFirstNonPHIIt());
    Mask->addIncoming(ConstantInt::get(Ty, Initial), Entry);
    IRBuilder<> Update(Latch->getTerminator());
    Mask->addIncoming(Update.CreateShl(Mask, 1, "loop.mask.next"), Latch);
    IRBuilder<> At(Shift);
    Value *Result = At.CreateZExtOrTrunc(Mask, Shift->getType());
    SE.forgetValue(Shift);
    Shift->replaceAllUsesWith(Result);
    Shift->eraseFromParent();
    Changed = true;
  }
  return Finish();
}

char Z80PrepareLoops::ID;
FunctionPass *llvm::createZ80PrepareLoops(const Z80TargetMachine &TM) {
  return new Z80PrepareLoops(TM);
}

char Z80NarrowCounters::ID;
FunctionPass *llvm::createZ80NarrowCounters(const Z80TargetMachine &TM) {
  return new Z80NarrowCounters(TM);
}
