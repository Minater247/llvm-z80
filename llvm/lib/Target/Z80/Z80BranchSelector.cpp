//===-- Z80BranchSelector.cpp - Emit absolute conditional branches --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains a pass that scans a machine function to determine which
// conditional branches need more than 8 bits of displacement to reach their
// target basic block.  It does this in two passes; a calculation of basic block
// positions pass, and a branch pseudo op to machine branch opcode pass.  This
// pass should be run last, just before the assembly printer.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80Subtarget.h"
#include "Z80Timing.h"
#include <optional>
#include <utility>

#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
using namespace llvm;

#define DEBUG_TYPE "z80-branch-select"

namespace {

template <typename T> struct Range {
  T Min, Max;

  constexpr Range(T Val = T()) : Min(Val), Max(Val) {}
  constexpr Range(T Min, T Max) : Min(Min), Max(Max) {}

  constexpr T delta() const { return Max - Min; }

  constexpr Range operator+() const { return {+Min, +Max}; }
  constexpr Range operator-() const { return {-Min, -Max}; }

  constexpr Range &operator+=(const Range &Other) {
    Min += Other.Min;
    Max += Other.Max;
    return *this;
  }
  constexpr Range &operator-=(const Range &Other) {
    Min -= Other.Min;
    Max -= Other.Max;
    return *this;
  }

  constexpr Range operator+(const Range &Other) const {
    Range Result(*this);
    Result += Other;
    return Result;
  }
  constexpr Range operator-(const Range &Other) const {
    Range Result(*this);
    Result -= Other;
    return Result;
  }

  constexpr bool operator==(const Range &Other) const {
    return Min == Other.Min && Max == Other.Max;
  }
  constexpr bool operator!=(const Range &Other) const {
    return !(*this == Other);
  }
};

template <typename T>
constexpr raw_ostream &operator<<(raw_ostream &S, const Range<T> &R) {
  S << R.Min;
  if (R.Max != R.Min)
    S << '-' << R.Max;
  return S;
}

template <typename T> class OffsetTree {
public:
  using size_type = uint32_t;
  using value_type = T;

  enum State {
    Unfrozen,
    Frozen,
#ifndef NDEBUG
    Debug,
#endif
  };

  size_type size() const { return Tree.size() - 1; }
  size_type capacity() const { return Tree.capacity() - 1; }

  bool empty() const { return !size(); }

  void clear() {
    Tree.clear();
    Tree.emplace_back();
#ifndef NDEBUG
    IsFrozen = false;
#endif
  }
  void reserve(size_type Size) { Tree.reserve(Size + 1); }

  void advance(const T &Amt) {
    assert(!IsFrozen);
    Tree.back() += Amt;
  }

  void add() {
    assert(!IsFrozen);
    Tree.push_back(Tree.back());
  }

  template <State S> T get(size_type Idx) const {
    assert(S == (IsFrozen ? Frozen : Unfrozen) || S == Debug);
    assert(Idx <= size());
    if (S == Unfrozen
#ifndef NDEBUG
        || (S == Debug && !IsFrozen)
#endif
    )
      return Tree[Idx];
    T Result{};
    std::optional<size_type> CurrentIdx = Idx;
    do
      Result += Tree[*CurrentIdx];
    while ((CurrentIdx = toParentIndex(*CurrentIdx)));
    return Result;
  }

  template <State S> T current() const { return get<S>(size()); }

  void freeze() {
    assert(!std::exchange(IsFrozen, true));
    for (size_type FirstIdx = 0, Stride = 1; FirstIdx + Stride <= size();
         FirstIdx = Stride - 1) {
      Stride <<= 1;
      for (size_type ChildIdx = FirstIdx; ChildIdx <= size();
           ChildIdx += Stride)
        Tree[ChildIdx] -= Tree[*toParentIndex(ChildIdx)];
    }
  }

  void adjust(size_type Idx, T Amt) {
    assert(IsFrozen);
    std::optional<size_type> ParentIdx = Idx;
    std::optional<size_type> ChildIdx = toFirstChildIndex(Idx);
    do {
      if (ChildIdx)
        Tree[*ChildIdx] -= Amt;
      do
        ParentIdx = toParentIndex(*(ChildIdx = ParentIdx));
      while (ParentIdx && *ParentIdx > Idx);
      assert(!ParentIdx || *ParentIdx != Idx);
      Tree[*ChildIdx] += Amt;
      while (ParentIdx && *ParentIdx < Idx)
        ParentIdx = toParentIndex(*(ChildIdx = ParentIdx));
      assert(!ParentIdx || *ParentIdx != Idx);
    } while (ParentIdx);
  }

private:
  // This returns a mask with a single bit set in the same location as the least
  // significant unset bit of X.
  static size_type lowestZeroMask(size_type X) { return ~X & (X + 1); }
  std::optional<size_type> toParentIndex(size_type Idx) const {
    assert(Idx <= size());
    size_type Mask = lowestZeroMask(Idx);
    do {
      if (Mask > size())
        return std::nullopt;
      Idx |= Mask;
      Mask <<= 1;
      Idx &= ~Mask;
    } while (Idx > size());
    return Idx;
  }
  std::optional<size_type> toFirstChildIndex(size_type Idx) {
    assert(Idx <= size());
    size_type Mask = lowestZeroMask(Idx) >> 1;
    if (!Mask)
      return std::nullopt;
    return Idx & ~Mask;
  }
  std::optional<size_type> toSecondChildIndex(size_type Idx) {
    assert(Idx <= size());
    size_type Mask = lowestZeroMask(Idx);
    Idx |= Mask;
    do {
      Mask >>= 1;
      if (!Mask)
        return std::nullopt;
      Idx &= ~Mask;
    } while (Idx > size());
    return Idx;
  }
  std::optional<size_type> toSiblingIndex(size_type Idx) {
    assert(Idx <= size());
    Idx ^= lowestZeroMask(Idx) << 1;
    if (Idx > size())
      return std::nullopt;
    return Idx;
  }

  SmallVector<T> Tree{{T()}};
#ifndef NDEBUG
  bool IsFrozen = false;
#endif
};

class BranchTracker {
public:
  using Offset = int32_t;
  using Tree = OffsetTree<Range<Offset>>;
  using size_type = Tree::size_type;

