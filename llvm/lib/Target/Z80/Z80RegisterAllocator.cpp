//===- Z80RegisterAllocator.cpp - Z80 allocation ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// Allocate overlapping Z80 byte, pair, index and alternate registers using
/// instruction costs. Bounded searches coordinate placements before ranges are
/// split or spilled. SplitEditor and InlineSpiller maintain liveness and handle
/// rematerialization and stack slots.
///
//===----------------------------------------------------------------------===//

#include "../../CodeGen/RegAllocBase.h"
#include "../../CodeGen/SplitKit.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "Z80Timing.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/CodeGen/CalcSpillWeights.h"
#include "llvm/CodeGen/LiveDebugVariables.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/LiveRangeEdit.h"
#include "llvm/CodeGen/LiveRegMatrix.h"
#include "llvm/CodeGen/LiveStacks.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/CodeGen/RegAllocRegistry.h"
#include "llvm/CodeGen/Spiller.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/CodeGen/VirtRegMap.h"
#include "llvm/IR/Function.h"
#include "llvm/InitializePasses.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Target/TargetMachine.h"
#include <algorithm>
#include <array>
#include <limits>
#include <queue>
#include <tuple>

using namespace llvm;

static cl::opt<bool> IndexLoopRegions(
    "z80-index-loop-regions", cl::Hidden, cl::init(true),
    cl::desc("Use primary pairs in profitable cursor loops"));

#define DEBUG_TYPE "z80-regalloc"
STATISTIC(NumReassigned, "Number of Z80 virtual registers reassigned");
STATISTIC(NumExactRegions, "Number of Z80 allocation regions solved exactly");
STATISTIC(NumSplits, "Number of Z80 live ranges split");
STATISTIC(NumSpills, "Number of Z80 live ranges sent to the spiller");

static cl::opt<unsigned> RepairBudget(
    "z80-repair-budget", cl::Hidden, cl::init(512),
    cl::desc("Maximum Z80 allocation search states per local repair"));

static cl::opt<unsigned>
    SearchBudget("z80-regalloc-search-budget", cl::Hidden, cl::init(65536),
                 cl::desc("Maximum Z80 allocation search states per function"));

static RegisterRegAlloc Z80RegAlloc("z80", "Z80 cost-directed allocator",
                                    createZ80RegisterAllocator);