  BranchTracker() {}
  BranchTracker(MachineFunction &MF) { init(MF); }
  ~BranchTracker() {
    assert(Phase == Phase::Invalid && "Forgot to call done()");
  }

  size_type size() const {
    assert(Branches.size() == BranchTree.size());
    return Branches.size();
  }
  MachineInstr *operator[](size_type BranchIdx) const {
    return Branches[BranchIdx];
  }
  MachineInstr *&operator[](size_type BranchIdx) { return Branches[BranchIdx]; }

  void init(MachineFunction &MF) {
    assert(std::exchange(Phase, Phase::Build) == Phase::Invalid);
#ifndef NDEBUG
    DebugMF = &MF;
#endif
    size_type BranchCountGuess = MF.size() * 2;
    Branches.clear();
    Branches.reserve(BranchCountGuess);
    BranchTree.clear();
    BranchTree.reserve(BranchCountGuess);
    MF.RenumberBlocks();
    TargetTree.clear();
    TargetTree.reserve(MF.getNumBlockIDs());
  }

  void advance(Range<Offset> Amt) {
    assert(Phase == Phase::Build);
    BranchTree.advance(-Amt);
    TargetTree.advance(-Amt);
  }

  void addBranch(MachineInstr &Branch) {
    assert(Phase == Phase::Build);
    assert(Branch.getMF() == DebugMF);
    Branches.push_back(&Branch);
    BranchTree.add();
  }

  void addTarget(MachineBasicBlock &Target) {
    assert(Phase == Phase::Build);
    assert(Target.getParent() == DebugMF);
    assert(getTargetIndex(Target) == TargetTree.size());
    (void)Target;
    TargetTree.add();
  }

  std::optional<Range<Offset>>
  getBranchDisplacementIfAdded(const MachineInstr &Branch) const {
    assert(Phase == Phase::Build);
    size_type TargetIdx = getBranchTargetIndex(Branch);
    if (TargetIdx >= TargetTree.size())
      return std::nullopt;
    return TargetTree.get<Tree::Unfrozen>(TargetIdx) -
           TargetTree.current<Tree::Unfrozen>();
  }

  void freeze() {
    assert(std::exchange(Phase, Phase::Query) == Phase::Build);
    BranchTree.freeze();
    TargetTree.freeze();
  }

  Range<Offset> getBranchDisplacement(size_type BranchIdx) const {
    assert(Phase == Phase::Query);
    return TargetTree.get<Tree::Frozen>(
               getBranchTargetIndex(*Branches[BranchIdx])) -
           BranchTree.get<Tree::Frozen>(BranchIdx);
  }

  Range<Offset> getBranchToBranchOffset(size_type FirstBranchIdx,
                                        size_type SecondBranchIdx) {
    assert(Phase == Phase::Query);
    return BranchTree.get<Tree::Frozen>(SecondBranchIdx) -
           BranchTree.get<Tree::Frozen>(FirstBranchIdx);
  }

  void adjustBranchSize(size_type BranchIdx, Range<Offset> Amt) {
    assert(Phase == Phase::Query);
    BranchTree.adjust(BranchIdx + 1, -Amt);
    TargetTree.adjust(getTargetIndex(*Branches[BranchIdx]->getParent()), -Amt);
  }

  void done() { assert(std::exchange(Phase, Phase::Invalid) == Phase::Query); }

private:
  size_type getTargetIndex(const MachineBasicBlock &MBB) const {
    assert(MBB.getParent() == DebugMF);
    return MBB.getParent()->getNumBlockIDs() - 1 - MBB.getNumber();
  }
  size_type getBranchTargetIndex(const MachineInstr &Branch) const {
    return getTargetIndex(*Branch.getOperand(0).getMBB());
  }

#ifndef NDEBUG
public:
  Range<Offset> current() const {
    assert(BranchTree.current<Tree::Debug>() ==
           TargetTree.current<Tree::Debug>());
    return BranchTree.current<Tree::Debug>();
  }

  void dump() const {
    for (size_type TargetIdx = TargetTree.size(); TargetIdx--;)
      dbgs() << TargetTree.get<Tree::Debug>(TargetIdx) -
                    TargetTree.current<Tree::Debug>()
             << '\t'
             << printMBBReference(*DebugMF->getBlockNumbered(
                    DebugMF->getNumBlockIDs() - 1 - TargetIdx))
             << ":\n";
    for (size_type BranchIdx = BranchTree.size(); BranchIdx--;) {
      dbgs() << BranchTree.get<Tree::Debug>(BranchIdx) -
                    BranchTree.current<Tree::Debug>()
             << "\t\t";
      if (MachineInstr *Branch = Branches[BranchIdx])
        Branch->dump();
      else
        dbgs() << "\t(selected)\n";
    }
    dbgs() << '\n';
  }

private:
  enum class Phase {
    Invalid,
    Build,
    Query,
  } Phase = Phase::Invalid;
  // For edge case of dumping with targets but no branches left
  MachineFunction *DebugMF;
#endif

  SmallVector<MachineInstr *> Branches;
  Tree BranchTree, TargetTree;
};

class Z80BranchSelector : public MachineFunctionPass {
public:
  static char ID;
  Z80BranchSelector() : MachineFunctionPass(ID) {}
  MachineFunctionProperties getRequiredProperties() const override;

  bool runOnMachineFunction(MachineFunction &MF) override;
  StringRef getPassName() const override { return "Z80 Branch Selector"; }
};

} // end anonymous namespace

MachineFunctionProperties Z80BranchSelector::getRequiredProperties() const {
  return MachineFunctionProperties().set(
      MachineFunctionProperties::Property::NoVRegs);
}

// CP and SUB set the same branch flags. A successor can save the difference
// on entry when its destination is free until the original subtraction.
// The other edge still sees the original byte in the source register.
static bool foldGuardedSubtract(MachineBasicBlock &MBB, const Z80InstrInfo &TII,
                                const TargetRegisterInfo &TRI) {
  if (MBB.succ_size() != 2)
    return false;
  auto Br = MBB.getFirstTerminator();
  if (Br == MBB.end() || Br->getOpcode() != Z80::JQCC || Br == MBB.begin() ||
      Br->isBundled() || Br->getNumOperands() != 3 ||
      (std::next(Br) != MBB.end() &&
       (std::next(Br)->getOpcode() != Z80::JQ || std::next(Br)->isBundled() ||
        std::next(Br)->getNumOperands() != 1 || std::next(Br, 2) != MBB.end())))
    return false;
  auto Cmp = std::prev(Br);
  if (Cmp == MBB.begin() || Cmp->getOpcode() != Z80::CP8ai ||
      !Cmp->getOperand(0).isImm() || Cmp->isBundled() ||
      Cmp->getNumOperands() != 3)
    return false;
  auto IsMove = [](const MachineInstr &MI) {
    return MI.getOpcode() == Z80::LD8gg || MI.getOpcode() == Z80::LD8xx ||
           MI.getOpcode() == Z80::LD8yy;
  };
  auto Move = [&](const MachineInstr &MI, Register Dst, Register Src) {
    return IsMove(MI) && !MI.isBundled() && MI.getNumOperands() == 2 &&
           MI.getOperand(0).getReg() == Dst &&
           MI.getOperand(1).getReg() == Src && !MI.getOperand(1).isUndef();
  };
  auto Load = std::prev(Cmp);
  if (!IsMove(*Load))
    return false;
  Register Src = Load->getOperand(1).getReg();
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(MBB);
  if (!Move(*Load, Z80::A, Src) || Src == Z80::A || !Live.available(Z80::AF))
    return false;
  uint8_t K = Cmp->getOperand(0).getImm();
  auto TouchesSource = [&](auto &MI) {
    return MI.readsRegister(Src, &TRI) || MI.modifiesRegister(Src, &TRI) ||
           MI.isInlineAsm() || MI.isBundled() || MI.isPosition();
  };
  auto HasOtherEntry = [](MachineBasicBlock *BB) {
    return BB->isEntryBlock() || BB->hasAddressTaken() || BB->isEHPad() ||
           BB->isInlineAsmBrIndirectTarget();
  };
  for (auto *Entry : MBB.successors()) {
    if (Entry->pred_size() != 1 || HasOtherEntry(Entry))
      continue;
    auto *Succ = Entry;
    // A polling loop may separate the guard from the update. Its backedge
    // must bypass the new assignment and preserve its destination.
    if (Entry->succ_size() == 1) {
      auto *Loop = *Entry->succ_begin();
      if (Loop->pred_size() == 2 && Loop->succ_size() == 2 &&
          Loop->isSuccessor(Loop) && !HasOtherEntry(Loop) &&
          !llvm::any_of(*Entry, TouchesSource) &&
          !llvm::any_of(*Loop, TouchesSource)) {
        auto *Exit = *llvm::find_if(Loop->successors(),
                                    [&](auto *BB) { return BB != Loop; });
        if (Exit->pred_size() == 1 && !HasOtherEntry(Exit))
          Succ = Exit;
      }
    }
    auto End = Succ->getFirstTerminator();
    if (End == Succ->begin())
      continue;
    auto Result = std::prev(End);
    if (Result == Succ->begin() || !Move(*Result, Src, Z80::A))
      continue;
    auto Op = std::prev(Result);
    if (Op == Succ->begin() || Op->isBundled() || Op->getNumOperands() != 4 ||
        (Op->getOpcode() != Z80::ADD8ai && Op->getOpcode() != Z80::SUB8ai) ||
        !Op->getOperand(0).isImm())
      continue;
    uint8_t Amount = Op->getOperand(0).getImm();
    int8_t Offset = K + (Op->getOpcode() == Z80::ADD8ai ? Amount : -Amount);
    if (Offset < -1 || Offset > 1)
      continue;
    auto Copy = std::prev(Op);
    if (!Move(*Copy, Z80::A, Src))
      continue;
    Live.clear();
    Live.addLiveOuts(*Succ);
    for (auto &MI : reverse(make_range(End, Succ->end())))
      Live.stepBackward(MI);
    if (!Live.available(Z80::AF) ||
        llvm::any_of(make_range(Succ->begin(), Copy), TouchesSource))
      continue;
    BuildMI(MBB, Cmp, Cmp->getDebugLoc(), TII.get(Z80::SUB8ai))
        .addImm(Cmp->getOperand(0).getImm());
    // A strict bound can differ from the step by one. INC or DEC adjusts
    // the result after the branch has consumed the comparison flags.
    auto Insert = Entry->begin();
    if (Offset)
      BuildMI(*Entry, Insert, Op->getDebugLoc(),
              TII.get(Offset == 1 ? Z80::INC8r : Z80::DEC8r), Z80::A)
          .addReg(Z80::A);
    Entry->splice(Insert, Succ, Result);
    Entry->addLiveIn(Z80::A);
    Entry->sortUniqueLiveIns();
    Cmp->eraseFromParent();
    Copy->eraseFromParent();
    Op->eraseFromParent();
    return true;
  }
  return false;
}