namespace {
bool isIndex(MCRegister Reg) {
  return Z80::I8RegClass.contains(Reg) || Z80::I16RegClass.contains(Reg) ||
         Z80::I24RegClass.contains(Reg);
}

// Include multi-instruction transfers in placement costs. Z80 timings are in
// T-states, with index prefixes adding four. LEA is available only on eZ80.
unsigned copyCost(MCRegister Dst, MCRegister Src, bool KillSrc,
                  const Z80Subtarget &ST, bool OptSize, bool ForSpeed = false) {
  if (Dst == Src)
    return 0;
  bool Bytes = (OptSize && !ForSpeed) || ST.hasEZ80Ops();
  bool DstAltByte = Z80::ALT8RegClass.contains(Dst);
  bool SrcAltByte = Z80::ALT8RegClass.contains(Src);
  if (DstAltByte != SrcAltByte) {
    MCRegister Main = DstAltByte ? Src : Dst;
    MCRegister Alt = DstAltByte ? Dst : Src;
    if (Alt != Z80::A_ALT) {
      if (Main == Z80::A)
        return Bytes ? 3 : 12;
      unsigned Prefix = isIndex(Main);
      return Bytes ? 6 + Prefix : 37 + 4 * Prefix;
    }
  }
  if (Z80::ALT16RegClass.contains(Dst) || Z80::ALT16RegClass.contains(Src)) {
    if (Z80::ALT16RegClass.contains(Dst, Src))
      return Bytes ? 4 : 16;
    unsigned Prefix = isIndex(Dst) || isIndex(Src);
    return Bytes ? 4 + Prefix : 29 + 4 * Prefix;
  }
  if (Z80::R8RegClass.contains(Dst, Src)) {
    if (Z80::G8RegClass.contains(Dst, Src))
      return Bytes ? 1 : 4;
    if (Z80::I8RegClass.contains(Dst, Src))
      return Z80::X8RegClass.contains(Dst, Src) ||
                     Z80::Y8RegClass.contains(Dst, Src)
                 ? (Bytes ? 2 : 8)
                 : (Bytes ? 6 : 37); // PUSH AF; LD A,src; LD dst,A; POP AF.
    if (Dst == Z80::H || Dst == Z80::L || Src == Z80::H || Src == Z80::L)
      return Bytes ? 4 : 16; // EX DE,HL; LD index-half,byte; EX DE,HL.
    return Bytes ? 2 : 8;
  }

  bool Is24 = Z80::R24RegClass.contains(Dst, Src);
  if (Is24 || Z80::R16RegClass.contains(Dst, Src)) {
    if (Is24 == ST.is24Bit()) {
      MCRegister DE = Is24 ? Z80::UDE : Z80::DE;
      MCRegister HL = Is24 ? Z80::UHL : Z80::HL;
      if (KillSrc && ((Dst == DE && Src == HL) || (Dst == HL && Src == DE)))
        return Bytes ? 1 : 4;
      if (ST.hasEZ80Ops() && isIndex(Src))
        return 3; // LEA dst,index+0.
      unsigned Indices = unsigned(isIndex(Dst)) + unsigned(isIndex(Src));
      if (Is24 || Indices == 2 || (Indices == 1 && OptSize) ||
          (Indices && !ST.hasIndexHalfRegs()))
        return Bytes ? 2 + Indices : 21 + 4 * Indices; // PUSH src; POP dst.
      // The two byte copies share their surrounding EX DE,HL instructions:
      // EX; LD index-low,E; LD index-high,D; EX (or the reverse direction).
      if (Indices == 1 && (Dst == HL || Src == HL))
        return Bytes ? 6 : 24;
    }
    const auto &TRI = *ST.getRegisterInfo();
    return copyCost(TRI.getSubReg(Dst, Z80::sub_low),
                    TRI.getSubReg(Src, Z80::sub_low), false, ST, OptSize,
                    ForSpeed) +
           copyCost(TRI.getSubReg(Dst, Z80::sub_high),
                    TRI.getSubReg(Src, Z80::sub_high), false, ST, OptSize,
                    ForSpeed);
  }
  // Special-register transfers use a conservative nonzero cost so eliminating
  // a copy remains preferable.
  return Bytes ? 4 : 16;
}

// Stack-access costs include scratch-register preservation as well as index
// prefixes. For example, loading an index pair saves HL, exchanges it with the
// stack and pops the result. Charge the full expansion when comparing
// placements.
unsigned extraAccessCost(const MachineInstr &MI, unsigned Operand, MCRegister P,
                         bool Bytes) {
  unsigned Opc = MI.getOpcode();
  // A short backedge can fold the decrement into DJNZ only with B.
  if (Opc == Z80::DEC8r && Operand == 0 && P != Z80::B) {
    const auto &MBB = *MI.getParent();
    auto Next = std::next(MI.getIterator());
    if (Next != MBB.end() && Next->getOpcode() == Z80::JQCC &&
        Next->getOperand(0).isMBB() && Next->getOperand(0).getMBB() == &MBB &&
        Next->getOperand(1).getImm() == Z80::COND_NZ) {
      // Saving B across a call costs more than the folded decrement.
      // A preserved counter can stay in B through the entire iteration.
      const auto &ST = MI.getMF()->getSubtarget<Z80Subtarget>();
      if (llvm::any_of(MBB, [&](const MachineInstr &I) {
            return I.modifiesRegister(Z80::B, ST.getRegisterInfo());
          }))
        return 0;
      if (Bytes)
        return 1;
      Z80::Timing Time(ST);
      if (Time.available()) {
        unsigned Separate = Time.cycles(MI) + Time.cycles(Z80::JRCC);
        unsigned Combined = Time.cycles(Z80::DJNZ);
        return Separate > Combined ? Separate - Combined : 0;
      }
    }
  }
  if (Operand == 0 && P != Z80::A &&
      (Opc == Z80::SLA8g || Opc == Z80::RLC8g || Opc == Z80::RRC8g ||
       Opc == Z80::RL8g || Opc == Z80::RR8g)) {
    // With dead result flags, A uses an unprefixed shift or rotate. Price
    // this before placement so eliminating copies does not hide the saving
    // from several accumulator operations in a row.
    const MachineOperand *Flags = MI.findRegisterDefOperand(Z80::F, nullptr);
    if (Flags && Flags->isDead())
      return Bytes ? 1 : 4;
  }
  if (Z80::ALT16RegClass.contains(P) &&
      MI.getMF()->getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion()) {
    if (Opc == Z80::BANK_LD16rm || Opc == Z80::BANK_LD16mr)
      return P == Z80::HL_ALT ? 0 : (Bytes ? 1 : 4);
    return 0;
  }
  if (Opc == Z80::LD8_POST16 || Opc == Z80::LD8A_POST16 ||
      Opc == Z80::BANK_LD8A_POST16) {
    if (Operand == 1)
      return 0;
    if (Operand == 2) {
      if (Z80::ALT16RegClass.contains(P))
        return Bytes ? 2 : 8;
      if (isIndex(P))
        return Bytes ? 2 : 12;
    }
  }
  if ((Opc == Z80::LD8_ADJ && Operand == 1) ||
      ((Opc == Z80::ST8_ADJ || Opc == Z80::ALU8_ADJ) && Operand == 0))
    return isIndex(P) ? (Bytes ? 1 : 8) : (Bytes ? 2 : 12);
  // HL needs no prefix for an absolute word transfer. BC and DE use ED.
  // The common index charge already covers the IX and IY prefixes.
  if (Opc == Z80::LD16rm || Opc == Z80::LD16mr || Opc == Z80::BANK_LD16rm ||
      Opc == Z80::BANK_LD16mr) {
    if (Z80::ALT16RegClass.contains(P))
      return P == Z80::HL_ALT ? (Bytes ? 2 : 8) : (Bytes ? 3 : 12);
    return P == Z80::BC || P == Z80::DE ? (Bytes ? 1 : 4) : 0;
  }
  if (Opc == Z80::BANK_LD8pg && Operand == 0) {
    if (Z80::ALT16RegClass.contains(P))
      return Bytes ? 3 : 12;
    if (P == Z80::BC || P == Z80::DE)
      return Bytes ? 1 : 4;
  }
  if (Z80::ALT16RegClass.contains(P)) {
    if (Opc == Z80::BANK_LD16ro || Opc == Z80::BANK_LD16or)
      return Bytes ? 6 : 50;
    if ((Opc == Z80::BANK_LD8ap && Operand == 1) ||
        ((Opc == Z80::BANK_LD8pa || Opc == Z80::BANK_LD16ri ||
          Opc == Z80::BANK_BIT8pb || Opc == Z80::BANK_LD8pi ||
          Opc == Z80::BANK_INC16 || Opc == Z80::BANK_DEC16 ||
          Opc == Z80::BANK_INCL16 || Opc == Z80::BANK_DECL16 ||
          Opc == Z80::BANK_SETH16) &&
         Operand == 0))
      return Bytes ? 2 : 8;
  }
  if (Opc == Z80::ADD16rr && Operand == 0) {
    if (P == Z80::DE)
      return Bytes ? 2 : 8;
    if (P == Z80::BC)
      return Bytes ? 6 : 37;
  }
  bool LoadPair = Opc == Z80::LD88ro || Opc == Z80::LD88rp ||
                  Opc == Z80::BANK_LD16ro;
  bool StorePair = Opc == Z80::LD88or || Opc == Z80::LD88pr ||
                   Opc == Z80::BANK_LD16or;
  // Include two transfers through A and a possible live-A save/restore.
  if (Opc == Z80::LD88pr && Operand == 0 &&
      (Z80::O16RegClass.contains(P) || Z80::O24RegClass.contains(P)))
    return Bytes ? 4 : 29;
  unsigned Last = MI.getNumExplicitOperands() - 1;
  if ((LoadPair && Operand == 0) || (StorePair && Operand == Last)) {
    if (Z80::I16RegClass.contains(P))
      return Bytes ? (LoadPair ? 3 : 5) : (LoadPair ? 40 : 61);
  }
  bool LoadByte = Opc == Z80::LD8ro || Opc == Z80::LD8rp ||
                  Opc == Z80::LD8_POST16;
  bool StoreByte = Opc == Z80::LD8or || Opc == Z80::LD8pr;
  if (((LoadByte && Operand == 0) || (StoreByte && Operand == Last)) &&
      Z80::I8RegClass.contains(P))
    return Bytes ? 3 : 25; // Save AF, transfer through A, restore AF.
  // The fused cursor definition and use share one address access.
  if ((Opc == Z80::LD8_POST16 || Opc == Z80::LD8A_POST16) && Operand == 1)
    return 0;
  // A zero-offset indexed byte access still encodes a displacement and takes
  // 19 T-states, versus 7 for (HL). The common prefix accounts for four.
  if ((MI.mayLoad() || MI.mayStore()) &&
      (Z80::I16RegClass.contains(P) || Z80::I24RegClass.contains(P)) &&
      !((LoadPair && Operand == 0) || (StorePair && Operand == Last)))
    return Bytes ? 1 : 8;
  return 0;
}

// The range occupying a particular unit must match LiveRegMatrix's lane-aware
// interpretation. Treating the whole interval as live in every byte would
// incorrectly forbid packing independently live high and low subregisters.
const LiveRange *unitRange(const LiveInterval &LI, LaneBitmask Mask) {
  if (!LI.hasSubRanges())
    return &LI;
  for (const auto &SR : LI.subranges())
    if ((SR.LaneMask & Mask).any())
      return &SR;
  return nullptr;
}

bool interferes(const LiveInterval &A, MCRegister RA, const LiveInterval &B,
                MCRegister RB, const TargetRegisterInfo &TRI) {
  if (!TRI.regsOverlap(RA, RB))
    return false;
  if (!A.hasSubRanges() && !B.hasSubRanges())
    return A.overlaps(B);
  for (MCRegUnitMaskIterator UA(RA, &TRI); UA.isValid(); ++UA)
    for (MCRegUnitMaskIterator UB(RB, &TRI); UB.isValid(); ++UB) {
      if ((*UA).first != (*UB).first)
        continue;
      const auto *LA = unitRange(A, (*UA).second);
      const auto *LB = unitRange(B, (*UB).second);
      if (LA && LB && LA->overlaps(*LB))
        return true;
    }
  return false;
}

/// Assign registers by instruction cost, repairing small groups of conflicting
/// ranges before splitting or spilling. Each split advances a range's stage to
/// ensure allocation terminates.
class Z80RegisterAllocator final : public MachineFunctionPass,
                                   public RegAllocBase,
                                   private LiveRangeEdit::Delegate {
  MachineFunction *MF = nullptr;
  const Z80Subtarget *ST = nullptr;
  MachineBlockFrequencyInfo *MBFI = nullptr;
  std::unique_ptr<Spiller> SpillerInstance;
  std::unique_ptr<SplitAnalysis> SA;
  std::unique_ptr<SplitEditor> SE;
  // A range can be split by block, then by instruction, then must spill.
  DenseMap<Register, unsigned> Stage;
  // Each blocked range with a legal placement gets one deferred attempt.
  DenseSet<Register> Deferred;
  // Retain equally cheap placements when spilling shortens an assigned range.
  DenseMap<Register, MCRegister> PreviousAssignments;
  SmallDenseSet<Register, 8> LoopCaches;
  std::priority_queue<std::tuple<unsigned, double, Register>> Queue;
  unsigned RemainingStates = 0;
  bool OptSize = false;
  unsigned ExchangeLatency = 0, CopyLatency = 0, AccessLatency = 0;
  // Transfer costs depend only on target mode, so the lazy table can be shared
  // by functions with the same mode. Stored costs are biased by one to reserve
  // zero for uncomputed entries.
  mutable std::array<uint8_t, 2 * Z80::NUM_TARGET_REGS * Z80::NUM_TARGET_REGS>
      CopyCosts{};
  unsigned CopyCostMode = ~0u;

  unsigned transferCost(MCRegister Dst, MCRegister Src, bool KillSrc,
                        bool ForSpeed = false) const {
    if (Dst == Src)
      return 0;
    // A byte exported through A shares the leaf's bank activation. The
    // joint bank-state objective charges exchanges at its actual boundary.
    if (Dst == Z80::A && Src != Z80::A_ALT &&
        Z80::ALT8RegClass.contains(Src) &&
        MF->getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion())
      return (OptSize && !ForSpeed) || ST->hasEZ80Ops() ? 1 : 4;
    if (ForSpeed)
      return copyCost(Dst, Src, KillSrc, *ST, OptSize, true);
    unsigned Index = (unsigned(KillSrc) * Z80::NUM_TARGET_REGS + Dst.id()) *
                         Z80::NUM_TARGET_REGS +
                     Src.id();
    uint8_t &Cost = CopyCosts[Index];
    if (!Cost) {
      unsigned Computed = copyCost(Dst, Src, KillSrc, *ST, OptSize);
      assert(Computed < std::numeric_limits<uint8_t>::max());
      Cost = 1 + Computed;
    }
    return Cost - 1;
  }

  void chooseAccumulatorInputs();

  bool LRE_CanEraseVirtReg(Register R) override {
    auto &LI = LIS->getInterval(R);
    if (VRM->hasPhys(R)) {
      Matrix->unassign(LI);
      return true;
    }
    LI.clear();
    return false;
  }
  void LRE_WillShrinkVirtReg(Register R) override {
    if (VRM->hasPhys(R)) {
      PreviousAssignments[R] = VRM->getPhys(R);
      auto &LI = LIS->getInterval(R);
      Matrix->unassign(LI);
      enqueue(&LI);
    }
  }
  Spiller &spiller() override { return *SpillerInstance; }
  void enqueueImpl(const LiveInterval *LI) override;
  const LiveInterval *dequeue() override {
    if (Queue.empty())
      return nullptr;
    Register R = std::get<2>(Queue.top());
    Queue.pop();
    return &LIS->getInterval(R);
  }
  double frequency(const MachineInstr &MI) const {
    return OptSize ? 1.0
                   : MBFI->getBlockFreqRelativeToEntryBlock(MI.getParent());
  }
  MCRegister resolve(const MachineOperand &MO, MCRegister R) const {
    return MO.getSubReg() ? TRI->getSubReg(R, MO.getSubReg()) : R;
  }
  SmallVector<MCRegister, 12> domain(
      Register R, const TargetRegisterClass *RC = nullptr) const {
    SmallVector<MCRegister, 12> Result;
    for (MCRegister P : RegClassInfo->getOrder(RC ? RC : MRI->getRegClass(R))) {
      if (!ST->hasIndexHalfRegs()) {
        if (Z80::I8RegClass.contains(P))
          continue;
        bool UsesHalf = false;
        if (isIndex(P))
          for (const auto &MO : MRI->reg_nodbg_operands(R))
            UsesHalf |=
                MO.getSubReg() && Z80::I8RegClass.contains(resolve(MO, P));
        if (UsesHalf)
          continue;
      }
      Result.push_back(P);
    }
    return Result;
  }
  void accessCosts(Register R,
                   SmallVectorImpl<std::pair<double, MCRegister>> &Candidates,
                   const MachineLoop *Loop = nullptr,
                   Register IgnoreCopiesTo = Register(),
                   bool ForSpeed = false) const;
  struct LoopPlacement {
    MCRegister Reg;
    double Saving;
    double TimeSaving;
  };
  SmallVector<LoopPlacement, 3>
  loopPlacements(const LiveInterval &LI, const MachineLoop &Loop,
                 MCRegister Original, ArrayRef<MCRegister> Choices) const;
  SmallVector<Register, 8> blockers(const LiveInterval &LI, MCRegister P);
  bool search(SmallVector<Register, 8> Regs, unsigned Budget,
              Register Incoming = Register(),
              bool PreservePrimaryPairs = false);
  bool rematBankCopies(const LiveInterval &LI);
  bool split(const LiveInterval &LI, SmallVectorImpl<Register> &NewRegs,
             bool MainBank = false, MCRegister IndexCandidate = MCRegister(),
             bool Refining = false);
  bool splitAroundCalls(const LiveInterval &LI,
                        SmallVectorImpl<Register> &NewRegs);
  bool relocateLoopBlockers(const LiveInterval &LI, MCRegister Original,
                            SmallVectorImpl<Register> &NewRegs);
  void refineIndexLoops();
  void refine();
  void refinePlacementRegions();
  void refineSpillAccesses();
  void refineSpillTransfers();
  void refineBankCursors();
  void reuseSpillValues();
  void coalesceCopies();
  MCRegister selectOrSplit(const LiveInterval &LI,
                           SmallVectorImpl<Register> &NewRegs) override;

public:
  static char ID;
  Z80RegisterAllocator() : MachineFunctionPass(ID) {
    initializeZ80RegisterAllocatorPass(*PassRegistry::getPassRegistry());
  }
  StringRef getPassName() const override { return "Z80 Register Allocator"; }
  void getAnalysisUsage(AnalysisUsage &AU) const override;
  MachineFunctionProperties getRequiredProperties() const override {
    return MachineFunctionProperties().setNoPHIs();
  }
  MachineFunctionProperties getClearedProperties() const override {
    return MachineFunctionProperties().setIsSSA();
  }
  void releaseMemory() override {
    SE.reset();
    SA.reset();
    SpillerInstance.reset();
    Stage.clear();
    Deferred.clear();
    PreviousAssignments.clear();
    LoopCaches.clear();
    Queue = {};
  }
  bool runOnMachineFunction(MachineFunction &MF) override;
};

void Z80RegisterAllocator::chooseAccumulatorInputs() {
  auto CanUseA = [&](const LiveInterval &LI) {
    return MRI->getRegClass(LI.reg())->contains(Z80::A) &&
           !Matrix->checkRegUnitInterference(LI, Z80::A) &&
           !Matrix->checkRegMaskInterference(LI, Z80::A);
  };
  auto PreviousCopy = [](MachineInstr &MI) -> MachineInstr * {
    auto *Prev = MI.getPrevNode();
    while (Prev && Prev->isDebugInstr())
      Prev = Prev->getPrevNode();
    if (!Prev || !Prev->isCopy() || Prev->isBundled() ||
        Prev->getNumOperands() != 2)
      return nullptr;
    return Prev;
  };

  for (MachineBasicBlock &MBB : *MF) {
    for (MachineInstr &MI : MBB) {
      switch (MI.getOpcode()) {
      case Z80::ADD8ar:
      case Z80::ADC8ar:
      case Z80::AND8ar:
      case Z80::OR8ar:
      case Z80::XOR8ar:
        break;
      default:
        continue;
      }

      auto *Input = PreviousCopy(MI);
      if (!Input || Input->getOperand(0).getReg() != Z80::A || MI.isBundled() ||
          MI.getNumOperands() != 1 + MI.getDesc().implicit_defs().size() +
                                     MI.getDesc().implicit_uses().size())
        continue;
      auto &LHS = Input->getOperand(1);
      auto &RHS = MI.getOperand(0);
      Register X = LHS.getReg(), Y = RHS.getReg();
      if (!X.isVirtual() || !Y.isVirtual() || X == Y || LHS.isUndef() ||
          RHS.isUndef() || RHS.getSubReg())
        continue;
      unsigned Sub = LHS.getSubReg();
      auto *RC = MRI->getRegClass(X);
      if (Sub ? TRI->getMatchingSuperRegClass(RC, &Z80::R8RegClass, Sub) != RC
              : !Z80::R8RegClass.hasSubClassEq(RC))
        continue;

      auto &Left = LIS->getInterval(X);
      auto &Right = LIS->getInterval(Y);
      SlotIndex Before = LIS->getInstructionIndex(*Input).getRegSlot();
      SlotIndex At = LIS->getInstructionIndex(MI).getRegSlot();
      auto *Src = Right.getSegmentContaining(Before);
      if (!Src || Right.hasSubRanges())
        continue;

      // A byte just saved from A is still available there even if its
      // saved copy has other uses. Otherwise the new accumulator input
      // must die here and fit in A up to the copy.
      auto *Capture = PreviousCopy(*Input);
      bool Captured = Capture && Capture->isFullCopy() &&
                      Capture->getOperand(0).getReg() == Y &&
                      Capture->getOperand(1).getReg() == Z80::A &&
                      !Capture->getOperand(1).isUndef();
      if (!Captured && (Src->end != At || (!Sub && CanUseA(Left))))
        continue;
      if (Src->end == At) {
        Src->end = Before;
        if (!Captured && !CanUseA(Right)) {
          Src->end = At;
          continue;
        }
      }

      // Only the two adjacent uses move. A word can stay live through
      // its other lane even when the selected byte dies at the copy.
      auto Extend = [&](LiveRange &LR) {
        auto *S = LR.getSegmentContaining(Before.getBaseIndex());
        if (S && S->end == Before)
          S->end = At;
      };
      Extend(Left);
      LaneBitmask Lanes =
          Sub ? TRI->getSubRegIndexLaneMask(Sub) : LaneBitmask::getAll();
      for (auto &SR : Left.subranges())
        if ((SR.LaneMask & Lanes).any())
          Extend(SR);
      LHS.setSubReg(0);
      LHS.setReg(Y);
      RHS.setReg(X);
      RHS.setSubReg(Sub);
      LHS.setIsKill(false);
      RHS.setIsKill(false);
      Matrix->invalidateVirtRegs();
    }
  }
}

// Allocate untouched ranges before deferred splits, prioritizing spill weight.
// Whole-interval placement counts can overvalue entry constraints that
// splitting removes. Check legal placements when dequeuing and break ties by
// virtual-register number for deterministic builds.
void Z80RegisterAllocator::enqueueImpl(const LiveInterval *LI) {
  // Optional loop caches use the space left by ordinary ranges. Allocating
  // them first can replace one repeated reload with another and add the
  // spill needed to preserve the displaced value.
  unsigned Priority = LoopCaches.contains(LI->reg()) ? 0
                      : Deferred.contains(LI->reg()) ? 1
                                                    : 2;
  Queue.emplace(Priority, LI->weight(), LI->reg());
}

// Price every legal placement in one walk over the interval's instructions.
// Copy domains, operands and block weights are shared across candidates, so
// their queries need only run once.
void Z80RegisterAllocator::accessCosts(
    Register R, SmallVectorImpl<std::pair<double, MCRegister>> &Candidates,
    const MachineLoop *Loop, Register IgnoreCopiesTo, bool ForSpeed) const {
  bool Bytes = (OptSize && !ForSpeed) || ST->hasEZ80Ops();
  for (const MachineInstr &MI : MRI->reg_nodbg_instructions(R)) {
    if ((Loop && !Loop->contains(MI.getParent())) ||
        MI.isImplicitDef() || MI.isKill())
      continue;
    if (IgnoreCopiesTo && MI.isCopy() && !MI.getOperand(0).getSubReg() &&
        !MI.getOperand(1).getSubReg() &&
        (MI.getOperand(0).getReg() == IgnoreCopiesTo ||
         MI.getOperand(1).getReg() == IgnoreCopiesTo))
      continue;
    double Weight = ForSpeed
                        ? MBFI->getBlockFreqRelativeToEntryBlock(MI.getParent())
                        : frequency(MI);
    if (MI.getOpcode() == Z80::BANK_ADD16) {
      const auto &D = MI.getOperand(0), &S = MI.getOperand(2);
      bool IsDst = D.getReg() == R, IsSrc = S.getReg() == R;
      SmallVector<MCRegister, 12> Other;
      if (!IsDst || !IsSrc) {
        Register V = (IsDst ? S : D).getReg();
        if (V.isPhysical())
          Other.push_back(V.asMCReg());
        else if (VRM->hasPhys(V))
          Other.push_back(VRM->getPhys(V));
        else
          Other = domain(V);
      }
      for (auto &[Cost, P] : Candidates) {
        unsigned C = std::numeric_limits<unsigned>::max();
        if (IsDst && IsSrc)
          C = Z80::bankAddCost(P, P, Bytes);
        else
          for (MCRegister O : Other)
            C = std::min(C,
                         Z80::bankAddCost(IsDst ? P : O, IsSrc ? P : O, Bytes));
        if (C != std::numeric_limits<unsigned>::max())
          Cost += Weight * C;
      }
      continue;
    }
    if (MI.isCopy() || MI.getOpcode() == Z80::BANK_KNOWN16) {
      const auto &D = MI.getOperand(0), &S = MI.getOperand(1);
      if (S.isUndef())
        continue;
      bool IsDst = D.getReg() == R, IsSrc = S.getReg() == R;
      SmallVector<MCRegister, 12> Other;
      if (!IsDst || !IsSrc) {
        const auto &MO = IsDst ? S : D;
        Register V = MO.getReg();
        if (V.isPhysical())
          Other.push_back(V.asMCReg());
        else if (VRM->hasPhys(V))
          Other.push_back(VRM->getPhys(V));
        else
          Other = domain(V);
        for (auto &P : Other)
          P = resolve(MO, P);
      }
      for (auto &[Cost, P] : Candidates) {
        unsigned C = std::numeric_limits<unsigned>::max();
        if (IsDst && IsSrc)
          C = transferCost(resolve(D, P), resolve(S, P), S.isKill(), ForSpeed);
        else
          for (MCRegister O : Other) {
            C = std::min(C, transferCost(IsDst ? resolve(D, P) : O,
                                         IsSrc ? resolve(S, P) : O, S.isKill(),
                                         ForSpeed));
            if (!C)
              break;
          }
        if (C != std::numeric_limits<unsigned>::max())
          Cost += Weight * C;
      }
      continue;
    }
    SmallVector<unsigned, 4> Operands;
    for (unsigned I = 0; I != MI.getNumExplicitOperands(); ++I) {
      const auto &MO = MI.getOperand(I);
      if (MO.isReg() && MO.getReg() == R)
        Operands.push_back(I);
    }
    for (auto &[Cost, P] : Candidates) {
      bool Index = false;
      unsigned Extra = 0;
      for (unsigned I : Operands) {
        MCRegister Resolved = resolve(MI.getOperand(I), P);
        Index |= isIndex(Resolved);
        Extra += extraAccessCost(MI, I, Resolved, Bytes);
      }
      unsigned C = Extra + (Index ? (Bytes ? 1 : 4) : 0);
      if (MI.getOpcode() == Z80::LD8r0 && P != Z80::A)
        C += Bytes ? 1 : 3;
      Cost += Weight * C;
    }
  }
}

SmallVector<Z80RegisterAllocator::LoopPlacement, 3>
Z80RegisterAllocator::loopPlacements(const LiveInterval &LI,
                                     const MachineLoop &Loop,
                                     MCRegister Original,
                                     ArrayRef<MCRegister> Choices) const {
  SmallVector<std::pair<double, MCRegister>, 4> Costs = {{0, Original}};
  for (MCRegister P : Choices)
    if (P != Original)
      Costs.emplace_back(0, P);
  if (Costs.size() == 1)
    return {};

  // A dedicated exit needs one copy even if several branches reach it.
  // On a shared exit the copy executes before the branch in each predecessor.
  SmallPtrSet<MachineBasicBlock *, 8> Exits;
  for (auto *MBB : Loop.blocks()) {
    if (!LI.liveAt(LIS->getMBBEndIdx(MBB).getPrevSlot()))
      continue;
    for (auto *Succ : MBB->successors()) {
      if (Loop.contains(Succ) || !LI.liveAt(LIS->getMBBStartIdx(Succ)))
        continue;
      bool Dedicated = llvm::all_of(Succ->predecessors(), [&](auto *Pred) {
        return Loop.contains(Pred);
      });
      Exits.insert(Dedicated ? Succ : MBB);
    }
  }
  auto Evaluate = [&](bool ForSpeed) {
    auto Weight = [&](const MachineBasicBlock *MBB) {
      return OptSize && !ForSpeed ? 1.0
                                  : MBFI->getBlockFreqRelativeToEntryBlock(MBB);
    };
    double Entry = Weight(Loop.getLoopPredecessor()), Exit = 0;
    for (auto *MBB : Exits)
      Exit += Weight(MBB);
    accessCosts(LI.reg(), Costs, &Loop, Register(), ForSpeed);
    for (auto &[Cost, P] : drop_begin(Costs))
      Cost = Costs.front().first - Cost -
             Entry * transferCost(P, Original, false, ForSpeed) -
             Exit * transferCost(Original, P, false, ForSpeed);
  };
  Evaluate(false);
  SmallVector<LoopPlacement, 3> Result;
  bool Tied = false;
  for (auto [Saving, P] : drop_begin(Costs)) {
    Result.push_back({P, Saving, 0});
    Tied |= Saving == 0;
  }
  if (OptSize && Tied) {
    for (auto &C : Costs)
      C.first = 0;
    Evaluate(true);
    for (unsigned I = 0; I != Result.size(); ++I)
      if (Result[I].Saving == 0)
        Result[I].TimeSaving = Costs[I + 1].first;
  }
  llvm::erase_if(Result, [](const LoopPlacement &P) {
    return P.Saving < 0 || (P.Saving == 0 && P.TimeSaving <= 0);
  });
  return Result;
}

SmallVector<Register, 8> Z80RegisterAllocator::blockers(const LiveInterval &LI,
                                                        MCRegister P) {
  SmallVector<Register, 8> Result;
  for (MCRegUnit U : TRI->regunits(P))
    for (const auto *Other : Matrix->query(LI, U).interferingVRegs())
      if (interferes(LI, P, *Other, VRM->getPhys(Other->reg()), *TRI))
        Result.push_back(Other->reg());
  llvm::sort(Result);
  Result.erase(std::unique(Result.begin(), Result.end()), Result.end());
  return Result;
}

// Search a bounded group of live ranges for a lower-cost assignment. Costs
// include instructions, bank transitions and shared callee saves. Incoming
// identifies the interval being allocated, if any. Failed searches preserve
// the existing assignments.
bool Z80RegisterAllocator::search(SmallVector<Register, 8> Regs,
                                  unsigned Budget, Register Incoming,
                                  bool PreservePrimaryPairs) {
  bool Pending = Incoming && !VRM->hasPhys(Incoming);
  bool PreferPrimary = Incoming && !Pending && isIndex(VRM->getPhys(Incoming));
  if (!RemainingStates || Regs.empty() || Regs.size() > 8)
    return false;
  Budget = std::min(Budget, RemainingStates);
  unsigned InitialBudget = Budget;
  struct Node {
    Register R;
    MCRegister Original;
    SmallVector<MCRegister, 12> Domain;
  };
  SmallVector<Node, 8> Nodes;
  SmallPtrSet<const MachineInstr *, 32> Seen;
  SmallVector<const MachineInstr *, 32> Instructions;
  for (Register R : Regs) {
    MCRegister Original = VRM->hasPhys(R) ? VRM->getPhys(R) : MCRegister();
    Nodes.push_back({R, Original, {}});
  }
  // Keep incumbent assignments in the matrix to preserve cached queries after
  // failed repairs. Domain queries exclude only conflicts outside the region
  // because the search checks internal interference.
  auto Available = [&](Register R, MCRegister P) {
    const auto &LI = LIS->getInterval(R);
    if (Matrix->checkRegMaskInterference(LI, P) ||
        Matrix->checkRegUnitInterference(LI, P))
      return false;
    for (MCRegUnitMaskIterator U(P, TRI); U.isValid(); ++U) {
      const auto *Range = unitRange(LI, (*U).second);
      if (!Range)
        continue;
      for (const auto *Other : Matrix->query(*Range, (*U).first).interferingVRegs())
        if (!llvm::is_contained(Regs, Other->reg()))
          return false;
    }
    return true;
  };
  for (auto &N : Nodes) {
    if (N.Original)
      N.Domain.push_back(N.Original);
    for (MCRegister P : domain(N.R))
      if (P != N.Original && Available(N.R, P) &&
          (!PreservePrimaryPairs || !Z80::G16RegClass.contains(N.Original) ||
           Z80::G16RegClass.contains(P)))
        N.Domain.push_back(P);
  }
  // Propagate forced placements before building the instruction objective.
  // A pinned range can make a repair impossible even when every individual
  // domain is nonempty. Removing those conflicts also exposes further pins.
  SmallVector<unsigned, 8> Pinned;
  for (unsigned I = 0; I != Nodes.size(); ++I)
    if (Nodes[I].Domain.size() == 1)
      Pinned.push_back(I);
  while (!Pinned.empty()) {
    unsigned I = Pinned.pop_back_val();
    if (Nodes[I].Domain.empty())
      continue;
    for (unsigned J = 0; J != Nodes.size(); ++J) {
      if (I == J)
        continue;
      auto &D = Nodes[J].Domain;
      unsigned OldSize = D.size();
      llvm::erase_if(D, [&](MCRegister P) {
        return interferes(LIS->getInterval(Nodes[I].R), Nodes[I].Domain[0],
                          LIS->getInterval(Nodes[J].R), P, *TRI);
      });
      if (OldSize > 1 && D.size() == 1)
        Pinned.push_back(J);
    }
  }
  // No objective construction is needed when a domain is empty, or every
  // allocated range is pinned to its incumbent. Neither case changes the
  // matrix or spends search visits.
  if (llvm::any_of(Nodes, [](const Node &N) { return N.Domain.empty(); }) ||
      (!Pending && llvm::all_of(Nodes, [](const Node &N) {
         return N.Domain.size() == 1;
       })))
    return false;
  for (const auto &N : Nodes)
    if (N.Original)
      Matrix->unassign(LIS->getInterval(N.R));
  for (Register R : Regs)
    for (const MachineInstr &MI : MRI->reg_nodbg_instructions(R))
      if (!MI.isImplicitDef() && !MI.isKill() && Seen.insert(&MI).second)
        Instructions.push_back(&MI);
  // Searching the most constrained ranges first prunes infeasible byte/pair
  // permutations early.
  llvm::stable_sort(Nodes, [](const Node &A, const Node &B) {
    return A.Domain.size() < B.Domain.size();
  });
  DenseMap<Register, unsigned> Index;
  for (unsigned I = 0; I != Nodes.size(); ++I)
    Index[Nodes[I].R] = I;
  SmallVector<MCRegister, 8> Trial(Nodes.size()), BestRegs(Nodes.size());
  for (unsigned I = 0; I != Nodes.size(); ++I)
    Trial[I] = Nodes[I].Original;

  SmallVector<MCRegister, 8> NewCSRs;
  for (const MCPhysReg *CSR = TRI->getCalleeSavedRegs(MF); *CSR; ++CSR) {
    bool Used = MRI->isPhysRegUsed(*CSR) || Matrix->isPhysRegUsed(*CSR);
    if (!Used)
      NewCSRs.push_back(*CSR);
  }
  struct OperandChoices {
    int NodeIndex = -1;
    SmallVector<MCRegister, 12> Resolved;
    SmallVector<MCRegister, 12> Physical;
  };
  auto Choices = [&](const MachineOperand &MO) {
    OperandChoices O;
    Register R = MO.getReg();
    auto It = Index.find(R);
    if (It != Index.end()) {
      O.NodeIndex = It->second;
      O.Physical = Nodes[It->second].Domain;
    } else if (R.isPhysical())
      O.Physical.push_back(R.asMCReg());
    else if (VRM->hasPhys(R))
      O.Physical.push_back(VRM->getPhys(R));
    else
      O.Physical = domain(R);
    for (MCRegister P : O.Physical)
      O.Resolved.push_back(resolve(MO, P));
    return O;
  };
  // Precompute primitive transfer/access costs once per region. The search
  // still evaluates the full instruction objective (including a shared index
  // prefix), without repeatedly querying register classes or expanding copies.
  SmallVector<unsigned, 8> TrialChoice(Nodes.size());
  for (unsigned I = 0; I != Nodes.size(); ++I)
    if (Trial[I])
      TrialChoice[I] =
          llvm::find(Nodes[I].Domain, Trial[I]) - Nodes[I].Domain.begin() + 1;
  struct BinaryFactor {
    int D, S;
    unsigned Stride;
    SmallVector<double, 16> Costs;
  };
  struct AccessTerm {
    int Node;
    SmallVector<unsigned, 12> Extra;
    SmallVector<bool, 12> Index;
  };
  struct AccessFactor {
    double Weight;
    SmallVector<AccessTerm, 4> Terms;
  };
  SmallVector<BinaryFactor, 16> Binary;
  SmallVector<AccessFactor, 16> Accesses;
  bool Bytes = OptSize || ST->hasEZ80Ops();
  for (const MachineInstr *MI : Instructions) {
    double Weight = frequency(*MI);
    bool BankAdd = MI->getOpcode() == Z80::BANK_ADD16;
    if (MI->isCopy() || MI->getOpcode() == Z80::BANK_KNOWN16 || BankAdd) {
      const auto &D = MI->getOperand(0), &S = MI->getOperand(BankAdd ? 2 : 1);
      if (S.isUndef())
        continue;
      const auto DC = Choices(D), SC = Choices(S);
      unsigned DN = DC.NodeIndex < 0 ? 1 : DC.Resolved.size() + 1;
      unsigned SN = SC.NodeIndex < 0 ? 1 : SC.Resolved.size() + 1;
      BinaryFactor F{DC.NodeIndex, SC.NodeIndex, SN, {}};
      F.Costs.resize(DN * SN, std::numeric_limits<double>::infinity());
      // Price concrete choices once, then derive partial-assignment bounds
      // from their minima. Re-expanding transfers for row/column zero would
      // repeat the same target cost calculations up to four times.
      for (unsigned DI = DC.NodeIndex < 0 ? 0 : 1; DI != DN; ++DI)
        for (unsigned SI = SC.NodeIndex < 0 ? 0 : 1; SI != SN; ++SI) {
          ArrayRef<MCRegister> DR = DC.Resolved, SR = SC.Resolved;
          if (DI)
            DR = DR.slice(DI - 1, 1);
          if (SI)
            SR = SR.slice(SI - 1, 1);
          double Best = std::numeric_limits<double>::infinity();
          for (MCRegister DP : DR)
            for (MCRegister SP : SR)
              Best = std::min(
                  Best, double(BankAdd ? Z80::bankAddCost(DP, SP, Bytes)
                                       : transferCost(DP, SP, S.isKill())));
          F.Costs[DI * SN + SI] = Weight * Best;
        }
      if (DC.NodeIndex >= 0)
        for (unsigned SI = SC.NodeIndex < 0 ? 0 : 1; SI != SN; ++SI)
          for (unsigned DI = 1; DI != DN; ++DI)
            F.Costs[SI] = std::min(F.Costs[SI], F.Costs[DI * SN + SI]);
      if (SC.NodeIndex >= 0)
        for (unsigned DI = 0; DI != DN; ++DI)
          for (unsigned SI = 1; SI != SN; ++SI)
            F.Costs[DI * SN] =
                std::min(F.Costs[DI * SN], F.Costs[DI * SN + SI]);
      // Constant factors cannot distinguish assignments.
      if (!llvm::all_equal(F.Costs))
        Binary.push_back(std::move(F));
      continue;
    }
    AccessFactor F{Weight, {}};
    for (unsigned I = 0; I != MI->getNumExplicitOperands(); ++I) {
      const auto &MO = MI->getOperand(I);
      if (!MO.isReg() || !MO.getReg())
        continue;
      const auto O = Choices(MO);
      AccessTerm T{O.NodeIndex, {}, {}};
      unsigned Min = std::numeric_limits<unsigned>::max();
      bool AllIndex = !O.Resolved.empty();
      T.Extra.push_back(0);
      T.Index.push_back(false);
      for (MCRegister P : O.Resolved) {
        unsigned C = extraAccessCost(*MI, I, P, Bytes);
        // An index register may be the only legal base for a later range.
        // When trying to release one, treat primary pairs alike for absolute
        // transfers. Refinement prices their prefixes once all ranges fit.
        if (PreferPrimary &&
            (MI->getOpcode() == Z80::LD16rm || MI->getOpcode() == Z80::LD16mr))
          C = 0;
        if (I == 0 && MI->getOpcode() == Z80::LD8r0 && P != Z80::A)
          C += Bytes ? 1 : 3;
        Min = std::min(Min, C);
        AllIndex &= isIndex(P);
        if (O.NodeIndex >= 0) {
          T.Extra.push_back(C);
          T.Index.push_back(isIndex(P));
        }
      }
      T.Extra[0] = Min == std::numeric_limits<unsigned>::max() ? 0 : Min;
      T.Index[0] = AllIndex;
      // Remove assignment-independent access costs from the objective.
      if (llvm::all_equal(T.Extra))
        llvm::fill(T.Extra, 0);
      F.Terms.push_back(std::move(T));
    }
    bool FixedPrefix = llvm::any_of(F.Terms, [](const AccessTerm &T) {
      return llvm::all_of(T.Index, [](bool B) { return B; });
    });
    llvm::erase_if(F.Terms, [&](AccessTerm &T) {
      if (FixedPrefix)
        llvm::fill(T.Index, false);
      return llvm::all_of(T.Extra, [](unsigned C) { return C == 0; }) &&
             llvm::none_of(T.Index, [](bool B) { return B; });
    });
    if (!F.Terms.empty())
      Accesses.push_back(std::move(F));
  }
  // Resident leaves can share one bank activation across their CFG. Evaluate
  // their assignments together because a primary cursor can introduce
  // exchanges around other resident accesses. Mixed assignments end the bank
  // region at each block. Unassigned operands contribute an admissible lower
  // bound.
  struct BankStep {
    int Node;
    SmallVector<unsigned, 12> Modes;
  };
  SmallVector<BankStep, 16> BankSteps;
  if (MF->size() <= 4 &&
      MF->getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion())
    for (const auto &MBB : *MF) {
      BankSteps.push_back({-1, {3}});
      for (const auto &MI : MBB) {
        bool Export = MI.isCopy() && MI.getOperand(0).getReg() == Z80::A &&
                      MI.getOperand(1).getSubReg();
        if ((MI.isCopy() && !Export) ||
            MI.getOpcode() == Z80::BANK_KNOWN16 || MI.isDebugInstr())
          continue;
        for (const auto &MO : MI.operands()) {
          if (!MO.isReg() || !MO.getReg() ||
              (MO.getSubReg() && !Export))
            continue;
          Register R = MO.getReg();
          if (R.isPhysical() ? !Z80::B16RegClass.contains(R)
                             : !TRI->getCommonSubClass(MRI->getRegClass(R),
                                                       &Z80::B16RegClass))
            continue;
          auto O = Choices(MO);
          BankStep Step{O.NodeIndex, {0}};
          for (MCRegister P : O.Resolved)
            Step.Modes.push_back(Z80::ALT16RegClass.contains(P) ||
                                         Z80::ALT8RegClass.contains(P)
                                     ? 2 : 1);
          if (O.NodeIndex < 0 && O.Resolved.size() == 1)
            Step.Modes[0] = Step.Modes[1];
          BankSteps.push_back(std::move(Step));
          break;
        }
      }
    }
  // Index zero represents an unassigned operand's admissible lower bound.
  // At a leaf each term is exact, and prefixes/saves are charged only once.
  auto Cost = [&]() {
    double Total = 0;
    for (const auto &F : Binary) {
      unsigned D = F.D < 0 ? 0 : TrialChoice[F.D];
      unsigned S = F.S < 0 ? 0 : TrialChoice[F.S];
      Total += F.Costs[D * F.Stride + S];
    }
    for (const auto &F : Accesses) {
      unsigned C = 0;
      bool IndexPrefix = false;
      for (const auto &T : F.Terms) {
        unsigned I = T.Node < 0 ? 0 : TrialChoice[T.Node];
        C += T.Extra[I];
        IndexPrefix |= T.Index[I];
      }
      Total += F.Weight * (C + (IndexPrefix ? (Bytes ? 1 : 4) : 0));
    }
    bool Primary = false, Alternate = false;
    for (const auto &Step : BankSteps) {
      unsigned Mode = Step.Modes[Step.Node < 0 ? 0 : TrialChoice[Step.Node]];
      Primary |= Mode == 1;
      Alternate |= Mode == 2;
    }
    if (!Primary && Alternate) {
      Total += Bytes ? 2 : 8;
    } else {
      unsigned Bank = 1;
      for (const auto &Step : BankSteps) {
        unsigned Next = Step.Modes[Step.Node < 0 ? 0 : TrialChoice[Step.Node]];
        if (Next == 3)
          Next = 1;
        if (Bank && Next && Bank != Next)
          Total += Bytes ? 1 : 4;
        Bank = Next;
      }
      if (Bank == 2)
        Total += Bytes ? 1 : 4;
    }
    // On an instruction-cost tie, leave primary pairs available to callers.
    // The preference stays below the cost of any encoded instruction.
    if (Primary)
      Total += 0.001;
    for (MCRegister CSR : NewCSRs)
      if (llvm::any_of(Trial, [&](MCRegister P) {
            return P && TRI->regsOverlap(P, CSR);
          }))
        Total += Bytes ? 2 + 2 * unsigned(isIndex(CSR))
                       : 21 + 8 * unsigned(isIndex(CSR));
    return Total;
  };
  double Best = Pending ? std::numeric_limits<double>::infinity() : Cost();
  BestRegs = Trial;
  std::fill(Trial.begin(), Trial.end(), MCRegister());
  std::fill(TrialChoice.begin(), TrialChoice.end(), 0);
  bool Improved = false;
  auto Visit = [&](auto &&Self, unsigned Depth) -> bool {
    if (Depth == Nodes.size()) {
      double C = Cost();
      if (C + 1e-6 < Best) {
        Best = C;
        BestRegs = Trial;
        Improved = true;
      }
      return true;
    }
    const auto &N = Nodes[Depth];
    const auto &LI = LIS->getInterval(N.R);
    for (unsigned Choice = 0; Choice != N.Domain.size(); ++Choice) {
      MCRegister P = N.Domain[Choice];
      if (!Budget)
        return false;
      --Budget;
      bool Legal = true;
      for (unsigned J = 0; J != Depth; ++J)
        if (interferes(LI, P, LIS->getInterval(Nodes[J].R), Trial[J], *TRI)) {
          Legal = false;
          break;
        }
      if (!Legal)
        continue;
      Trial[Depth] = P;
      TrialChoice[Depth] = Choice + 1;
      bool Complete = true;
      if (Cost() + 1e-6 < Best)
        Complete = Self(Self, Depth + 1);
      Trial[Depth] = MCRegister();
      TrialChoice[Depth] = 0;
      if (!Complete)
        return false;
    }
    return true;
  };
  if (Cost() + 1e-6 >= Best || Visit(Visit, 0))
    ++NumExactRegions;
  RemainingStates -= InitialBudget - Budget;
  bool Valid = Improved;
  unsigned Applied = 0;
  if (Valid)
    for (unsigned I = 0; I != Nodes.size(); ++I) {
      auto &LI = LIS->getInterval(Nodes[I].R);
      if (Matrix->checkInterference(LI, BestRegs[I]) !=
          LiveRegMatrix::IK_Free) {
        Valid = false;
        break;
      }
      Matrix->assign(LI, BestRegs[I]);
      ++Applied;
    }
  if (!Valid) {
    for (unsigned I = 0; I != Applied; ++I)
      Matrix->unassign(LIS->getInterval(Nodes[I].R));
    for (const auto &N : Nodes)
      if (N.Original)
        Matrix->assign(LIS->getInterval(N.R), N.Original);
  } else {
    for (unsigned I = 0; I != Nodes.size(); ++I)
      NumReassigned += Nodes[I].Original && Nodes[I].Original != BestRegs[I];
  }
  return Valid;
}

/// Retain a value in a free register between calls that clobber that register.
/// The complement carries the value across those calls. Only intervals with
/// whole-register liveness and ordinary returning calls are eligible.
bool Z80RegisterAllocator::splitAroundCalls(
    const LiveInterval &LI, SmallVectorImpl<Register> &NewRegs) {
  auto Slots = LIS->getRegMaskSlots();
  unsigned Bytes = TRI->getSpillSize(*MRI->getRegClass(LI.reg()));
  bool CanSwap = ExchangeLatency && Bytes == 1;
  if (LI.hasSubRanges() || Slots.size() > 128 ||
      SA->getUseSlots().size() < (CanSwap ? 3u : 4u) ||
      VirtRegAuxInfo::isRematerializable(LI, *LIS, *VRM, *MRI,
                                         *ST->getInstrInfo()))
    return false;
  SmallVector<std::pair<double, MCRegister>, 12> Choices;
  for (MCRegister P : domain(LI.reg()))
    if (!Matrix->checkRegUnitInterference(LI, P) &&
        Matrix->checkRegMaskInterference(LI, P) && blockers(LI, P).empty())
      Choices.emplace_back(0, P);
  if (Choices.empty())
    return false;
  accessCosts(LI.reg(), Choices);
  MCRegister BestReg;
  double BestCost = std::numeric_limits<double>::infinity();
  SmallVector<SlotIndex, 8> BestCuts;
  // A call that preserves AF' can cost just two exchanges and a pair
  // of byte copies. Estimate the savings for short ranges that would
  // otherwise spill. The spill pass checks whether AF' is available.
  double Uses = 0;
  if (CanSwap) {
    for (SlotIndex Use : SA->getUseSlots()) {
      auto *MI = LIS->getInstructionFromIndex(Use);
      if (!MI) {
        CanSwap = false;
        break;
      }
      Uses += frequency(*MI);
    }
  }
  for (auto [Cost, P] : Choices) {
    SmallVector<SlotIndex, 8> Cuts;
    bool Valid = true;
    bool Swap = CanSwap && Z80::G8RegClass.contains(P);
    double Calls = 0;
    for (unsigned I = 0; I != Slots.size(); ++I) {
      SlotIndex At = Slots[I];
      if (!LI.liveAt(At) ||
          !MachineOperand::clobbersPhysReg(LIS->getRegMaskBits()[I], P))
        continue;
      auto *MI = LIS->getInstructionFromIndex(At);
      if (!MI || !MI->isCall() || MI->isTerminator() || MI->isBundled() ||
          MI->getParent()->hasEHPadSuccessor() ||
          !LI.liveAt(At.getBaseIndex()) ||
          !LI.liveAt(At.getBoundaryIndex())) {
        Valid = false;
        break;
      }
      Cuts.push_back(At);
      Calls += frequency(*MI);
      if (Swap && (MI->modifiesRegister(Z80::AF_ALT, TRI) ||
                   MI->readsRegister(Z80::AF_ALT, TRI)))
        Swap = false;
    }
    if (!Valid || Cuts.empty())
      continue;
    if (Swap) {
      double Size = Calls * 2 * (P == Z80::A ? 1 : 2);
      double Time =
          Calls * 2 * (ExchangeLatency + (P == Z80::A ? 0 : CopyLatency));
      if (OptSize && Size != Uses * 3) {
        if (Size > Uses * 3)
          continue;
      } else if (Time >= Uses * AccessLatency)
        continue;
      Cost += OptSize ? Size : Time;
    } else {
      if (SA->getUseSlots().size() <= 2 * Cuts.size() + 1)
        continue;
      Cost += Calls * Bytes * (OptSize || ST->hasEZ80Ops() ? 6 : 38);
    }
    if (Cost < BestCost) {
      BestReg = P;
      BestCost = Cost;
      BestCuts = std::move(Cuts);
    }
  }
  if (!BestReg)
    return false;

  // Block-local splitting loses values on every edge of a dispatcher even
  // when just one arm calls a clobbering helper. Keep all other portions of
  // the interval together and put transitions immediately around each call.
  LiveRangeEdit Edit(&LI, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
  SE->reset(Edit, SplitEditor::SM_Size);
  unsigned Region = SE->openIntv();
  unsigned Cut = 0;
  for (const auto &Segment : LI.segments) {
    SlotIndex Begin = Segment.start;
    while (Cut < BestCuts.size() && BestCuts[Cut] < Segment.end) {
      SlotIndex At = BestCuts[Cut++];
      SlotIndex Leave = SE->leaveIntvBefore(At);
      SE->useIntv(Begin, Leave);
      Begin = SE->enterIntvAfter(At);
    }
    SE->useIntv(Begin, Segment.end);
  }
  SmallVector<unsigned, 8> Map;
  SE->finish(&Map);
  getAnalysis<LiveDebugVariablesWrapperLegacy>().getLDV().splitRegister(
      LI.reg(), Edit.regs(), *LIS);
  for (unsigned I = 0; I != Edit.size(); ++I) {
    Register R = Edit.get(I);
    Stage[R] = Map[I] == Region ? 1 : 2;
    if (Map[I] == Region &&
        Matrix->checkInterference(LIS->getInterval(R), BestReg) ==
            LiveRegMatrix::IK_Free)
      Matrix->assign(LIS->getInterval(R), BestReg);
  }
  llvm::erase_if(NewRegs, [&](Register R) { return VRM->hasPhys(R); });
  ++NumSplits;
  return true;
}

// A join can hide the fact that every path supplies the same constant.
// Materializing it directly in each fixed destination avoids splitting the
// interval into fragments that would need a common spill slot.
bool Z80RegisterAllocator::rematBankCopies(const LiveInterval &LI) {
  Register R = LI.reg();
  if (LI.getNumValNums() < 2 || MRI->getRegClass(R) != &Z80::B16RegClass ||
      VRM->getOriginal(R) != R)
    return false;
  std::optional<int64_t> Value;
  SmallVector<MachineInstr *, 4> Defs, Uses;
  for (auto &MI : MRI->reg_nodbg_instructions(R)) {
    if (MI.isBundled())
      return false;
    if (MI.getOpcode() == Z80::BANK_LD16ri ||
        MI.getOpcode() == Z80::BANK_KNOWN16) {
      bool Known = MI.getOpcode() == Z80::BANK_KNOWN16;
      if (MI.getNumOperands() != (Known ? 3u : 2u) ||
          (Known && !Z80::ALT16RegClass.contains(MI.getOperand(1).getReg())))
        return false;
      const auto &Imm = MI.getOperand(Known ? 2 : 1);
      if (MI.getOperand(0).getReg() != R || MI.getOperand(0).getSubReg() ||
          !Imm.isImm() || (Value && *Value != Imm.getImm()))
        return false;
      Value = Imm.getImm();
      Defs.push_back(&MI);
    } else if (MI.isFullCopy() && MI.getNumOperands() == 2 &&
               Z80::ALT16RegClass.contains(MI.getOperand(0).getReg())) {
      Uses.push_back(&MI);
    } else {
      return false;
    }
  }
  if (!Value || Uses.empty())
    return false;
  for (auto *MI : Uses) {
    MI->setDesc(ST->getInstrInfo()->get(Z80::BANK_LD16ri));
    MI->getOperand(1).ChangeToImmediate(*Value);
  }
  MRI->markUsesInDebugValueAsUndef(R);
  for (auto *MI : Defs) {
    if (MI->getOpcode() == Z80::BANK_KNOWN16)
      LIS->removeAllRegUnitsForPhysReg(MI->getOperand(1).getReg());
    LIS->RemoveMachineInstrFromMaps(*MI);
    MI->eraseFromParent();
  }
  LIS->getInterval(R).clear();
  return true;
}

static constexpr unsigned MaxLoopScan = 256;

bool Z80RegisterAllocator::split(const LiveInterval &LI,
                                 SmallVectorImpl<Register> &NewRegs,
                                 bool MainBank, MCRegister IndexCandidate,
                                 bool Refining) {
  unsigned S = Refining ? 1 : Stage.lookup(LI.reg());
  if (S >= 2 || !LI.isSpillable())
    return false;
  SA->analyze(&LI);
  if (SA->getUseSlots().size() <= 1)
    return false;
  SmallVector<MachineLoop *, 4> LoopGroups;
  DenseMap<MachineBasicBlock *, SmallVector<MCRegister, 12>> EntryChoices;
  if (!MainBank && (S == 0 || Refining) &&
      (Z80::R8RegClass.hasSubClassEq(MRI->getRegClass(LI.reg())) ||
       Z80::B16RegClass.hasSubClassEq(MRI->getRegClass(LI.reg())))) {
    SmallPtrSet<MachineLoop *, 8> Seen;
    for (const auto &BI : SA->getUseBlocks()) {
      auto *Loop = SA->Loops.getLoopFor(BI.MBB);
      if (!Loop || !Seen.insert(Loop).second ||
          Loop->getNumBlocks() > (IndexCandidate ? MaxLoopScan : 16) ||
          LoopGroups.size() == 4)
        continue;
      if (Seen.size() > 8)
        break;
      auto *Entry = Loop->getLoopPredecessor();
      if (!Entry || !LI.liveAt(LIS->getMBBEndIdx(Entry).getPrevSlot()) ||
          !LI.liveAt(LIS->getMBBStartIdx(Loop->getHeader())) ||
          llvm::any_of(LoopGroups, [&](const auto *Other) {
            return Other->contains(Loop->getHeader()) ||
                   Loop->contains(Other->getHeader()) ||
                   Other->contains(Entry) ||
                   Loop->contains(Other->getLoopPredecessor());
          }))
        continue;
      auto *Value = LI.getVNInfoAt(LIS->getMBBStartIdx(Loop->getHeader()));
      auto *Def = LIS->getInstructionFromIndex(Value->def);
      // Cheaply recreated bytes can release their register between uses.
      // Reserve loop-wide ranges for values that would otherwise reload
      // from a spill, rather than displacing those values with constants.
      if (Def && (ST->getInstrInfo()->isTriviallyReMaterializable(*Def) ||
                  (Def->isCopy() && Def->getOperand(1).isUndef())))
        continue;
      auto *LoopRC = TRI->getLargestLegalSuperClass(
          MRI->getRegClass(LI.reg()), *MF);
      for (const auto &MI : MRI->reg_nodbg_instructions(LI.reg()))
        if (LoopRC && Loop->contains(MI.getParent()))
          LoopRC = MI.getRegClassConstraintEffectForVReg(
              LI.reg(), LoopRC, ST->getInstrInfo(), TRI, true);
      if (!LoopRC)
        continue;
      auto Choices = domain(LI.reg(), LoopRC);
      if (IndexCandidate)
        llvm::erase_if(Choices, [](MCRegister P) {
          return isIndex(P) || Z80::ALT16RegClass.contains(P);
        });
      unsigned Scanned = 0;
      for (auto *MBB : Loop->blocks()) {
        SlotIndex Begin = LIS->getMBBStartIdx(MBB);
        SlotIndex End = LIS->getMBBEndIdx(MBB);
        auto Interferes = [&](MCRegister P) {
          for (MCRegUnitMaskIterator U(P, TRI); U.isValid(); ++U) {
            auto [Unit, Mask] = *U;
            const auto *Range = unitRange(LI, Mask);
            if (!Range)
              continue;
            for (auto Segment = Range->find(Begin);
                 Segment != Range->end() && Segment->start < End; ++Segment) {
              SlotIndex Start = std::max(Begin, Segment->start);
              SlotIndex Stop = std::min(End, Segment->end);
              if (LIS->getRegUnit(Unit).overlaps(Start, Stop))
                return true;
              auto At = Matrix->getLiveUnions()[static_cast<unsigned>(Unit)]
                            .find(Start);
              if (At.valid() && At.start() < Stop)
                return true;
            }
          }
          return false;
        };
        llvm::erase_if(Choices, [&](MCRegister P) { return Interferes(P); });
        for (const auto &MI : *MBB) {
          if (++Scanned > MaxLoopScan) {
            Choices.clear();
            break;
          }
          if (!MI.isDebugInstr() &&
              LI.liveAt(LIS->getInstructionIndex(MI).getRegSlot()))
            for (const auto &MO : MI.operands())
              if (MO.isRegMask())
                llvm::erase_if(Choices, [&](MCRegister P) {
                  return MO.clobbersPhysReg(P);
                });
        }
        if (Choices.empty())
          break;
      }
      if (!Choices.empty() &&
          Z80::B16RegClass.hasSubClassEq(MRI->getRegClass(LI.reg()))) {
        SmallVector<std::pair<double, MCRegister>, 12> Costs;
        for (MCRegister P : domain(LI.reg(), LoopRC))
          Costs.emplace_back(0, P);
        accessCosts(LI.reg(), Costs, Loop);
        auto Best = Costs.end();
        for (auto It = Costs.begin(); It != Costs.end(); ++It)
          if (llvm::is_contained(Choices, It->second) &&
              (Best == Costs.end() || It->first < Best->first))
            Best = It;
        if (Best != Costs.end())
          for (const auto &[Cost, P] : Costs) {
            if (Cost >= Best->first || isIndex(P) ||
                Z80::ALT16RegClass.contains(P))
              continue;
            double Transfers = 0;
            for (const auto *MBB : Loop->blocks())
              for (const auto &MI : *MBB)
                if (!MI.isDebugInstr() && MI.modifiesRegister(P, TRI) &&
                    LI.liveAt(LIS->getInstructionIndex(MI).getRegSlot()))
                  Transfers += frequency(MI) *
                      (transferCost(P, Best->second, false) +
                       transferCost(Best->second, P, false));
            if (Cost + Transfers < Best->first) {
              Choices.clear();
              break;
            }
          }
      }
      if (IndexCandidate) {
        auto Placements = loopPlacements(LI, *Loop, IndexCandidate, Choices);
        Choices.clear();
        for (auto &P : Placements)
          Choices.push_back(P.Reg);
      }
      if (auto Found = EntryChoices.find(Entry); Found != EntryChoices.end())
        llvm::erase_if(Choices, [&](MCRegister P) {
          return !llvm::is_contained(Found->second, P);
        });
      if (!Choices.empty()) {
        EntryChoices[Entry] = std::move(Choices);
        LoopGroups.push_back(Loop);
      }
    }
  }
  if (IndexCandidate && LoopGroups.empty())
    return false;
  // Keep groups of accesses in a register on each side of a call. Splitting
  // every index-constrained access separately would reload an expensive pair
  // for every field of a state object, rather than just once after the call.
  SmallVector<std::pair<SlotIndex, SlotIndex>, 8> CallGroups;
  bool AcrossCall = false;
  if (!MainBank && SA->getUseSlots().size() <= 64 &&
      Matrix->checkRegMaskInterference(LI)) {
    const MachineInstr *Previous = nullptr;
    unsigned Scanned = 0;
    for (SlotIndex Use : SA->getUseSlots()) {
      const MachineInstr *MI = LIS->getInstructionFromIndex(Use);
      if (!MI) {
        CallGroups.clear();
        AcrossCall = false;
        break;
      }
      bool Cut = !Previous || Previous->getParent() != MI->getParent();
      if (!Cut && Previous != MI) {
        for (auto I = std::next(Previous->getIterator()); I != MI->getIterator();
             ++I) {
          if (++Scanned > 256)
            break;
          if (llvm::any_of(I->operands(), [](const MachineOperand &MO) {
                return MO.isRegMask();
              })) {
            AcrossCall = true;
            Cut = true;
          }
        }
      }
      if (Scanned > 256) {
        CallGroups.clear();
        AcrossCall = false;
        break;
      }
      if (Cut)
        CallGroups.emplace_back(Use, Use);
      else
        CallGroups.back().second = Use;
      Previous = MI;
    }
  }
  if (!MainBank && S == 0 && LoopGroups.empty() &&
      splitAroundCalls(LI, NewRegs))
    return true;
  // A byte defined before a multiway branch may need different registers
  // in different arms. Split at their entries so a clobber in one arm does
  // not force a spill before dispatch. Each copy needs a dedicated edge.
  MachineBasicBlock *Dispatch = nullptr;
  SlotIndex DispatchUse;
  SmallVector<MachineBasicBlock *, 8> Arms;
  if (!MainBank && LoopGroups.empty() && S == 0 &&
      VRM->getOriginal(LI.reg()) == LI.reg() && !LI.hasSubRanges() &&
      Z80::R8RegClass.hasSubClassEq(MRI->getRegClass(LI.reg()))) {
    for (const auto &BI : SA->getUseBlocks()) {
      auto *MBB = BI.MBB;
      if (BI.LiveIn != LIS->isLiveInToMBB(LI, MBB) || !BI.LiveOut ||
          (BI.LiveIn && (BI.FirstDef.isValid() || !BI.FirstInstr.isValid())) ||
          MBB->succ_size() < 3 || MBB->hasEHPadSuccessor())
        continue;
      Arms.clear();
      for (auto *Succ : MBB->successors()) {
        if (!LIS->isLiveInToMBB(LI, Succ))
          continue;
        if (Succ->pred_size() != 1 || Succ == MBB) {
          Arms.clear();
          break;
        }
        Arms.push_back(Succ);
      }
      if (Arms.size() < 3)
        continue;
      Dispatch = MBB;
      if (BI.LiveIn)
        DispatchUse = BI.FirstInstr;
      break;
    }
  }
  SlotIndex LocalFirst, LocalLast;
  const auto *RC = MRI->getRegClass(LI.reg());
  const auto *Super = TRI->getLargestLegalSuperClass(RC, *MF);
  if (!MainBank && LoopGroups.empty() && !AcrossCall &&
      SA->getUseBlocks().size() == 1 && SA->getUseSlots().size() <= 64 &&
      RegClassInfo->getNumAllocatableRegs(Super) <=
          RegClassInfo->getNumAllocatableRegs(RC)) {
    // A local range can cross a brief pressure peak and then have many uses
    // with a free register. Keep that sequence together instead of asking
    // the spiller to reload every updated value independently. Narrow
    // classes use the constraint splitting below, which can move the value
    // to a broader class between accesses instead of occupying a scarce
    // address register throughout the sequence.
    unsigned BestUses = 2;
    const auto &Uses = SA->getUseSlots();
    for (MCRegister P : domain(LI.reg())) {
      SlotIndex First, Last;
      unsigned Count = 0;
      auto Free = [&](SlotIndex Begin, SlotIndex End) {
        for (MCRegUnit U : TRI->regunits(P)) {
          if (LIS->getRegUnit(U).overlaps(Begin, End))
            return false;
          auto At = Matrix->getLiveUnions()[static_cast<unsigned>(U)].find(Begin);
          if (At.valid() && At.start() < End)
            return false;
        }
        return true;
      };
      for (SlotIndex Use : Uses) {
        if (Last.isValid() && SlotIndex::isSameInstr(Use, Last))
          continue;
        if (!First.isValid() || !Free(First.getBaseIndex(), Use.getDeadSlot())) {
          First = SlotIndex();
          Count = 0;
          if (Free(Use.getBaseIndex(), Use.getDeadSlot()))
            First = Use;
        }
        Last = Use;
        if (!First.isValid())
          continue;
        ++Count;
        if (Count > BestUses &&
            (First != Uses.front() || Use != Uses.back())) {
          BestUses = Count;
          LocalFirst = First;
          LocalLast = Use;
        }
      }
    }
  }
  LiveRangeEdit Edit(&LI, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
  // Partitioning keeps the copies in the successors. Hoisting them to
  // their common dominator would recreate the original interference.
  SE->reset(Edit, Dispatch             ? SplitEditor::SM_Partition
                  : LoopGroups.empty() ? SplitEditor::SM_Size
                                       : SplitEditor::SM_Speed);
  SmallDenseSet<unsigned, 4> LoopIntervals;
  unsigned LocalInterval = 0;
  if (!LoopGroups.empty()) {
    // Retain the loop's values across its internal edges, including
    // definitions in the loop. Exit transitions publish the reaching value to
    // uses outside the loop.
    SmallPtrSet<MachineBasicBlock *, 16> LoopBlocks;
    llvm::stable_sort(LoopGroups, [](const auto *A, const auto *B) {
      return A->getLoopPredecessor()->getNumber() <
             B->getLoopPredecessor()->getNumber();
    });
    MachineBasicBlock *OpenEntry = nullptr;
    SmallPtrSet<MachineBasicBlock *, 8> LeftExits;
    for (auto *Loop : LoopGroups) {
      auto *Entry = Loop->getLoopPredecessor();
      // Sibling loops reached from the same block share the incoming value.
      // One interval avoids overlapping entry copies that would otherwise
      // prevent either loop from using their common primary register.
      if (Entry != OpenEntry) {
        LoopIntervals.insert(SE->openIntv());
        SE->enterIntvAtEnd(*Entry);
        OpenEntry = Entry;
        LeftExits.clear();
      }
      LoopBlocks.insert(Entry);
      for (auto *MBB : Loop->blocks()) {
        // Publish the reaching value on live exits. A dedicated successor
        // keeps this copy outside the repeated path. Shared exits require
        // a copy before the branch, with overlap preserving the backedge.
        SlotIndex End = LIS->getMBBEndIdx(MBB).getPrevSlot();
        bool ExitInBlock = false;
        if (LI.liveAt(End))
          for (auto *Succ : MBB->successors()) {
            if (Loop->contains(Succ) ||
                !LI.liveAt(LIS->getMBBStartIdx(Succ)))
              continue;
            bool GroupExit =
                llvm::all_of(Succ->predecessors(), [&](auto *Pred) {
                  return llvm::any_of(LoopGroups, [&](auto *Other) {
                    return Other->getLoopPredecessor() == Entry &&
                           Other->contains(Pred);
                  });
                });
            if (GroupExit) {
              if (LeftExits.insert(Succ).second)
                SE->leaveIntvAtTop(*Succ);
              LoopBlocks.insert(Succ);
            } else {
              ExitInBlock = true;
            }
          }
        if (ExitInBlock) {
          SlotIndex Leave = SE->leaveIntvBefore(SA->getLastSplitPoint(MBB));
          SE->useIntv(LIS->getMBBStartIdx(MBB), Leave);
          SE->overlapIntv(Leave, End);
          // Leave the final slot in the complement so SplitEditor recomputes
          // the overlapping live-out value. The loop header's PHI extends the
          // loop interval along the backedge. An invariant value has no header
          // PHI, so its loop interval must explicitly cover the live-out slot.
          SlotIndex Header = LIS->getMBBStartIdx(Loop->getHeader());
          if (LI.getVNInfoAt(Header)->def != Header)
            SE->useIntv(End, LIS->getMBBEndIdx(MBB));
        } else {
          SE->useIntv(*MBB);
        }
        LoopBlocks.insert(MBB);
      }
    }
    for (const auto &BI : SA->getUseBlocks())
      if (!IndexCandidate && !LoopBlocks.contains(BI.MBB) &&
          SA->shouldSplitSingleBlock(BI, true))
        SE->splitSingleBlock(BI);
  } else if (Dispatch) {
    SE->openIntv();
    if (DispatchUse.isValid()) {
      // A guard can read the value before dispatch. Start the new range
      // at the first use here so earlier blocks keep their own assignment.
      SlotIndex Start = SE->enterIntvBefore(DispatchUse);
      SE->useIntv(Start, LIS->getMBBEndIdx(Dispatch));
    } else {
      SE->useIntv(*Dispatch);
    }
    for (auto *Succ : Arms)
      SE->leaveIntvAtTop(*Succ);
  } else if (AcrossCall && !MainBank) {
    for (const auto &[First, Last] : CallGroups) {
      SE->openIntv();
      SlotIndex Begin = SE->enterIntvBefore(First);
      SlotIndex End = SE->leaveIntvAfter(Last);
      SE->useIntv(Begin, End);
    }
  } else if (!MainBank && (S == 0 || LoopCaches.contains(LI.reg())) &&
             SA->getUseBlocks().size() > 1) {
    for (const auto &BI : SA->getUseBlocks())
      if (SA->shouldSplitSingleBlock(BI, true))
        SE->splitSingleBlock(BI);
  } else if (LocalFirst.isValid()) {
    LocalInterval = SE->openIntv();
    SlotIndex Begin = SE->enterIntvBefore(LocalFirst);
    SlotIndex End = SE->leaveIntvAfter(LocalLast);
    SE->useIntv(Begin, End);
  } else {
    // Split accesses with narrow register constraints from the rest of a
    // range. A value can then occupy an index register between accesses
    // requiring HL. Split stages bound recursion for complements and reloads.
    const auto *RC = MRI->getRegClass(LI.reg());
    const auto *Super = TRI->getLargestLegalSuperClass(RC, *MF);
    if (!MainBank && RegClassInfo->getNumAllocatableRegs(Super) <=
                         RegClassInfo->getNumAllocatableRegs(RC))
      return false;
    S = 1;
    SlotIndex First, Last;
    const MachineInstr *Previous = nullptr;
    SmallVector<MCRegister, 8> Legal;
    unsigned GroupSpan = 0, GroupUses = 0;
    auto FinishGroup = [&] {
      if (!First.isValid())
        return;
      SE->openIntv();
      SlotIndex Begin = SE->enterIntvBefore(First);
      SlotIndex End = SE->leaveIntvAfter(Last);
      SE->useIntv(Begin, End);
    };
    for (SlotIndex Use : SA->getUseSlots()) {
      const auto *MI = LIS->getInstructionFromIndex(Use);
      if (!MI || MI->isCopy())
        continue;
      auto *Constraint = MI->getRegClassConstraintEffectForVReg(
          LI.reg(), Super, ST->getInstrInfo(), TRI, true);
      bool PairedWordStore = !MainBank && Previous &&
          Previous->getParent() == MI->getParent() &&
          Previous->getOpcode() == Z80::LD88rp &&
          Previous->getOperand(1).getReg() == LI.reg() &&
          MI->getOpcode() == Z80::LD88pr &&
          MI->getOperand(0).getReg() == LI.reg();
      if (MainBank) {
        if (MI->getOpcode() != Z80::BANK_ADD16)
          continue;
        bool Dst = MI->getOperand(0).getReg() == LI.reg();
        Register Other = MI->getOperand(Dst ? 2 : 0).getReg();
        SmallVector<MCRegister, 12> Others;
        if (Other.isPhysical())
          Others.push_back(Other.asMCReg());
        else if (VRM->hasPhys(Other))
          Others.push_back(VRM->getPhys(Other));
        else
          Others = domain(Other);
        bool Bytes = OptSize || ST->hasEZ80Ops();
        unsigned BankCost = ~0u, MainCost = ~0u;
        for (MCRegister P : domain(LI.reg())) {
          unsigned Cost = ~0u;
          for (MCRegister O : Others)
            Cost = std::min(Cost,
                            Z80::bankAddCost(Dst ? P : O, Dst ? O : P, Bytes));
          if (Z80::ALT16RegClass.contains(P))
            BankCost = std::min(BankCost, Cost);
          else if (llvm::none_of(TRI->regunits(P), [&](MCRegUnit U) {
                     if (LIS->getRegUnit(U).overlaps(Use.getBaseIndex(),
                                                     Use.getDeadSlot()))
                       return true;
                     auto At =
                         Matrix->getLiveUnions()[static_cast<unsigned>(U)].find(
                             Use.getBaseIndex());
                     return At.valid() && At.start() < Use.getDeadSlot();
                   }))
            MainCost = std::min(MainCost, Cost);
        }
        unsigned Transfer = (Bytes ? 4 : 29) * (Dst ? 2 : 1);
        if (MainCost == ~0u || BankCost == ~0u ||
            uint64_t(MainCost) + Transfer >= BankCost)
          continue;
        Constraint = TRI->getCommonSubClass(Constraint, &Z80::R16RegClass);
      }

      if (!MainBank && !PairedWordStore && Constraint &&
          RegClassInfo->getNumAllocatableRegs(Constraint) ==
              RegClassInfo->getNumAllocatableRegs(Super))
        continue;
      if (MI == Previous) {
        Last = Use;
        continue;
      }
      SmallVector<MCRegister, 8> Choices;
      if (Constraint)
        for (MCRegister P : RegClassInfo->getOrder(Constraint))
          Choices.push_back(P);
      bool Join = Previous && Previous->getParent() == MI->getParent() &&
                  GroupUses < 4 && GroupSpan < 4;
      unsigned Distance = 1;
      if (Join) {
        for (auto I = std::next(Previous->getIterator());
             I != MI->getIterator(); ++I)
          if (GroupSpan + ++Distance > 4 || I->mayLoadOrStore() ||
              I->isCall() || I->isInlineAsm() ||
              (!PairedWordStore &&
               llvm::any_of(I->defs(), [&](const MachineOperand &MO) {
                 return MO.isReg() && MO.getReg().isVirtual() &&
                        TRI->getRegSizeInBits(*MRI->getRegClass(MO.getReg())) >
                            8;
               }))) {
            Join = false;
            break;
          }
      }
      if (Join) {
        llvm::erase_if(Choices, [&](MCRegister P) {
          if (!llvm::is_contained(Legal, P))
            return true;
          for (MCRegUnit U : TRI->regunits(P))
            if (LIS->getRegUnit(U).overlaps(First.getBaseIndex(),
                                            Use.getDeadSlot()))
              return true;
          return false;
        });
        Join = !Choices.empty();
      }
      if (PairedWordStore && !Join)
        continue;
      if (!Join) {
        FinishGroup();
        First = Use;
        GroupSpan = GroupUses = 0;
        Choices.clear();
        if (Constraint)
          for (MCRegister P : RegClassInfo->getOrder(Constraint))
            Choices.push_back(P);
      }
      Last = Use;
      GroupSpan += Distance;
      ++GroupUses;
      Previous = MI;
      Legal = std::move(Choices);
    }
    FinishGroup();
  }
  if (Edit.empty())
    return false;
  SmallVector<unsigned, 8> Map;
  SE->finish(&Map);
  getAnalysis<LiveDebugVariablesWrapperLegacy>().getLDV().splitRegister(
      LI.reg(), Edit.regs(), *LIS);
  for (unsigned I = 0; I != Edit.size(); ++I) {
    Stage[Edit.get(I)] = Map[I] == 0 ? (Dispatch ? 0 : 2) : S + 1;
    if (LoopIntervals.contains(Map[I]))
      LoopCaches.insert(Edit.get(I));
    if (MainBank && Map[I] != 0)
      MRI->constrainRegClass(Edit.get(I), &Z80::R16RegClass);
  }
  // Commit the planned regions before their complements compete for those
  // placements. Boundary copies participate in this final interference check.
  for (unsigned I = 0; I != Edit.size(); ++I) {
    Register R = Edit.get(I);
    if (!LoopIntervals.contains(Map[I]) &&
        (!LocalInterval || Map[I] != LocalInterval))
      continue;
    auto &Region = LIS->getInterval(R);
    SmallVector<std::pair<double, MCRegister>, 12> Choices;
    for (MCRegister P : domain(R))
      if ((!IndexCandidate ||
           (!isIndex(P) && !Z80::ALT16RegClass.contains(P))) &&
          Matrix->checkInterference(Region, P) == LiveRegMatrix::IK_Free)
        Choices.emplace_back(0, P);
    if (Choices.empty())
      continue;
    accessCosts(R, Choices);
    llvm::stable_sort(Choices, [](const auto &A, const auto &B) {
      return A.first < B.first;
    });
    Matrix->assign(Region, Choices.front().second);
  }
  llvm::erase_if(NewRegs, [&](Register R) { return VRM->hasPhys(R); });
  ++NumSplits;
  return true;
}

static MCRegister fixedCopyPair(const MachineInstr &MI, Register R) {
  if (!MI.isCopy() || MI.getOperand(0).getSubReg() ||
      MI.getOperand(1).getSubReg() || MI.getOperand(1).isUndef())
    return MCRegister();
  Register Other =
      MI.getOperand(MI.getOperand(0).getReg() == R ? 1 : 0).getReg();
  if (Other.isPhysical() && Z80::G16RegClass.contains(Other))
    return Other.asMCReg();
  return MCRegister();
}

MCRegister
Z80RegisterAllocator::selectOrSplit(const LiveInterval &LI,
                                    SmallVectorImpl<Register> &NewRegs) {
  SmallVector<std::pair<double, MCRegister>, 12> Candidates;
  for (MCRegister P : domain(LI.reg()))
    if (!Matrix->checkRegMaskInterference(LI, P) &&
        !Matrix->checkRegUnitInterference(LI, P))
      Candidates.emplace_back(0.0, P);
  // With zero or one legal register there is no placement ranking to price.
  // Repair searches still evaluate the full instruction objective themselves.
  if (Candidates.size() > 1)
    accessCosts(LI.reg(), Candidates);
  // The spiller may shorten a range by folding its copy into a stack access.
  // Keeping its previous placement on a cost tie preserves the register value
  // available to nearby reloads, which stack forwarding can then reuse.
  MCRegister Previous = PreviousAssignments.lookup(LI.reg());
  llvm::stable_sort(Candidates, [Previous](const auto &A, const auto &B) {
    if (A.first != B.first)
      return A.first < B.first;
    return A.second == Previous && B.second != Previous;
  });
  // Try a cheap placement first. Search only where an occupied cheaper register
  // might avoid a costly bank transfer, or where no free register exists.
  MCRegister Free;
  double FreeCost = std::numeric_limits<double>::infinity();
  for (const auto &[Cost, P] : Candidates)
    if (Matrix->checkInterference(LI, P) == LiveRegMatrix::IK_Free) {
      Free = P;
      FreeCost = Cost;
      break;
    }
  unsigned Attempts = 0;
  for (const auto &[Cost, P] : Candidates) {
    if (Cost >= FreeCost || Attempts == 3 || !RemainingStates)
      break;
    auto Region = blockers(LI, P);
    if (Region.size() > 7)
      continue;
    Region.push_back(LI.reg());
    ++Attempts;
    // A free placement supplies an incumbent for the whole region. Moving
    // its blockers is worthwhile only if their increased cost is also paid.
    if (Free)
      Matrix->assign(LI, Free);
    bool Improved = search(std::move(Region), RepairBudget, LI.reg());
    MCRegister Chosen =
        VRM->hasPhys(LI.reg()) ? VRM->getPhys(LI.reg()) : MCRegister();
    if (Chosen)
      Matrix->unassign(LI);
    if (Improved)
      return Chosen;
  }
  // A free alternate pair can still cost more than entering a primary pair
  // for mixed-bank arithmetic. Split profitable accesses before accepting it.
  if (Free && Z80::ALT16RegClass.contains(Free) && Stage.lookup(LI.reg()) < 2 &&
      llvm::any_of(MRI->reg_nodbg_instructions(LI.reg()),
                   [](const MachineInstr &MI) {
                     return MI.getOpcode() == Z80::BANK_ADD16;
                   }) &&
      split(LI, NewRegs, true))
    return MCRegister();
  if (Free && Z80::ALT16RegClass.contains(Free) && LI.isSpillable()) {
    const auto *Def = MRI->getUniqueVRegDef(LI.reg());
    if (Def && (Def->getOpcode() == Z80::BANK_LD16ri ||
                Def->getOpcode() == Z80::LD16ri)) {
      // A split constant can survive calls in an alternate pair even when
      // consumers require primary pairs. Use that placement only when its
      // copies and banked additions cost less than recreating the immediate at
      // each use.
      bool Bytes = OptSize || ST->hasEZ80Ops(), Eligible = true;
      double Keep = frequency(*Def) * (Bytes ? 5 : 18), Remat = 0;
      for (const auto &Use : MRI->use_nodbg_instructions(LI.reg())) {
        if (Use.getOpcode() == Z80::BANK_ADD16 &&
            Use.getOperand(2).getReg() == LI.reg() &&
            Use.getOperand(0).getReg() != LI.reg()) {
          Register Dst = Use.getOperand(0).getReg();
          SmallVector<MCRegister, 12> Choices;
          if (Dst.isPhysical())
            Choices.push_back(Dst.asMCReg());
          else if (VRM->hasPhys(Dst))
            Choices.push_back(VRM->getPhys(Dst));
          else
            Choices = domain(Dst);
          unsigned Stored = ~0u, Materialized = ~0u;
          for (MCRegister D : Choices) {
            Stored = std::min(Stored, Z80::bankAddCost(D, Free, Bytes));
            for (MCRegister P : {Z80::BC, Z80::DE}) {
              if (!MRI->getRegClass(LI.reg())->contains(P) ||
                  TRI->regsOverlap(D, P))
                continue;
              Materialized =
                  std::min(Materialized,
                           (Bytes ? 3u : 10u) + Z80::bankAddCost(D, P, Bytes));
            }
          }
          if (Stored == ~0u || Materialized == ~0u) {
            Eligible = false;
            break;
          }
          Keep += frequency(Use) * Stored;
          Remat += frequency(Use) * Materialized;
          continue;
        }
        if (!Use.isCopy() || Use.getOperand(0).getSubReg() ||
            Use.getOperand(1).getSubReg()) {
          Eligible = false;
          break;
        }
        Register Dst = Use.getOperand(0).getReg();
        SmallVector<MCRegister, 12> Choices;
        if (Dst.isPhysical())
          Choices.push_back(Dst.asMCReg());
        else if (VRM->hasPhys(Dst))
          Choices.push_back(VRM->getPhys(Dst));
        else
          Choices = domain(Dst);
        unsigned Copy = ~0u, Immediate = ~0u;
        for (MCRegister P : Choices) {
          if (!Z80::R16RegClass.contains(P)) {
            Eligible = false;
            break;
          }
          Copy = std::min(Copy, transferCost(P, Free, false));
          Immediate = std::min(Immediate, Bytes ? (isIndex(P) ? 4u : 3u)
                                                : (isIndex(P) ? 14u : 10u));
        }
        if (!Eligible || Choices.empty()) {
          Eligible = false;
          break;
        }
        Keep += frequency(Use) * Copy;
        Remat += frequency(Use) * Immediate;
      }
      if (Eligible && Remat < Keep) {
        LiveRangeEdit Edit(&LI, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
        spiller().spill(Edit);
        ++NumSpills;
        return MCRegister();
      }
    }
  }
  // A cursor can require HL outside a loop whose accesses also admit BC/DE.
  // Price those regions before accepting repeated indexed accesses, whether
  // calls or overlapping virtual ranges prevent a whole-interval placement.
  if (IndexLoopRegions && Free && isIndex(Free) &&
      Stage.lookup(LI.reg()) == 0 && LI.isSpillable() &&
      Z80::A16RegClass.hasSubClassEq(MRI->getRegClass(LI.reg())) &&
      MRI->getRegClass(LI.reg())->contains(Z80::HL) &&
      split(LI, NewRegs, false, Free))
    return MCRegister();
  if (Free)
    return Free;
  // Let untouched ranges expose their constraints before splitting or spilling
  // an occupied range. A blocker may itself split and free a placement. Ranges
  // with no legal whole-interval placement need immediate splitting because
  // waiting cannot resolve fixed-register or call-mask conflicts.
  if (!Candidates.empty() && LI.isSpillable() && Stage.lookup(LI.reg()) == 0 &&
      Deferred.insert(LI.reg()).second) {
    NewRegs.push_back(LI.reg());
    return MCRegister();
  }
  // A call outside the loop may leave only an occupied index pair for
  // the whole range. Try the loop's fixed register before splitting the
  // cursor into individual accesses and losing the cost of repeated copies.
  if (IndexLoopRegions && Candidates.size() == 1 &&
      isIndex(Candidates.front().second) && Stage.lookup(LI.reg()) == 0 &&
      LI.isSpillable() &&
      Z80::R16RegClass.hasSubClassEq(MRI->getRegClass(LI.reg())) &&
      llvm::any_of(MRI->reg_nodbg_instructions(LI.reg()), [&](const auto &MI) {
        return fixedCopyPair(MI, LI.reg()) &&
               SA->Loops.getLoopFor(MI.getParent());
      })) {
    MCRegister Index = Candidates.front().second;
    if (split(LI, NewRegs, false, Index) ||
        relocateLoopBlockers(LI, Index, NewRegs))
      return MCRegister();
  }
  if (rematBankCopies(LI) || split(LI, NewRegs))
    return MCRegister();

  // Compare the aggregate cost of displacing all aliases, not the weight of
  // just one byte in a pair. Each eviction advances the split stage or spills,
  // guaranteeing progress. InlineSpiller rematerializes where
  // possible and folds memory operands using the target's hooks.
  SmallVector<Register, 8> Victims;
  MCRegister SpillReg;
  double Best =
      LI.isSpillable() ? LI.weight() : std::numeric_limits<double>::infinity();
  for (const auto &[Cost, P] : Candidates) {
    auto Conflicts = blockers(LI, P);
    double Weight = 0;
    for (Register R : Conflicts) {
      const auto &Other = LIS->getInterval(R);
      if (!Other.isSpillable()) {
        Weight = std::numeric_limits<double>::infinity();
        break;
      }
      Weight += Other.weight();
    }
    if (Weight < Best) {
      Best = Weight;
      Victims = std::move(Conflicts);
      SpillReg = P;
    }
  }
  if (SpillReg) {
    for (Register R : Victims)
      if (VRM->hasPhys(R))
        Matrix->unassign(LIS->getInterval(R));
    // Reserve the incoming placement while planning replacement regions for
    // its displaced intervals. Otherwise a loop can select the register that
    // this allocation is about to occupy.
    Matrix->assign(LI, SpillReg);
    for (Register R : Victims) {
      const auto &Other = LIS->getInterval(R);
      if (rematBankCopies(Other) || split(Other, NewRegs))
        continue;
      LiveRangeEdit Edit(&Other, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
      spiller().spill(Edit);
      ++NumSpills;
    }
    Matrix->unassign(LI);
    return SpillReg;
  }
  if (!LI.isSpillable()) {
    // A reload can occupy the only index register needed by another reload.
    // Move that short range to a different register by displacing spillable
    // occupants there. The ordinary repair search keeps outside assignments
    // fixed, so it cannot discover this move through an occupied register.
    for (const auto &[Cost, P] : Candidates) {
      auto Conflicts = blockers(LI, P);
      if (Conflicts.size() != 1)
        continue;
      const auto &Other = LIS->getInterval(Conflicts.front());
      if (Other.isSpillable())
        continue;
      for (MCRegister Q : domain(Other.reg())) {
        if (TRI->regsOverlap(P, Q) ||
            Matrix->checkRegMaskInterference(Other, Q) ||
            Matrix->checkRegUnitInterference(Other, Q))
          continue;
        auto Displaced = blockers(Other, Q);
        if (llvm::any_of(Displaced, [&](Register R) {
              return !LIS->getInterval(R).isSpillable();
            }))
          continue;
        Matrix->unassign(Other);
        for (Register R : Displaced) {
          const auto &Victim = LIS->getInterval(R);
          Matrix->unassign(Victim);
          LiveRangeEdit Edit(&Victim, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
          spiller().spill(Edit);
          ++NumSpills;
        }
        Matrix->assign(Other, Q);
        return P;
      }
    }
    return ~0u;
  }
  LiveRangeEdit Edit(&LI, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
  spiller().spill(Edit);
  ++NumSpills;
  return MCRegister();
}

// A cursor can stay in BC for a bytewise transfer if the block copy
// would otherwise move it into a fixed pair and back.
static unsigned cursorCopyLength(const MachineInstr &MI, Register Cursor,
                                 MCRegister Pair) {
  const auto *Count = MI.getPrevNode();
  if (!Count || Count->getOpcode() != Z80::LD16ri ||
      Count->getOperand(0).getReg() != Z80::BC ||
      !Count->getOperand(1).isImm() || MI.hasOrderedMemoryRef())
    return 0;
  auto Length = Count->getOperand(1).getImm();
  if (Length <= 0 || Length > UINT16_MAX)
    return 0;
  auto Transfers = [](const MachineInstr *Copy, Register Dst, Register Src,
                      bool Input) {
    for (unsigned I = 0; I != 2 && Copy && Copy->isFullCopy(); ++I) {
      if (Copy->getOperand(0).getReg() == Dst &&
          Copy->getOperand(1).getReg() == Src)
        return true;
      Copy = Input ? Copy->getPrevNode() : Copy->getNextNode();
    }
    return false;
  };
  if (!Transfers(Count->getPrevNode(), Pair, Cursor, true) ||
      !Transfers(MI.getNextNode(), Cursor, Pair, false))
    return 0;
  return Length;
}

/// Free a primary pair for a profitable cursor loop, returning true after
/// splitting the cursor. Failed repairs restore the original placements.
bool Z80RegisterAllocator::relocateLoopBlockers(
    const LiveInterval &LI, MCRegister Original,
    SmallVectorImpl<Register> &NewRegs) {
  SmallPtrSet<MachineLoop *, 8> Seen;
  unsigned Remaining = 512;
  for (const auto &MI : MRI->reg_nodbg_instructions(LI.reg())) {
    auto *Loop = SA->Loops.getLoopFor(MI.getParent());
    if (!Loop || !Seen.insert(Loop).second)
      continue;
    if (Seen.size() > 8)
      break;
    auto *Entry = Loop->getLoopPredecessor();
    if (!Entry || Loop->getNumBlocks() > MaxLoopScan ||
        !LI.liveAt(LIS->getMBBEndIdx(Entry).getPrevSlot()) ||
        !LI.liveAt(LIS->getMBBStartIdx(Loop->getHeader())))
      continue;
    auto *RC = TRI->getLargestLegalSuperClass(MRI->getRegClass(LI.reg()), *MF);
    for (const auto &Use : MRI->reg_nodbg_instructions(LI.reg()))
      if (RC && Loop->contains(Use.getParent()))
        RC = Use.getRegClassConstraintEffectForVReg(
            LI.reg(), RC, ST->getInstrInfo(), TRI, true);
    if (!RC)
      continue;
    auto Choices = domain(LI.reg(), RC);
    llvm::erase_if(Choices,
                   [](MCRegister P) { return !Z80::G16RegClass.contains(P); });
    for (const auto &Placement : loopPlacements(LI, *Loop, Original, Choices)) {
      MCRegister Target = Placement.Reg;
      double Budget = Placement.Saving, TimeBudget = Placement.TimeSaving;
      SmallVector<std::pair<double, MCRegister>, 12> Costs;
      SmallVector<Register, 8> Blockers;
      bool Legal = true;
      unsigned Scanned = 0;
      std::optional<int> ScalarExtraBytes;
      double ScalarSaving = 0;
      std::optional<Z80::Timing> Time;
      bool CanReuse =
          TimeBudget && Original == Z80::BC && ST->enableMachineScheduler();
      for (auto *MBB : Loop->blocks()) {
        SlotIndex Begin = LIS->getMBBStartIdx(MBB);
        SlotIndex End = LIS->getMBBEndIdx(MBB);
        for (MCRegUnitMaskIterator U(Target, TRI); U.isValid(); ++U) {
          auto [Unit, Mask] = *U;
          auto *Range = unitRange(LI, Mask);
          if (!Range)
            continue;
          for (auto Segment = Range->find(Begin);
               Segment != Range->end() && Segment->start < End; ++Segment) {
            SlotIndex Start = std::max(Begin, Segment->start);
            SlotIndex Stop = std::min(End, Segment->end);
            if (LIS->getRegUnit(Unit).overlaps(Start, Stop))
              Legal = false;
            auto At = Matrix->getLiveUnions()[static_cast<unsigned>(Unit)].find(
                Start);
            for (; At.valid() && At.start() < Stop; ++At) {
              Register R = At.value()->reg();
              if (!llvm::is_contained(Blockers, R))
                Blockers.push_back(R);
            }
          }
        }
        for (const auto &Inst : *MBB) {
          if (++Scanned > MaxLoopScan) {
            Legal = false;
            break;
          }
          if (CanReuse && Inst.getOpcode() == Z80::LDIR16) {
            unsigned N = cursorCopyLength(Inst, LI.reg(), Target);
            if (!Time)
              Time.emplace(*ST);
            if (!N || !Time->available()) {
              ScalarExtraBytes.reset();
              CanReuse = false;
            } else {
              // Each byte needs two accesses and two increments. LDIR
              // needs a count load and two pair transfers.
              ScalarExtraBytes =
                  ScalarExtraBytes.value_or(0) + int(4 * N) - (3 + 2 + 4);
              double Freq = MBFI->getBlockFreqRelativeToEntryBlock(MBB);
              double Counted = 4 * Time->cycles(Z80::LD8gg) +
                               Time->loadPairImmediate() + Time->repeat(N);
              ScalarSaving += Freq * (Counted - Time->scalarCopy(N, 2 * N));
            }
          }
          if (!Inst.isDebugInstr() &&
              LI.liveAt(LIS->getInstructionIndex(Inst).getRegSlot()))
            for (const auto &MO : Inst.operands())
              if (MO.isRegMask() && MO.clobbersPhysReg(Target))
                Legal = false;
        }
        if (!Legal || Blockers.size() > 8)
          break;
      }
      if (!Legal || Blockers.empty() || Blockers.size() > 8)
        continue;
      // Retaining the constant in its original pair saves a reload
      // only on the path that uses it. Charge both paths at their own
      // frequencies when the two layouts have equal size.
      if (ScalarExtraBytes && *ScalarExtraBytes <= 3) {
        for (Register R : Blockers) {
          auto *Def = MRI->getUniqueVRegDef(R);
          if (!Def || Def->getOpcode() != Z80::LD16ri ||
              !Def->getOperand(1).isImm() || VRM->getPhys(R) != Target)
            continue;
          for (const auto &MI : reverse(*Entry)) {
            if (++Scanned > MaxLoopScan)
              break;
            if (!MI.modifiesRegister(Target, TRI))
              continue;
            if (MI.getOpcode() == Z80::LD16ri &&
                MI.getOperand(0).getReg() == Target &&
                MI.getOperand(1).isIdenticalTo(Def->getOperand(1))) {
              Budget -= 3 - *ScalarExtraBytes;
              TimeBudget -=
                  ScalarSaving +
                  Time->loadPairImmediate() *
                      MBFI->getBlockFreqRelativeToEntryBlock(Def->getParent());
            }
            break;
          }
          break;
        }
        if (Budget < 0 || (Budget == 0 && TimeBudget <= 0))
          continue;
      }
      SmallVector<Register, 8> DirectBlockers = Blockers;
      auto SpillCheapBlocker = [&] {
        if (DirectBlockers.size() != 1)
          return false;
        Register R = DirectBlockers.front();
        auto &Other = LIS->getInterval(R);
        if (!Other.isSpillable() ||
            TRI->getSpillSize(*MRI->getRegClass(R)) != 1)
          return false;
        bool Bytes = OptSize || ST->hasEZ80Ops();
        double SpillCost = MF->getFrameInfo().hasStackObjects()
                               ? 0 : (Bytes ? 16 : 80);
        unsigned Uses = 0;
        for (const auto &Use : MRI->reg_nodbg_instructions(R)) {
          if (++Uses > 64)
            return false;
          if (Use.isDebugInstr() || Use.isKill() || Use.isImplicitDef())
            continue;
          unsigned Accesses = unsigned(Use.readsRegister(R, TRI)) +
                              unsigned(Use.modifiesRegister(R, TRI));
          SpillCost += frequency(Use) * Accesses * (Bytes ? 3 : 19);
        }
        if (SpillCost * 2 >= Budget)
          return false;
        MCRegister OldReg = VRM->getPhys(R);
        Matrix->unassign(Other);
        if (!split(LI, NewRegs, false, Original, true)) {
          Matrix->assign(Other, OldReg);
          return false;
        }
        // Splitting reserves the cursor's pair before spill reloads can use it.
        LiveRangeEdit Edit(&Other, NewRegs, *MF, *LIS, VRM, this, &DeadRemats);
        spiller().spill(Edit);
        ++NumSpills;
        return true;
      };
      // Freeing a pair may require relocating a byte whose destination is also
      // occupied. Include the shortest available relocation chain within the
      // neighborhood and search budgets.
      SmallVector<MCRegister, 8> Old;
      struct Option {
        double Cost;
        double Time;
        MCRegister Reg;
      };
      SmallVector<SmallVector<Option, 12>, 8> Options;
      for (unsigned N = 0; N != Blockers.size(); ++N) {
        Register R = Blockers[N];
        Old.push_back(VRM->getPhys(R));
        Costs.clear();
        Costs.emplace_back(0, Old.back());
        // The original pair still carries the cursor outside this loop.
        bool Local = llvm::all_of(MRI->reg_nodbg_instructions(R),
                                  [&](const MachineInstr &Use) {
                                    return Loop->contains(Use.getParent());
                                  });
        for (MCRegister P : domain(R))
          if (!TRI->regsOverlap(P, Target) &&
              (Local || !TRI->regsOverlap(P, Original)))
            Costs.emplace_back(0, P);
        auto Times = Costs;
        accessCosts(R, Costs);
        if (TimeBudget)
          accessCosts(R, Times, nullptr, Register(), true);
        Options.emplace_back();
        for (unsigned I = 1; I != Costs.size(); ++I)
          Options.back().push_back({Costs[I].first - Costs.front().first,
                                    Times[I].first - Times.front().first,
                                    Costs[I].second});
        llvm::stable_sort(Options.back(), [](auto A, auto B) {
          return std::tie(A.Cost, A.Time) < std::tie(B.Cost, B.Time);
        });
        SmallVector<Register, 8> Extra;
        unsigned BestCount = 9;
        for (auto [Cost, Time, P] : Options.back()) {
          const auto &Other = LIS->getInterval(R);
          if (Matrix->checkRegMaskInterference(Other, P) ||
              Matrix->checkRegUnitInterference(Other, P))
            continue;
          auto More = blockers(Other, P);
          llvm::erase_if(More, [&](Register B) {
            return llvm::is_contained(Blockers, B);
          });
          if (More.size() < BestCount && More.size() + Blockers.size() <= 8) {
            Extra = std::move(More);
            BestCount = Extra.size();
          }
        }
        if (BestCount == 9) {
          Legal = false;
          break;
        }
        Blockers.append(Extra);
      }
      if (!Legal) {
        if (SpillCheapBlocker())
          return true;
        continue;
      }
      for (Register R : Blockers)
        Matrix->unassign(LIS->getInterval(R));
      auto Place = [&](auto &&Self, unsigned N, double Cost,
                       double Time) -> bool {
        if (!Remaining)
          return false;
        --Remaining;
        // At equal size the recurring transfers must also pay for moving
        // the other live ranges, including their uses outside the loop.
        if (N == Blockers.size())
          return Cost + 1e-6 < Budget ||
                 (TimeBudget && Cost == Budget && Time < TimeBudget);
        auto &Other = LIS->getInterval(Blockers[N]);
        for (auto [Extra, Delay, P] : Options[N]) {
          if (Matrix->checkInterference(Other, P) != LiveRegMatrix::IK_Free)
            continue;
          Matrix->assign(Other, P);
          if (Self(Self, N + 1, Cost + Extra, Time + Delay))
            return true;
          Matrix->unassign(Other);
        }
        return false;
      };
      bool Placed = Place(Place, 0, 0, 0);
      if (Placed && split(LI, NewRegs, false, Original, true)) {
        for (unsigned I = 0; I != Blockers.size(); ++I)
          NumReassigned += VRM->getPhys(Blockers[I]) != Old[I];
        return true;
      }
      for (Register R : Blockers)
        if (VRM->hasPhys(R))
          Matrix->unassign(LIS->getInterval(R));
      for (unsigned I = 0; I != Blockers.size(); ++I)
        Matrix->assign(LIS->getInterval(Blockers[I]), Old[I]);
      if (SpillCheapBlocker())
        return true;
      if (!Remaining)
        return false;
    }
  }
  return false;
}

// A short cursor between accesses to resident pointers can use the open bank
// for its load, increment and final byte export. Price the exchanges at the
// boundaries of the sequence after the neighbouring assignments are known.
void Z80RegisterAllocator::refineBankCursors() {
  if (!ST->useAlternateRegs() || !ST->is16Bit() || ST->hasEZ80Ops())
    return;
  auto Placement = [&](Register R) -> MCRegister {
    if (R.isPhysical())
      return R.asMCReg();
    return VRM->hasPhys(R) ? VRM->getPhys(R) : MCRegister();
  };
  auto Access = [&](MachineInstr &MI) -> Register {
    switch (MI.getOpcode()) {
    case Z80::BANK_LD8pa:
    case Z80::BANK_LD8pi:
      return MI.getOperand(0).getReg();
    case Z80::BANK_LD8ap:
      return MI.getOperand(1).getReg();
    default:
      return Register();
    }
  };
  for (auto &MBB : *MF)
    for (auto &Load : MBB) {
      if (Load.getOpcode() != Z80::BANK_LD16rm ||
          Load.getIterator() == MBB.begin())
        continue;
      Register R = Load.getOperand(0).getReg();
      if (!R.isVirtual() || !VRM->hasPhys(R) ||
          !Z80::R16RegClass.contains(VRM->getPhys(R)))
        continue;
      auto *Before = Load.getPrevNode();
      auto Prev = Access(*Before);
      if (!Prev || !Z80::ALT16RegClass.contains(Placement(Prev))) {
        // A masked update of private state can start with the cursor load.
        // Keeping the whole update in the bank lets interrupt state promotion
        // remove both memory transfers once it proves ownership.
        if (!MF->getTarget().getMCSubtargetInfo().hasFeature(
                Z80::FeatureWholeProgramInterruptABI) ||
            !Load.getOperand(1).isGlobal() ||
            !Load.getOperand(1).getGlobal()->hasLocalLinkage())
          continue;
        while (Before && (Before->isCopy() || Before->isDebugInstr() ||
                          (Before->isInlineAsm() &&
                           !Before->getOperand(0).getSymbolName()[0])))
          Before = Before->getPrevNode();
        if (!Before || Before->getOpcode() != Z80::DI)
          continue;
      }
      bool Shared = false;
      unsigned Operands = 1;
      auto It = std::next(Load.getIterator());
      for (unsigned I = 0; It != MBB.end() && I != 12; ++It, ++I) {
        if (It->isFullCopy() &&
            Placement(It->getOperand(0).getReg()) == Z80::A &&
            Placement(It->getOperand(1).getReg()) == Z80::A)
          continue;
        if (It->getOpcode() == Z80::BANK_LD16mr &&
            It->getOperand(1).getReg() == R) {
          ++Operands;
          break;
        }
        if (Register P = Access(*It)) {
          if (P == R)
            ++Operands;
          else if (Z80::ALT16RegClass.contains(Placement(P)))
            Shared = true;
          else
            break;
        } else if ((It->getOpcode() == Z80::BANK_INCL16 ||
                    It->getOpcode() == Z80::BANK_DECL16) &&
                   It->getOperand(0).getReg() == R)
          Operands += 2;
        else if (It->isCopy() &&
                 Placement(It->getOperand(0).getReg()) == Z80::A &&
                 It->getOperand(1).getReg() == R &&
                 It->getOperand(1).getSubReg()) {
          ++Operands;
          break;
        } else
          break;
      }
      if (!Shared || !llvm::hasNItems(MRI->reg_nodbg_operands(R), Operands))
        continue;
      auto &LI = LIS->getInterval(R);
      MCRegister Best;
      for (MCRegister P : domain(R)) {
        if (!Z80::ALT16RegClass.contains(P) ||
            Matrix->checkInterference(LI, P) != LiveRegMatrix::IK_Free)
          continue;
        bool NeedsSave = false;
        for (const MCPhysReg *CSR = TRI->getCalleeSavedRegs(MF); *CSR; ++CSR)
          if (TRI->regsOverlap(P, *CSR) && !MRI->isPhysRegUsed(*CSR) &&
              !Matrix->isPhysRegUsed(*CSR))
            NeedsSave = true;
        if (!NeedsSave && (!Best || P == Z80::HL_ALT))
          Best = P;
      }
      if (Best) {
        Matrix->unassign(LI);
        Matrix->assign(LI, Best);
      }
    }
}

/// Place profitable loop portions of allocated cursors in primary pairs.
/// Revisit each original range once, retaining assignments outside each loop
/// and charging entry and exit transfers before splitting.
void Z80RegisterAllocator::refineIndexLoops() {
  if (!IndexLoopRegions || SA->Loops.empty())
    return;
  SmallVector<std::pair<double, Register>, 16> Candidates;
  for (unsigned I = 0; I != MRI->getNumVirtRegs(); ++I) {
    Register R = Register::index2VirtReg(I);
    if (VRM->hasPhys(R) &&
        (Z80::I16RegClass.contains(VRM->getPhys(R)) ||
         Z80::ALT16RegClass.contains(VRM->getPhys(R)) ||
         Z80::G16RegClass.contains(VRM->getPhys(R))) &&
        LIS->hasInterval(R) && !LIS->getInterval(R).empty() &&
        LIS->getInterval(R).isSpillable() &&
        llvm::any_of(MRI->reg_nodbg_instructions(R), [&](const auto &MI) {
          if (!SA->Loops.getLoopFor(MI.getParent()))
            return false;
          if (Z80::I16RegClass.contains(VRM->getPhys(R)) ||
              Z80::ALT16RegClass.contains(VRM->getPhys(R)))
            return MI.mayLoadOrStore();
          MCRegister Other = fixedCopyPair(MI, R);
          return Other && Other != VRM->getPhys(R);
        })) {
      double Cost = 0;
      MCRegister P = VRM->getPhys(R);
      for (const auto &MI : MRI->reg_nodbg_instructions(R)) {
        if (!SA->Loops.getLoopFor(MI.getParent()))
          continue;
        if (MCRegister Fixed = fixedCopyPair(MI, R)) {
          bool Incoming = MI.getOperand(0).getReg() == R;
          Cost += frequency(MI) * transferCost(Incoming ? P : Fixed,
                                               Incoming ? Fixed : P,
                                               MI.getOperand(1).isKill());
        }
        if (!MI.mayLoadOrStore())
          continue;
        for (unsigned Op = 0; Op != MI.getNumExplicitOperands(); ++Op)
          if (MI.getOperand(Op).isReg() && MI.getOperand(Op).getReg() == R)
            Cost += frequency(MI) *
                    extraAccessCost(MI, Op, P, OptSize || ST->hasEZ80Ops());
      }
      Candidates.emplace_back(Cost, R);
    }
  }
  llvm::stable_sort(Candidates, [](const auto &A, const auto &B) {
    return A.first > B.first;
  });
  bool Changed = false;
  unsigned RepairAttempts = 0;
  for (auto [Cost, R] : Candidates) {
    if (!VRM->hasPhys(R) || !LIS->hasInterval(R) || LIS->getInterval(R).empty())
      continue;
    auto &LI = LIS->getInterval(R);
    MCRegister Original = VRM->getPhys(R);
    Matrix->unassign(LI);
    Matrix->invalidateVirtRegs();
    SmallVector<Register, 8> NewRegs;
    // Terminal split stages bound reallocation of these repaired ranges.
    if (split(LI, NewRegs, false, Original, true) ||
        (RepairAttempts++ < 4 && relocateLoopBlockers(LI, Original, NewRegs)))
      Changed = true;
    else
      Matrix->assign(LI, Original);
  }
  if (Changed) {
    // Re-seeding also includes ranges queued by the live-range edit callbacks.
    Queue = {};
    allocatePhysRegs();
  }
}

/// Merge full-register copies whose overlapping values are equal.
void Z80RegisterAllocator::coalesceCopies() {
  SmallVector<std::pair<Register, Register>, 16> Copies;
  for (const auto &MBB : *MF)
    for (const auto &MI : MBB)
      if (MI.isCopy() && !MI.getOperand(0).getSubReg() &&
          !MI.getOperand(1).getSubReg() && !MI.getOperand(1).isUndef())
        Copies.emplace_back(MI.getOperand(0).getReg(),
                            MI.getOperand(1).getReg());
  DenseMap<Register, Register> JoinedInto;
  auto Representative = [&](Register R) {
    while (JoinedInto.count(R))
      R = JoinedInto.lookup(R);
    return R;
  };
  for (auto [D, S] : Copies) {
    D = Representative(D);
    S = Representative(S);
    if (!D.isVirtual() || !S.isVirtual() || D == S || !VRM->hasPhys(D) ||
        !VRM->hasPhys(S))
      continue;
    auto &DL = LIS->getInterval(D), &SL = LIS->getInterval(S);
    const auto *RC =
        TRI->getCommonSubClass(MRI->getRegClass(D), MRI->getRegClass(S));
    if (!RC)
      continue;
    DenseMap<const VNInfo *, const VNInfo *> Parent;
    auto Root = [&](const VNInfo *V) {
      while (Parent.count(V) && Parent[V] != V)
        V = Parent[V];
      return V;
    };
    for (const auto &MI : MRI->reg_nodbg_instructions(D)) {
      if (!MI.isCopy() || MI.getOperand(0).getSubReg() ||
          MI.getOperand(1).getSubReg() || MI.getOperand(1).isUndef())
        continue;
      Register To = MI.getOperand(0).getReg(), From = MI.getOperand(1).getReg();
      if (!((To == D && From == S) || (To == S && From == D)))
        continue;
      auto Pos = LIS->getInstructionIndex(MI).getRegSlot();
      auto *DV = LIS->getInterval(To).getVNInfoAt(Pos);
      auto *SV = LIS->getInterval(From).getVNInfoBefore(Pos);
      if (DV && SV)
        Parent[Root(DV)] = Root(SV);
    }
    bool Compatible = true;
    auto A = DL.begin(), B = SL.begin();
    while (A != DL.end() && B != SL.end()) {
      if (A->start < B->end && B->start < A->end &&
          Root(A->valno) != Root(B->valno)) {
        Compatible = false;
        break;
      }
      if (A->end < B->end)
        ++A;
      else
        ++B;
    }
    if (!Compatible)
      continue;
    MCRegister DP = VRM->getPhys(D), SP = VRM->getPhys(S), Chosen;
    SmallVector<std::pair<double, MCRegister>, 2> DCosts{{0, DP}, {0, SP}};
    SmallVector<std::pair<double, MCRegister>, 2> SCosts{{0, DP}, {0, SP}};
    if (DP != SP) {
      accessCosts(D, DCosts, nullptr, S);
      accessCosts(S, SCosts, nullptr, D);
    }
    double OriginalCost = DCosts[0].first + SCosts[1].first;
    if (DP != SP) {
      for (const auto &MI : MRI->reg_nodbg_instructions(D)) {
        auto [Reads, Writes] = MI.readsWritesVirtualRegister(S);
        if (MI.isDebugInstr() || MI.isKill() || MI.isImplicitDef() ||
            (!Reads && !Writes))
          continue;
        if (MI.isCopy() && !MI.getOperand(0).getSubReg() &&
            !MI.getOperand(1).getSubReg()) {
          if (!MI.getOperand(1).isUndef())
            OriginalCost +=
                frequency(MI) *
                transferCost(MI.getOperand(0).getReg() == D ? DP : SP,
                             MI.getOperand(0).getReg() == D ? SP : DP,
                             MI.getOperand(1).isKill());
        } else {
          Compatible = false;
          break;
        }
      }
    }
    if (!Compatible)
      continue;
    Matrix->unassign(DL);
    Matrix->unassign(SL);
    // Saving a boundary copy must also pay for the accesses whose register
    // class becomes narrower. In particular, an index-only complement must
    // not pull a loop back out of its cheaper primary-pair placement.
    double BestCost = OriginalCost;
    for (unsigned I : {1u, 0u}) {
      MCRegister P = DCosts[I].second;
      double Cost = DCosts[I].first + SCosts[I].first;
      if (RC->contains(P) && Cost <= BestCost && (!Chosen || Cost < BestCost) &&
          Matrix->checkInterference(DL, P) == LiveRegMatrix::IK_Free &&
          Matrix->checkInterference(SL, P) == LiveRegMatrix::IK_Free) {
        Chosen = P;
        BestCost = Cost;
      }
    }
    if (!Chosen) {
      Matrix->assign(DL, DP);
      Matrix->assign(SL, SP);
      continue;
    }
    MRI->setRegClass(D, RC);
    MRI->replaceRegWith(S, D);
    JoinedInto[S] = D;
    SmallVector<MachineInstr *, 8> Dead;
    SmallPtrSet<MachineInstr *, 8> SeenDead;
    for (auto &MI : MRI->reg_nodbg_instructions(D))
      if (MI.isCopy() && MI.getOperand(0).getReg() == D &&
          MI.getOperand(1).getReg() == D && !MI.getOperand(0).getSubReg() &&
          !MI.getOperand(1).getSubReg() && SeenDead.insert(&MI).second)
        Dead.push_back(&MI);
    for (auto *MI : Dead) {
      LIS->RemoveMachineInstrFromMaps(*MI);
      MI->eraseFromParent();
    }
    LIS->removeInterval(D);
    LIS->removeInterval(S);
    MRI->clearKillFlags(D);
    auto &Joined = LIS->createAndComputeVirtRegInterval(D);
    SmallVector<LiveInterval *, 4> Components;
    LIS->splitSeparateComponents(Joined, Components);
    VRM->grow();
    Matrix->invalidateVirtRegs();
    Matrix->assign(Joined, Chosen);
    SmallVector<Register, 4> JoinedRegs{D};
    for (auto *Component : Components) {
      Matrix->assign(*Component, Chosen);
      JoinedRegs.push_back(Component->reg());
    }
    auto &LDV = getAnalysis<LiveDebugVariablesWrapperLegacy>().getLDV();
    LDV.splitRegister(S, JoinedRegs, *LIS);
    if (!Components.empty())
      LDV.splitRegister(D, JoinedRegs, *LIS);
  }
}

/// Reuse a dominating spill value while its assigned pair survives every path.
/// Forward loads from private spill slots only when every intervening path
/// preserves both the stored value and its register assignment.
void Z80RegisterAllocator::reuseSpillValues() {
  const auto &TII = *ST->getInstrInfo();
  const auto &MFI = MF->getFrameInfo();
  auto &MDT = getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();
  DenseMap<int, SmallVector<std::pair<MachineInstr *, Register>, 4>> Sources;
  for (auto &MBB : *MF)
    for (auto &MI : MBB) {
      int FI;
      Register Dst = TII.isLoadFromStackSlot(MI, FI);
      bool Load = bool(Dst);
      if (!Load)
        Dst = TII.isStoreToStackSlot(MI, FI);
      if (!Dst || FI < 0 || !MFI.isSpillSlotObjectIndex(FI) || MI.isBundled() ||
          MI.hasOrderedMemoryRef())
        continue;
      if (Dst.isVirtual()) {
        if (!VRM->hasPhys(Dst) ||
            !Z80::R16RegClass.hasSubClassEq(MRI->getRegClass(Dst)))
          continue;
      } else if (!Load || !Z80::R16RegClass.contains(Dst))
        continue;
      MCRegister P = Dst.isVirtual() ? VRM->getPhys(Dst) : Dst.asMCReg();
      auto &Candidates = Sources[FI];
      if (!Load && llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isReg() && MO.isUse() && MO.isUndef();
          }))
        continue;
      if (Load && (Dst.isPhysical() || MRI->hasOneDef(Dst)))
        for (auto [Source, Src] : reverse(Candidates)) {
          if (Src == Dst || !Src.isVirtual() || !VRM->hasPhys(Src) ||
              VRM->getPhys(Src) != P || !MDT.dominates(Source, &MI))
            continue;
          auto &SL = LIS->getInterval(Src);
          if (SL.hasSubRanges() || SL.empty())
            continue;
          SmallVector<std::pair<MachineBasicBlock *,
                                MachineBasicBlock::iterator>, 8> Work;
          SmallPtrSet<MachineBasicBlock *, 16> Seen;
          Work.emplace_back(&MBB, MI.getIterator());
          unsigned Budget = 128;
          bool Safe = true;
          while (Safe && !Work.empty()) {
            auto [Block, End] = Work.pop_back_val();
            bool ReachedSource = false;
            while (End != Block->begin()) {
              auto &Between = *--End;
              if (&Between == Source) {
                ReachedSource = true;
                break;
              }
              if (!Budget-- || Between.isInlineAsm() || Between.isBundled() ||
                  (Between.hasUnmodeledSideEffects() && !Between.isCall())) {
                Safe = false;
                break;
              }
              for (const auto &MO : Between.operands()) {
                if ((MO.isFI() && MO.getIndex() == FI && Between.mayStore()) ||
                    (MO.isRegMask() && MO.clobbersPhysReg(P))) {
                  Safe = false;
                  break;
                }
                if (!MO.isReg() || !MO.isDef())
                  continue;
                Register R = MO.getReg();
                if (R.isVirtual())
                  R = VRM->hasPhys(R) ? Register(VRM->getPhys(R)) : Register();
                if (R && TRI->regsOverlap(R, P)) {
                  Safe = false;
                  break;
                }
              }
              if (!Safe)
                break;
            }
            if (Safe && !ReachedSource) {
              if (Block->pred_empty()) {
                Safe = false;
                break;
              }
              for (auto *Pred : Block->predecessors())
                if (Seen.insert(Pred).second)
                  Work.emplace_back(Pred, Pred->end());
            }
          }
          if (!Safe)
            continue;
          LiveInterval Trial(Src, SL.weight());
          Trial.assign(SL, LIS->getVNInfoAllocator());
          LIS->extendToIndices(Trial, {LIS->getInstructionIndex(MI).getRegSlot()});
          Matrix->unassign(SL);
          bool Free = Matrix->checkInterference(Trial, P) == LiveRegMatrix::IK_Free;
          if (!Free) {
            Matrix->assign(SL, P);
            continue;
          }
          while (MI.getNumOperands() > 1)
            MI.removeOperand(MI.getNumOperands() - 1);
          MI.setDesc(TII.get(TargetOpcode::COPY));
          MI.addOperand(*MF, MachineOperand::CreateReg(Src, false));
          MI.dropMemRefs(*MF);
          MRI->clearKillFlags(Src);
          LIS->removeInterval(Src);
          auto &Extended = LIS->createAndComputeVirtRegInterval(Src);
          Matrix->invalidateVirtRegs();
          Matrix->assign(Extended, P);
          break;
        }
      if (Dst.isVirtual()) {
        if (Candidates.size() == 4)
          Candidates.erase(Candidates.begin());
        Candidates.emplace_back(&MI, Dst);
      }
    }
}

void Z80RegisterAllocator::refine() {
  // Discover connected regions from live-unit overlaps and shared
  // instructions. Querying existing liveness avoids constructing a quadratic
  // interference graph.
  SmallVector<Register, 64> Regs;
  DenseMap<Register, unsigned> Index;
  SmallVector<unsigned, 64> Parent;
  SmallVector<unsigned, 64> Sizes;
  for (unsigned I = 0; I != MRI->getNumVirtRegs(); ++I) {
    Register R = Register::index2VirtReg(I);
    if (VRM->hasPhys(R) && LIS->hasInterval(R) &&
        !LIS->getInterval(R).empty()) {
      Index[R] = Regs.size();
      Parent.push_back(Regs.size());
      Sizes.push_back(1);
      Regs.push_back(R);
    }
  }
  // Bank transitions couple otherwise independent interference components.
  // Search the complete small leaf before splitting it into components.
  if (MF->size() <= 4 && Regs.size() <= 8 &&
      MF->getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion()) {
    search(std::move(Regs), 16384);
    return;
  }
  auto Root = [&](unsigned N) {
    while (Parent[N] != N) {
      Parent[N] = Parent[Parent[N]];
      N = Parent[N];
    }
    return N;
  };
  auto Join = [&](Register A, Register B) {
    auto IA = Index.find(A), IB = Index.find(B);
    if (IA == Index.end() || IB == Index.end())
      return;
    unsigned RA = Root(IA->second), RB = Root(IB->second);
    if (RA != RB) {
      Parent[RA] = RB;
      Sizes[RB] += Sizes[RA];
    }
  };
  // Join instruction edges before querying overlaps. A component that exceeds
  // the search limit cannot shrink into eligibility, so skip its outgoing
  // queries. Small components still query all occupied units to retain edges
  // into oversized components.
  for (const auto &MBB : *MF)
    for (const auto &MI : MBB) {
      if (MI.isKill() || MI.isImplicitDef() || MI.isDebugInstr())
        continue;
      Register First;
      for (const auto &MO : MI.operands())
        if (MO.isReg() && MO.getReg().isVirtual()) {
          if (First)
            Join(First, MO.getReg());
          First = MO.getReg();
        }
    }
  SmallVector<MCRegUnit, 16> OccupiedUnits;
  for (unsigned U = 0; U != TRI->getNumRegUnits(); ++U)
    if (!Matrix->getLiveUnions()[U].empty())
      OccupiedUnits.push_back(MCRegUnit(U));
  for (unsigned I = 0; I != Regs.size(); ++I) {
    if (Sizes[Root(I)] > 8)
      continue;
    Register R = Regs[I];
    const auto &LI = LIS->getInterval(R);
    for (MCRegUnit U : OccupiedUnits)
      for (const auto *Other : Matrix->query(LI, U).interferingVRegs())
        Join(R, Other->reg());
  }
  SmallVector<SmallVector<Register, 8>, 16> Regions(Regs.size());
  for (unsigned I = 0; I != Regs.size(); ++I)
    Regions[Root(I)].push_back(Regs[I]);
  for (auto &Region : Regions)
    if (!Region.empty() && Region.size() <= 8)
      search(std::move(Region), 16384);
}

/// Reassign costly registers with the ranges needed to relocate their blockers.
/// Each search retains all outside assignments and accepts only a lower-cost
/// feasible arrangement. Bounded neighborhoods also cover large interference
/// components that cannot be searched as a whole.
void Z80RegisterAllocator::refinePlacementRegions() {
  struct Proposal {
    Register R;
    MCRegister Target;
    double Saving;
  };
  SmallVector<Proposal, 32> Proposals;
  for (unsigned I = 0; I != MRI->getNumVirtRegs(); ++I) {
    Register R = Register::index2VirtReg(I);
    if (!VRM->hasPhys(R) || !LIS->hasInterval(R) ||
        LIS->getInterval(R).empty())
      continue;
    MCRegister Current = VRM->getPhys(R);
    bool PairCopy = Z80::G16RegClass.contains(Current) &&
                    llvm::any_of(MRI->reg_nodbg_instructions(R),
                                 [&](const MachineInstr &MI) {
      if (!MI.isFullCopy() || MI.getOperand(1).isUndef())
        return false;
      Register Other = MI.getOperand(MI.getOperand(0).getReg() == R ? 1 : 0)
                           .getReg();
      return Other.isVirtual() && VRM->hasPhys(Other) &&
             Z80::G16RegClass.contains(VRM->getPhys(Other)) &&
             VRM->getPhys(Other) != Current;
    });
    if (!isIndex(Current) &&
        !Z80::ALT16RegClass.contains(Current) && !PairCopy)
      continue;
    const auto &LI = LIS->getInterval(R);
    SmallVector<std::pair<double, MCRegister>, 12> Costs;
    for (MCRegister P : domain(R))
      if (!Matrix->checkRegMaskInterference(LI, P) &&
          !Matrix->checkRegUnitInterference(LI, P))
        Costs.emplace_back(0, P);
    if (Costs.size() < 2)
      continue;
    accessCosts(R, Costs);
    auto At =
        llvm::find_if(Costs, [&](const auto &C) { return C.second == Current; });
    if (At == Costs.end())
      continue;
    double Original = At->first;
    for (auto [Cost, P] : Costs)
      if (Cost + 1e-6 < Original &&
          (Z80::G16RegClass.contains(P) || Z80::G8RegClass.contains(P)))
        Proposals.push_back({R, P, Original - Cost});
  }
  llvm::stable_sort(Proposals, [](const Proposal &A, const Proposal &B) {
    return A.Saving > B.Saving;
  });
  unsigned Attempts = 0;
  for (const Proposal &Candidate : Proposals) {
    Register R = Candidate.R;
    MCRegister Target = Candidate.Target;
    if (Attempts == 16 || !RemainingStates)
      break;
    auto &LI = LIS->getInterval(R);
    if (VRM->getPhys(R) == Target)
      continue;
    auto Region = blockers(LI, Target);
    llvm::erase_if(Region, [&](Register B) { return B == R; });
    if (Region.size() > 7)
      continue;
    Region.push_back(R);
    // Relocating a byte can require moving a second byte before its pair is
    // free. Include those indirect blockers as well as the direct ones.
    // Prefer short relocation chains so the existing search budget can
    // examine the resulting combinations.
    bool Valid = true;
    for (unsigned N = 0; N != Region.size(); ++N) {
      Register Other = Region[N];
      if (Other == R)
        continue;
      const auto &OtherLI = LIS->getInterval(Other);
      SmallVector<std::pair<double, MCRegister>, 12> Costs;
      for (MCRegister P : domain(Other))
        if (P != VRM->getPhys(Other) &&
            !interferes(LI, Target, OtherLI, P, *TRI) &&
            !Matrix->checkRegMaskInterference(OtherLI, P) &&
            !Matrix->checkRegUnitInterference(OtherLI, P))
          Costs.emplace_back(0, P);
      accessCosts(Other, Costs);
      SmallVector<Register, 8> Best;
      unsigned BestCount = 9;
      double BestCost = std::numeric_limits<double>::infinity();
      for (auto [Cost, P] : Costs) {
        auto Extra = blockers(OtherLI, P);
        llvm::erase_if(Extra,
                       [&](Register B) { return llvm::is_contained(Region, B); });
        if (Extra.size() + Region.size() > 8)
          continue;
        if (Extra.size() < BestCount ||
            (Extra.size() == BestCount && Cost < BestCost)) {
          BestCount = Extra.size();
          BestCost = Cost;
          Best = std::move(Extra);
        }
      }
      if (BestCount == 9) {
        Valid = false;
        break;
      }
      Region.append(Best);
    }
    if (Valid) {
      ++Attempts;
      search(std::move(Region), 512, Register(),
             Z80::I8RegClass.contains(VRM->getPhys(R)));
    }
  }
}

// Reconsider index placements using the spill accesses left by allocation.
// Retain all other assignments and move each affected range at most once.
void Z80RegisterAllocator::refineSpillAccesses() {
  if (!ST->is16Bit() || ST->hasEZ80Ops())
    return;
  const auto &TII = *ST->getInstrInfo();
  SmallDenseSet<Register, 16> Seen;
  for (auto &MBB : *MF)
    for (auto &MI : MBB) {
      int FI;
      Register R = TII.isLoadFromStackSlot(MI, FI);
      if (!R)
        R = TII.isStoreToStackSlot(MI, FI);
      if (!R.isVirtual() || !VRM->hasPhys(R) ||
          !Z80::I16RegClass.contains(VRM->getPhys(R)) || !Seen.insert(R).second)
        continue;
      MCRegister Old = VRM->getPhys(R);
      SmallVector<std::pair<double, MCRegister>, 12> Costs = {{0.0, Old}};
      for (MCRegister P : domain(R))
        if (!isIndex(P) && !Z80::ALT16RegClass.contains(P))
          Costs.emplace_back(0.0, P);
      if (Costs.size() == 1)
        continue;
      // Spilling another range can replace this range's defining copy with a
      // stack reload. Recompute its placement cost to include scratch saves
      // introduced by the reload.
      accessCosts(R, Costs);
      double Best = Costs.front().first;
      MCRegister Chosen = Old;
      auto &LI = LIS->getInterval(R);
      Matrix->unassign(LI);
      for (auto [Cost, P] : drop_begin(Costs))
        if (Cost < Best &&
            Matrix->checkInterference(LI, P) == LiveRegMatrix::IK_Free) {
          Best = Cost;
          Chosen = P;
        }
      Matrix->assign(LI, Chosen);
      NumReassigned += Chosen != Old;
    }
}

// Choose spill-source placements that let a following reload reuse its value.
// Preserve legal assignments and charge changes against their saved transfers.
void Z80RegisterAllocator::refineSpillTransfers() {
  if (!ST->is16Bit() || ST->hasEZ80Ops())
    return;
  const auto &TII = *ST->getInstrInfo();
  const auto &MFI = MF->getFrameInfo();
  DenseSet<Register> Changed;
  auto Defines = [&](const MachineInstr &MI, MCRegister P) {
    return llvm::any_of(MI.defs(), [&](const MachineOperand &MO) {
      if (!MO.isReg())
        return false;
      Register R = MO.getReg();
      if (R.isVirtual())
        R = VRM->hasPhys(R) ? Register(VRM->getPhys(R)) : Register();
      return R && TRI->regsOverlap(R, P);
    });
  };
  for (auto &MBB : *MF)
    for (auto &Load : MBB) {
      bool Pair = Load.getOpcode() == Z80::LD88ro;
      if (!Pair && Load.getOpcode() != Z80::LD8ro &&
          Load.getOpcode() != Z80::LD8go)
        continue;
      int FI;
      Register Dst = TII.isLoadFromStackSlot(Load, FI);
      if (!Dst.isVirtual() || !VRM->hasPhys(Dst) || FI < 0 ||
          !MFI.isSpillSlotObjectIndex(FI) || Load.isBundled() ||
          (!Load.memoperands_empty() && Load.hasOrderedMemoryRef()))
        continue;
      MCRegister P = VRM->getPhys(Dst);
      auto Scan = Load.getIterator();
      for (unsigned N = 0; Scan != MBB.begin() && N != 16; ++N) {
        auto &MI = *--Scan;
        if (MI.isCall() || MI.isInlineAsm() || MI.isTerminator() ||
            MI.isBundled() || MI.hasUnmodeledSideEffects() ||
            (!MI.memoperands_empty() && MI.hasOrderedMemoryRef()))
          break;
        int OtherFI;
        Register Src = TII.isStoreToStackSlot(MI, OtherFI);
        if (Src && OtherFI == FI) {
          if (!Src.isVirtual() || !VRM->hasPhys(Src) ||
              Changed.contains(Src) || MI.getOperand(2).isUndef() ||
              (Pair ? MI.getOpcode() != Z80::LD88or
                    : MI.getOpcode() != Z80::LD8or &&
                          MI.getOpcode() != Z80::LD8og) ||
              !MRI->getRegClass(Src)->contains(P))
            break;
          MCRegister Old = VRM->getPhys(Src);
          if (Old == P ||
              llvm::any_of(make_range(std::next(Scan), Load.getIterator()),
                           [&](const MachineInstr &Between) {
                             return llvm::any_of(Between.defs(),
                                 [&](const MachineOperand &MO) {
                                   return MO.isReg() && MO.getReg() == Src;
                                 });
                           }))
            break;
          SmallVector<std::pair<double, MCRegister>, 12> Costs =
              {{0.0, Old}, {0.0, P}};
          accessCosts(Src, Costs);
          unsigned Reload = OptSize ? (Pair ? 6 : 3) : (Pair ? 38 : 19);
          Reload += extraAccessCost(Load, 0, P, OptSize);
          if (isIndex(P))
            Reload += OptSize ? 1 : 4;
          // An unchanged placement can already forward the value through a
          // copy. Charge a stack reload only when an intervening definition
          // destroys that value.
          if (llvm::none_of(make_range(std::next(Scan), Load.getIterator()),
                            [&](const MachineInstr &Between) {
                              return Defines(Between, Old);
                            }))
            Reload = std::min(Reload, transferCost(P, Old, false));
          if (Costs[1].first >= Costs[0].first + frequency(Load) * Reload)
            break;
          auto &LI = LIS->getInterval(Src);
          Matrix->unassign(LI);
          bool Free = Matrix->checkInterference(LI, P) == LiveRegMatrix::IK_Free;
          Matrix->assign(LI, Free ? P : Old);
          if (Free) {
            Changed.insert(Src);
            ++NumReassigned;
          }
          break;
        }
        if (MI.mayStore() &&
            (!Src || OtherFI < 0 || !MFI.isSpillSlotObjectIndex(OtherFI)))
          break;
        if (Defines(MI, P))
          break;
      }
    }
}

void Z80RegisterAllocator::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesCFG();
  AU.addRequired<AAResultsWrapperPass>();
  AU.addPreserved<AAResultsWrapperPass>();
  AU.addRequired<LiveIntervalsWrapperPass>();
  AU.addPreserved<LiveIntervalsWrapperPass>();
  AU.addPreserved<SlotIndexesWrapperPass>();
  AU.addRequired<LiveDebugVariablesWrapperLegacy>();
  AU.addPreserved<LiveDebugVariablesWrapperLegacy>();
  AU.addRequired<LiveStacksWrapperLegacy>();
  AU.addPreserved<LiveStacksWrapperLegacy>();
  AU.addRequired<ProfileSummaryInfoWrapperPass>();
  AU.addRequired<MachineBlockFrequencyInfoWrapperPass>();
  AU.addPreserved<MachineBlockFrequencyInfoWrapperPass>();
  AU.addRequired<MachineDominatorTreeWrapperPass>();
  AU.addRequiredID(MachineDominatorsID);
  AU.addPreservedID(MachineDominatorsID);
  AU.addRequired<MachineLoopInfoWrapperPass>();
  AU.addPreserved<MachineLoopInfoWrapperPass>();
  AU.addRequired<VirtRegMapWrapperLegacy>();
  AU.addPreserved<VirtRegMapWrapperLegacy>();
  AU.addRequired<MachineRegisterClassInfoWrapperPass>();
  AU.addRequired<LiveRegMatrixWrapperLegacy>();
  AU.addPreserved<LiveRegMatrixWrapperLegacy>();
  MachineFunctionPass::getAnalysisUsage(AU);
}

bool Z80RegisterAllocator::runOnMachineFunction(MachineFunction &Func) {
  auto Arch = Func.getTarget().getTargetTriple().getArch();
  if (Arch != Triple::z80 && Arch != Triple::ez80)
    reportFatalUsageError("-regalloc=z80 requires a Z80 or eZ80 target");
  MF = &Func;
  ST = &MF->getSubtarget<Z80Subtarget>();
  OptSize = MF->getFunction().hasOptSize();
  ExchangeLatency = CopyLatency = AccessLatency = 0;
  if (ST->useAlternateRegs() && ST->enableMachineScheduler() &&
      !MF->getFunction().hasFnAttribute(Attribute::Naked) &&
      MF->getFunction().getCallingConv() != CallingConv::PreserveAll) {
    TargetSchedModel Model;
    Model.init(ST);
    if (Model.hasInstrSchedModel()) {
      ExchangeLatency = Model.computeInstrLatency(Z80::EXAF);
      CopyLatency = Model.computeInstrLatency(Z80::LD8gg);
      AccessLatency = Model.computeInstrLatency(Z80::LD8go);
    }
  }
  unsigned Mode = unsigned(OptSize) | (unsigned(ST->hasEZ80Ops()) << 1) |
                  (unsigned(ST->is24Bit()) << 2) |
                  (unsigned(ST->hasIndexHalfRegs()) << 3);
  if (CopyCostMode != Mode) {
    CopyCosts.fill(0);
    CopyCostMode = Mode;
  }
  RemainingStates = SearchBudget;
  MBFI = &getAnalysis<MachineBlockFrequencyInfoWrapperPass>().getMBFI();
  auto &MDT = getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();
  auto &Loops = getAnalysis<MachineLoopInfoWrapperPass>().getLI();
  RegAllocBase::init(
      getAnalysis<VirtRegMapWrapperLegacy>().getVRM(),
      getAnalysis<LiveIntervalsWrapperPass>().getLIS(),
      getAnalysis<LiveRegMatrixWrapperLegacy>().getLRM(),
      getAnalysis<MachineRegisterClassInfoWrapperPass>().getRCI());
  chooseAccumulatorInputs();
  VirtRegAuxInfo VRAI(*MF, *LIS, *VRM, Loops, *MBFI,
                      &getAnalysis<ProfileSummaryInfoWrapperPass>().getPSI());
  VRAI.calculateSpillWeightsAndHints();
  SpillerInstance.reset(createInlineSpiller(
      {*LIS, getAnalysis<LiveStacksWrapperLegacy>().getLS(), MDT, *MBFI}, *MF,
      *VRM, VRAI));
  SA = std::make_unique<SplitAnalysis>(*VRM, *LIS, Loops);
  SE = std::make_unique<SplitEditor>(*SA, *LIS, *VRM, MDT, *MBFI, VRAI);
  allocatePhysRegs();
  refineIndexLoops();
  postOptimization();
  refineSpillAccesses();
  coalesceCopies();
  if (RemainingStates)
    refine();
  if (RemainingStates)
    refinePlacementRegions();
  refineSpillAccesses();
  refineSpillTransfers();
  reuseSpillValues();
  refineBankCursors();
  releaseMemory();
  return true;
}
} // namespace

char Z80RegisterAllocator::ID = 0;
INITIALIZE_PASS_BEGIN(Z80RegisterAllocator, DEBUG_TYPE,
                      "Z80 Register Allocator", false, false)
INITIALIZE_PASS_DEPENDENCY(LiveDebugVariablesWrapperLegacy)
INITIALIZE_PASS_DEPENDENCY(SlotIndexesWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LiveStacksWrapperLegacy)
INITIALIZE_PASS_DEPENDENCY(AAResultsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineDominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineLoopInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(VirtRegMapWrapperLegacy)
INITIALIZE_PASS_DEPENDENCY(MachineRegisterClassInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LiveRegMatrixWrapperLegacy)
INITIALIZE_PASS_DEPENDENCY(ProfileSummaryInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(MachineBlockFrequencyInfoWrapperPass)
INITIALIZE_PASS_END(Z80RegisterAllocator, DEBUG_TYPE, "Z80 Register Allocator",
                    false, false)
FunctionPass *llvm::createZ80RegisterAllocator() {
  return new Z80RegisterAllocator();
}