// DJNZ leaves A and the flags untouched. Select it after branch relaxation
// so its signed displacement is already known to fit.
static bool foldCountedBranch(MachineBasicBlock &MBB, const Z80InstrInfo &TII,
                              const TargetRegisterInfo &TRI) {
  auto Branch = MBB.getFirstTerminator();
  if (Branch == MBB.end() || Branch == MBB.begin() || Branch->isBundled() ||
      (Branch->getOpcode() != Z80::JRCC && Branch->getOpcode() != Z80::JP16CC &&
       Branch->getOpcode() != Z80::JP24CC) ||
      Branch->getNumOperands() != 3)
    return false;
  auto Cond = Branch->getOperand(1).getImm();
  MachineInstr *Back = nullptr;
  if (Cond == Z80::COND_Z) {
    auto Next = std::next(Branch);
    if (Next == MBB.end() || Next->isBundled() ||
        Next->getOpcode() != Z80::JR || !Next->getOperand(0).isMBB() ||
        Next->getOperand(0).getMBB()->getNumber() > MBB.getNumber() ||
        !Branch->getOperand(0).isMBB() ||
        (Branch->getOpcode() == Z80::JRCC &&
         Branch->getOperand(0).getMBB()->getNumber() <= MBB.getNumber()))
      return false;
    // Moving the backedge earlier shortens a backward jump. A relative exit
    // moves later and must still reach its destination.
    Back = &*Next;
  } else if (Cond != Z80::COND_NZ || Branch->getOpcode() != Z80::JRCC ||
             !Branch->getOperand(0).isMBB()) {
    return false;
  }
  for (const auto &Tail : make_range(std::next(Branch), MBB.end()))
    if (!Tail.isDebugInstr() &&
        ((Tail.getOpcode() != Z80::JR && Tail.getOpcode() != Z80::JP16 &&
          Tail.getOpcode() != Z80::JP24) ||
         Tail.isBundled() || Tail.getNumOperands() != 1))
      return false;
  auto I = std::prev(Branch);
  MachineInstr *Test = nullptr, *Copy = nullptr;
  if (I->getOpcode() == Z80::OR8aa && I->getNumOperands() == 2 &&
      !I->isBundled() && I != MBB.begin()) {
    Test = &*I--;
    if (I->getOpcode() != Z80::LD8gg || I->isBundled() ||
        I->getNumOperands() != 2 || I->getOperand(0).getReg() != Z80::A ||
        I->getOperand(1).getReg() != Z80::B || I == MBB.begin())
      return false;
    Copy = &*I--;
    // An independent update between the decrement and the zero test can
    // overwrite the flags. Delay the decrement only across instructions
    // that cannot observe the counter or consume its flags.
    while (I->getOpcode() != Z80::DEC8r) {
      if (I == MBB.begin() || I->isBundled() || I->isPosition() ||
          I->isCall() || I->isInlineAsm() || I->hasUnmodeledSideEffects() ||
          I->readsRegister(Z80::F, &TRI) || I->readsRegister(Z80::B, &TRI) ||
          I->modifiesRegister(Z80::B, &TRI))
        return false;
      --I;
    }
  }
  if (I->getOpcode() != Z80::DEC8r || I->isBundled() ||
      I->getOperand(0).getReg() != Z80::B ||
      I->getOperand(1).getReg() != Z80::B || I->getNumOperands() != 3)
    return false;
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(MBB);
  if (!Live.available(Z80::F) || (Copy && !Live.available(Z80::A)))
    return false;
  BuildMI(MBB, Branch, Branch->getDebugLoc(), TII.get(Z80::DJNZ))
      .add((Back ? Back : &*Branch)->getOperand(0));
  if (Back) {
    auto *Exit = Branch->getOperand(0).getMBB();
    if (!MBB.isLayoutSuccessor(Exit) || !MBB.sameSection(Exit)) {
      unsigned Opc = Branch->getOpcode() == Z80::JRCC     ? Z80::JR
                     : Branch->getOpcode() == Z80::JP16CC ? Z80::JP16
                                                          : Z80::JP24;
      BuildMI(MBB, Branch, Branch->getDebugLoc(), TII.get(Opc))
          .add(Branch->getOperand(0));
    }
    Back->eraseFromParent();
  }
  Branch->eraseFromParent();
  I->eraseFromParent();
  if (Test) {
    Test->eraseFromParent();
    Copy->eraseFromParent();
  }
  return true;
}

static bool isCountdown(const MachineInstr &MI) {
  // A relative NZ branch following a countdown can become DJNZ once
  // the final displacement is known.
  if (MI.getOperand(1).getImm() == Z80::COND_NZ) {
    auto *Prev = MI.getPrevNode();
    if (Prev && Prev->getOpcode() == Z80::DEC8r &&
        Prev->getOperand(0).getReg() == Z80::B)
      return true;
    if (Prev && Prev->getOpcode() == Z80::OR8aa) {
      auto *Load = Prev->getPrevNode();
      if (Load && Load->getOpcode() == Z80::LD8gg &&
          Load->getOperand(1).getReg() == Z80::B)
        return true;
    }
  }
  return false;
}

// Frame lowering has already emitted all restores. Only a bare return can
// execute directly on the branch edge without skipping any of them.
static bool foldConditionalReturns(MachineFunction &MF, const Z80InstrInfo &TII,
                                   const Z80::Timing &Time) {
  SmallVector<MachineBasicBlock *, 4> Dead;
  bool Changed = false;
  for (auto &BB : MF) {
    if (BB.succ_size() != 2 || BB.isEHPad() || BB.empty())
      continue;
    auto Br = BB.getFirstTerminator();
    if (Br == BB.end() || Br->getOpcode() != Z80::JQCC || Br->isBundled() ||
        Br->getNumOperands() != 3 || !Br->getOperand(0).isMBB() ||
        std::next(Br) != BB.end() || isCountdown(*Br))
      continue;
    auto *Target = Br->getOperand(0).getMBB();
    auto *Next = BB.getNextNode();
    if (!Next || !BB.isSuccessor(Next) || !BB.isSuccessor(Target) ||
        Target == Next)
      continue;
    auto IsReturn = [](MachineBasicBlock *Exit) {
      return Exit->size() == 1 && Exit->front().getOpcode() == Z80::RET16 &&
             !Exit->front().isBundled() && Exit->succ_empty() &&
             !Exit->isEHPad() && !Exit->hasAddressTaken() &&
             !Exit->isInlineAsmBrIndirectTarget() && !Exit->isBeginSection() &&
             !Exit->isEndSection();
    };
    bool Invert = !IsReturn(Target);
    auto *Exit = Invert ? Next : Target;
    if (!IsReturn(Exit) || Exit == &MF.front() || !BB.sameSection(Exit))
      continue;
    bool Drop = Exit->pred_size() == 1;
    bool Jump = Invert && !(Drop && Next->getNextNode() == Target);
    if (Jump && MF.getFunction().hasOptSize())
      continue;
    auto CC = Z80::CondCode(Br->getOperand(1).getImm());
    double Taken = Time.probability(BB, *Target);
    double Return = Invert ? 1 - Taken : Taken;
    // A jump after RET cc adds an instruction to each continuing iteration.
    if (Jump && Target->getNumber() <= BB.getNumber() && Return <= 0.5)
      continue;
    double Branch = Time.conditionalJump(Taken);
    if (CC <= Z80::LAST_SIMPLE_COND)
      Branch = std::min(Branch, Time.conditional(Z80::JRCC, Taken));
    double Old = Branch + Return * Time.cycles(Z80::RET16);
    double New = Time.conditional(Z80::RET16CC, Return) +
                 (Jump ? Taken * Time.cycles(Z80::JR) : 0);
    if (New >= Old)
      continue;
    auto Ret = BuildMI(BB, Br, Br->getDebugLoc(), TII.get(Z80::RET16CC))
                   .addImm(Invert ? Z80::GetOppositeBranchCondition(CC) : CC);
    for (const MachineOperand &MO : Exit->front().implicit_operands())
      if (!MO.isReg() || MO.getReg() != Z80::SPS)
        Ret.add(MO);
    if (Jump)
      BuildMI(BB, Br, Br->getDebugLoc(), TII.get(Z80::JQ)).addMBB(Target);
    Br->eraseFromParent();
    BB.removeSuccessor(Exit, true);
    if (Drop)
      Dead.push_back(Exit);
    Changed = true;
  }
  for (auto *Exit : Dead)
    Exit->eraseFromParent();
  if (!Dead.empty())
    MF.RenumberBlocks();
  return Changed;
}

static bool movableBlock(const MachineBasicBlock &BB) {
  return !BB.isEHPad() && !BB.hasAddressTaken() &&
         !BB.isMachineBlockAddressTaken() && !BB.hasLabelMustBeEmitted() &&
         !BB.isBeginSection() && !BB.isEndSection() &&
         BB.getAlignment() == Align(1);
}

// Bound the displacement of branches across the reordered blocks even if
// every other branch in the span needs its long encoding.
static bool fitsShortBranches(MachineBasicBlock *First, MachineBasicBlock *Last,
                              const Z80InstrInfo &TII) {
  unsigned Size = 0;
  for (auto *BB = First; BB && Size <= 127; BB = BB->getNextNode()) {
    if (BB->getAlignment() != Align(1) || !First->sameSection(BB))
      return false;
    for (auto &MI : *BB) {
      if (MI.isInlineAsm() || MI.isBundled())
        return false;
      if (MI.isCFIInstruction()) {
        unsigned Index = MI.getOperand(0).getCFIIndex();
        auto Op = BB->getParent()->getFrameInstructions()[Index].getOperation();
        if (BB->getNextNode() || Op == MCCFIInstruction::OpRememberState ||
            Op == MCCFIInstruction::OpRestoreState)
          return false;
      }
      if (MI.isMetaInstruction())
        continue;
      if (MI.getOpcode() == Z80::JQ || MI.getOpcode() == Z80::JQCC)
        Size += BB->getParent()->getSubtarget<Z80Subtarget>().is24Bit() ? 4 : 3;
      else if (MI.isPseudo())
        Size += TII.getEmissionPseudoSize(MI).value_or(128);
      else
        Size += TII.getInstSizeInBytes(MI);
    }
    if (BB == Last)
      return Size <= 127;
  }
  return false;
}

static bool canFollowReturn(MachineBasicBlock &End) {
  return !End.getNextNode() && End.isReturnBlock() &&
         End.getLastNonDebugInstr()->isBarrier() && !End.isEHPad() &&
         !End.isEndSection();
}

static void movePastReturn(MachineBasicBlock *Cold, MachineBasicBlock *End,
                           const Z80InstrInfo &TII) {
  auto &MF = *End->getParent();
  Cold->moveAfter(End);
  if (llvm::any_of(
          *End, [](const MachineInstr &MI) { return MI.isCFIInstruction(); })) {
    // The cold block runs with the frame intact, even though the
    // preceding block has already described its epilogue.
    BuildMI(*End, End->begin(), DebugLoc(),
            TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(
            MF.addFrameInst(MCCFIInstruction::createRememberState(nullptr)));
    BuildMI(*Cold, Cold->begin(), DebugLoc(),
            TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(
            MF.addFrameInst(MCCFIInstruction::createRestoreState(nullptr)));
  }
}

// Let the main path fall into the epilogue when the intervening block
// branches back to its predecessor.
static bool removeExitJump(MachineFunction &MF, const Z80InstrInfo &TII) {
  if (MF.empty() || !canFollowReturn(MF.back()))
    return false;
  auto *End = &MF.back();
  auto *Tail = End->getPrevNode();
  if (!Tail || !movableBlock(*Tail) || Tail->pred_size() != 1 ||
      Tail->empty() ||
      (Tail->back().getOpcode() != Z80::JQ &&
       Tail->back().getOpcode() != Z80::JQCC))
    return false;
  auto *Prev = Tail->getPrevNode();
  if (!Prev || !Tail->isSuccessor(Prev) || Prev->empty() ||
      !Tail->back().getOperand(0).isMBB() ||
      Tail->back().getOperand(0).getMBB() != Prev ||
      Prev->back().getOpcode() != Z80::JQ ||
      !Prev->back().getOperand(0).isMBB() ||
      Prev->back().getOperand(0).getMBB() != End)
    return false;
  auto *From = *Tail->pred_begin();
  if (From == End || From == Tail || !fitsShortBranches(From, End, TII))
    return false;
  if (Tail->back().getOpcode() == Z80::JQCC) {
    // The jump moves to the other exit. Count only paths known to reach
    // Prev when bounding the frequency of its current exit.
    if (!Tail->isSuccessor(End) || !Tail->hasSuccessorProbabilities() ||
        !From->hasSuccessorProbabilities() ||
        !Prev->hasSuccessorProbabilities())
      return false;
    double Reach = 0;
    for (auto *Succ : From->successors())
      if (Succ == Prev || (Succ->succ_size() == 1 && Succ->isSuccessor(Prev)))
        Reach += Z80::Timing::probability(*From, *Succ);
    if (Reach * Z80::Timing::probability(*Prev, *End) <=
        Z80::Timing::probability(*From, *Tail) *
            Z80::Timing::probability(*Tail, *End))
      return false;
    Tail->splice(Tail->end(), Prev, Prev->back().getIterator());
  } else {
    Prev->back().eraseFromParent();
  }
  movePastReturn(Tail, End, TII);
  MF.RenumberBlocks();
  return true;
}

static bool favorFrequentFallthrough(MachineFunction &MF,
                                     const Z80InstrInfo &TII,
                                     const Z80::Timing &Time) {
  bool Changed = false;
  for (auto &Head : MF) {
    if (Head.succ_size() != 2 || !Head.hasSuccessorProbabilities())
      continue;
    auto Br = Head.getFirstTerminator();
    if (Br == Head.end() || Br->getOpcode() != Z80::JQCC ||
        std::next(Br) != Head.end() || !Br->getOperand(0).isMBB() ||
        isCountdown(*Br))
      continue;
    auto *Hot = Head.getNextNode();
    auto *Cold = Br->getOperand(0).getMBB();
    if (!Hot || Hot->getNextNode() != Cold || !Head.isSuccessor(Hot) ||
        !Head.isSuccessor(Cold) || Hot->pred_size() != 1 ||
        Cold->pred_size() != 1)
      continue;
    auto *Join = Cold->getNextNode();
    if (!Join || !Hot->isSuccessor(Join) || !Cold->isSuccessor(Join) ||
        !Head.sameSection(Hot) || !Head.sameSection(Cold) ||
        !Head.sameSection(Join))
      continue;
    auto Jump = Hot->getFirstTerminator();
    if (Jump == Hot->end())
      continue;
    bool HotExit = Jump->getOpcode() == Z80::JQCC;
    if (HotExit && Hot->succ_size() == 2 && Jump->getOperand(0).isMBB() &&
        canFollowReturn(*Jump->getOperand(0).getMBB()) &&
        Hot->hasSuccessorProbabilities())
      ++Jump;
    else if (Hot->succ_size() != 1)
      continue;
    if (Jump == Hot->end() || Jump->getOpcode() != Z80::JQ ||
        std::next(Jump) != Hot->end() || !Jump->getOperand(0).isMBB() ||
        Jump->getOperand(0).getMBB() != Join)
      continue;
    double P = Time.probability(Head, *Hot);
    double Continue = 1;
    auto Test = Cold->getFirstTerminator();
    bool SideExit = Test != Cold->end();
    auto *End = HotExit ? &MF.back() : Join;
    if (SideExit) {
      if (Test->getOpcode() != Z80::JQCC || std::next(Test) != Cold->end() ||
          !Test->getOperand(0).isMBB() || Cold->succ_size() != 2 ||
          !Cold->hasSuccessorProbabilities() || isCountdown(*Test))
        continue;
      End = Test->getOperand(0).getMBB();
      if (!canFollowReturn(*End) || !Cold->sameSection(End))
        continue;
      Continue = Time.probability(*Cold, *Join);
    } else if (Cold->succ_size() != 1)
      continue;

    // Swapping two arms reverses the entry test. Moving an arm past
    // its exit instead reverses that arm's test and keeps both edges
    // on the hot path as fallthroughs.
    auto &Reverse = SideExit ? *Test : *Br;
    auto CC = Z80::CondCode(Reverse.getOperand(1).getImm());
    auto BranchCost = [&](double Taken) {
      double Absolute = Time.conditionalJump(Taken);
      if (CC > Z80::CondCode::LAST_SIMPLE_COND)
        return Absolute;
      double Relative = Time.conditional(Z80::JRCC, Taken);
      return MF.getFunction().hasOptSize() ? Relative
                                           : std::min(Absolute, Relative);
    };
    // Without a measured profile, require the eliminated jumps to cover
    // even the full taken-branch penalty at the head of the diamond.
    double Taken = SideExit ? 1 - Continue : 1 - P;
    double Penalty = MF.getFunction().hasProfileData()
                         ? BranchCost(1 - Taken) - BranchCost(Taken)
                         : BranchCost(1) - BranchCost(0);
    double Extra = SideExit ? (1 - P) * Penalty : Penalty;
    double Saved = HotExit ? P * Time.probability(*Hot, *Join) : P;
    double Jumps = Saved - (1 - P) * (SideExit ? Taken : 1);
    if (Jumps * Time.cycles(Z80::JR) <= Extra)
      continue;

    bool AfterReturn = HotExit || SideExit || canFollowReturn(*Join);
    if (!movableBlock(*Hot) || !movableBlock(*Cold) ||
        Join->getAlignment() != Align(1) ||
        !fitsShortBranches(Hot, AfterReturn ? End : Cold, TII))
      continue;
    if (SideExit || !AfterReturn)
      Reverse.getOperand(1).setImm(Z80::GetOppositeBranchCondition(CC));
    Cold->splice(Cold->end(), Hot, Jump);
    if (SideExit) {
      Test->getOperand(0).setMBB(Join);
      Jump->getOperand(0).setMBB(End);
    }
    if (AfterReturn)
      movePastReturn(Cold, End, TII);
    else {
      Br->getOperand(0).setMBB(Hot);
      Cold->moveBefore(Hot);
    }
    Changed = true;
  }
  if (Changed)
    MF.RenumberBlocks();
  return Changed;
}

bool Z80BranchSelector::runOnMachineFunction(MachineFunction &MF) {
  bool Changed = false;
  auto &STI = MF.getSubtarget<Z80Subtarget>();
  auto &TII = *STI.getInstrInfo();

  // ld[.il] (0).bc
  const BranchTracker::Offset LongestInstructionSize =
      4 + STI.hasEZ80Ops() + STI.is24Bit();
  const Range<BranchTracker::Offset> BranchSize = {2, 3 + STI.is24Bit()};
  const auto makeBranchRelative = [&](MachineInstr &Branch) {
    unsigned BranchOpc = Branch.getOpcode();
    assert(BranchOpc == Z80::JQ || BranchOpc == Z80::JQCC);
    Branch.setDesc(TII.get(BranchOpc == Z80::JQ ? Z80::JR : Z80::JRCC));
    Changed = true;
  };
  const auto makeBranchAbsolute = [&](MachineInstr &Branch) {
    unsigned BranchOpc = Branch.getOpcode();
    assert(BranchOpc == Z80::JQ || BranchOpc == Z80::JQCC);
    Branch.setDesc(TII.get(BranchOpc == Z80::JQ
                               ? STI.is24Bit() ? Z80::JP24 : Z80::JP16
                           : STI.is24Bit() ? Z80::JP24CC
                                           : Z80::JP16CC));
    Changed = true;
  };

  if (MF.getProperties().hasTracksLiveness())
    for (auto &MBB : MF)
      Changed |= foldGuardedSubtract(MBB, TII, *STI.getRegisterInfo());
  Z80::Timing Time(STI);
  bool UseTiming = STI.enableMachineScheduler() && Time.available() &&
                   !MF.getFunction().hasOptNone();
  if (UseTiming && STI.is16Bit() && MF.getProperties().hasTracksLiveness())
    Changed |= foldConditionalReturns(MF, TII, Time);
  if (UseTiming) {
    Changed |= favorFrequentFallthrough(MF, TII, Time);
    Changed |= removeExitJump(MF, TII);
  }
  BranchTracker Tracker(MF);
  bool PreferSpeed = UseTiming && !MF.getFunction().hasOptSize();
  auto PreferAbsolute = [&](MachineInstr &MI) {
    if (!PreferSpeed || !MI.getOperand(0).isMBB())
      return false;
    auto &BB = *MI.getParent();
    auto *Target = MI.getOperand(0).getMBB();
    if (BB.succ_size() != 2 || !BB.hasSuccessorProbabilities() ||
        !BB.isSuccessor(Target) || &*BB.getFirstTerminator() != &MI)
      return false;
    double Taken = Time.probability(BB, *Target);
    return !isCountdown(MI) &&
           Time.conditional(Z80::JRCC, Taken) > Time.conditionalJump(Taken);
  };

  // Phase 1: Collect all basic blocks and branches in reverse.
  LLVM_DEBUG(dbgs() << MF.getName() << ":\n");
  for (MachineBasicBlock &MBB : reverse(MF)) {
    for (MachineInstr &MI : reverse(MBB)) {
      switch (MI.getOpcode()) {
      case Z80::JQCC:
        if (Z80::CondCode(MI.getOperand(1).getImm()) >
                Z80::CondCode::LAST_SIMPLE_COND ||
            PreferAbsolute(MI)) {
          makeBranchAbsolute(MI);
          break;
        }
        LLVM_FALLTHROUGH;
      case Z80::JQ:
        if (!MI.getOperand(0).isMBB() ||
            !MBB.sameSection(MI.getOperand(0).getMBB())) {
          makeBranchAbsolute(MI);
          break;
        }
        if (auto Displacement = Tracker.getBranchDisplacementIfAdded(MI)) {
          if (isInt<8>(Displacement->Max)) {
            makeBranchRelative(MI);
            break;
          }
          if (!isInt<8>(Displacement->Min)) {
            makeBranchAbsolute(MI);
            break;
          }
        }
        Tracker.addBranch(MI);
        Tracker.advance(BranchSize);
        LLVM_DEBUG(dbgs() << Tracker.current(); MI.dump());
        continue;
      }
      if (MI.isPseudo())
        switch (MI.getOpcode()) {
        case TargetOpcode::INLINEASM:
        case TargetOpcode::INLINEASM_BR: {
          bool BeginningOfLine = true;
          BranchTracker::Offset Lines = 0;
          for (const char *C = MI.getOperand(0).getSymbolName(); *C != '\0';
               ++C)
            switch (*C) {
            default:
              Lines += BeginningOfLine;
              LLVM_FALLTHROUGH;
            case ';':
              BeginningOfLine = false;
              break;
            case '\n':
            case '\r':
              BeginningOfLine = true;
              break;
            case '\f':
            case '\t':
            case '\v':
            case ' ':
              break;
            }
          Tracker.advance(Lines * LongestInstructionSize);
          break;
        }
        default:
          if (auto Size = TII.getEmissionPseudoSize(MI))
            Tracker.advance(*Size);
          else {
            // Unknown expansions retain the conservative displacement bound.
            Tracker.advance(128);
            LLVM_DEBUG(dbgs() << "(Unknown Instruction) ");
          }
          break;
        }
      else
        Tracker.advance(TII.getInstSizeInBytes(MI));
      LLVM_DEBUG(dbgs() << Tracker.current(); MI.dump());
    }
    LLVM_DEBUG(dbgs() << printMBBReference(MBB) << ":\n");
    Tracker.addTarget(MBB);
    // Shortening earlier instructions can increase the padding before this
    // block. Bound it independently of the tentative branch encodings.
    uint64_t Padding = MBB.getAlignment().value() - 1;
    if (unsigned Max = MBB.getMaxBytesForAlignment())
      Padding = std::min<uint64_t>(Padding, Max);
    if (Padding)
      Tracker.advance(std::min<uint64_t>(Padding, 1u << 8));
  }
  Tracker.freeze();
  LLVM_DEBUG(dbgs() << '\n'; Tracker.dump());

  // Phase 2: Select definite relative and required absolute branches.
  SmallVector<BranchTracker::size_type> Queue;
  const auto selectBranch = [&,
                             BranchSize](BranchTracker::size_type BranchIdx) {
    MachineInstr *&Branch = Tracker[BranchIdx];
    auto Displacement = Tracker.getBranchDisplacement(BranchIdx);
    LLVM_DEBUG(dbgs() << Displacement; Branch->dump());
    if (isInt<8>(Displacement.Max)) {
      makeBranchRelative(*Branch);
      Tracker.adjustBranchSize(BranchIdx, {0, -BranchSize.delta()});
      Branch = nullptr;
      LLVM_DEBUG(dbgs() << ".. Making relative\n"; Tracker.dump());
    } else if (!isInt<8>(Displacement.Min)) {
      makeBranchAbsolute(*Branch);
      Tracker.adjustBranchSize(BranchIdx, {BranchSize.delta(), 0});
      Branch = nullptr;
      LLVM_DEBUG(dbgs() << ".. Making absolute\n"; Tracker.dump());
      Queue.push_back(BranchIdx);
    }
  };
  for (BranchTracker::size_type MaxBranchIdx = 0, BranchCount = Tracker.size();
       MaxBranchIdx != BranchCount; ++MaxBranchIdx) {
    selectBranch(MaxBranchIdx);
    while (!Queue.empty()) {
      auto BranchIdx = Queue.pop_back_val();
      for (auto Idx = BranchIdx;
           Idx != MaxBranchIdx &&
           isInt<8>(Tracker.getBranchToBranchOffset(++Idx, BranchIdx).Min -
                    BranchSize.delta());)
        if (Tracker[Idx])
          selectBranch(Idx);
      for (auto Idx = BranchIdx;
           Idx &&
           isInt<8>(Tracker.getBranchToBranchOffset(--Idx, BranchIdx).Min -
                    BranchSize.delta());)
        if (Tracker[Idx])
          selectBranch(Idx);
    }
  }

  // Phase 3: All of the remaining ambiguous branches can now be made relative.
  for (BranchTracker::size_type BranchIdx = 0, BranchCount = Tracker.size();
       BranchIdx != BranchCount; ++BranchIdx)
    if (MachineInstr *Branch = Tracker[BranchIdx])
      makeBranchRelative(*Branch);

  Tracker.done();
  if (MF.getRegInfo().tracksLiveness())
    for (MachineBasicBlock &MBB : MF)
      Changed |= foldCountedBranch(MBB, TII, *STI.getRegisterInfo());
  return Changed;
}

char Z80BranchSelector::ID = 0;
INITIALIZE_PASS(Z80BranchSelector, DEBUG_TYPE, "Z80 Branch Selector", false,
                false)

/// createZ80BranchSelectionPass - returns an instance fo the Branch Selection
/// Pass
FunctionPass *llvm::createZ80BranchSelectorPass() {
  return new Z80BranchSelector();
}
