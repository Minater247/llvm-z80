//===- Z80MachineScheduler.cpp - Z80 instruction scheduling ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80InstrInfo.h"
#include "Z80TargetMachine.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/MachineScheduler.h"
#include "llvm/CodeGen/RegisterClassInfo.h"

using namespace llvm;

namespace {

static bool canDelay(const MachineInstr &MI) {
  if (MI.isBundled())
    return false;
  switch (MI.getOpcode()) {
  case TargetOpcode::COPY:
    // A partial definition keeps the other lane live. A use of that
    // lane alone need not consume the copied value.
    return MI.getOperand(1).getReg().isVirtual() &&
           MI.getOperand(0).getReg().isVirtual() &&
           !MI.getOperand(0).readsReg();
  case Z80::LD8ri:
  case Z80::LD8r0:
  case Z80::LD16ri:
  case Z80::LD16rm:
    return MI.getOperand(0).getReg().isVirtual() &&
           !MI.getOperand(0).getSubReg();
  default:
    return false;
  }
}

static bool isArithmetic(const MachineInstr &MI) {
  return !MI.isCopy() && !MI.isMoveImmediate() && !MI.mayLoadOrStore() &&
         !MI.isBundled() && !MI.hasUnmodeledSideEffects() &&
         !MI.isMetaInstruction();
}

static bool hasDelayableInput(MachineBasicBlock::iterator Begin,
                              MachineBasicBlock::iterator End) {
  return llvm::any_of(make_range(Begin, std::prev(End, 2)), canDelay);
}

class Z80Strategy final : public MachineSchedStrategy {
  ScheduleDAGMILive *DAG = nullptr;
  MutableArrayRef<SUnit> Remaining;
  SmallVector<SUnit *, 8> Ready, Arithmetic;
  SmallVector<int, 32> Limits;
  bool Track = false;
  bool TrackTotal = false;

  int pressureCost(const SUnit *SU, ArrayRef<unsigned> Pressure,
                   bool FixedCopy) const {
    int Increase = 0;
    bool RelievesPressure = false;
    int Total = Pressure[Z80::R8];
    for (const auto &Change : DAG->getPressureDiff(SU)) {
      if (!Change.isValid())
        break;
      unsigned Set = Change.getPSet();
      int Delta = Change.getUnitInc();
      if (!TrackTotal && Limits[Set] >= Limits[Z80::R8])
        continue;
      int Live = Pressure[Set];
      if (Set == Z80::R8)
        Total += Delta;
      if (Delta < 0 && Live > Limits[Set])
        RelievesPressure = true;
      if (Delta <= Increase)
        continue;

      // A value can contribute to several overlapping sets. Charge the
      // largest new excess above the peaks already forced by live-ins
      // and the scheduled suffix.
      int Limit =
          std::max({Limits[Set],
                    int(DAG->getTopRPTracker().getRegSetPressureAtPos()[Set]),
                    int(DAG->getBotPressure().MaxSetPressure[Set])});
      Increase = std::max(Increase, Live + Delta - Limit);
    }
    if (TrackTotal && !FixedCopy)
      Increase = std::max(Increase, Total - Limits[Z80::R8]);
    if (!Increase && FixedCopy && RelievesPressure)
      return -1;
    return Increase;
  }

public:
  explicit Z80Strategy(const MachineSchedContext &C) {
    // TableGen combines similar pressure sets across the Z80 and eZ80.
    // Count the allocatable units in disjoint classes so reserved pairs
    // and the upper bytes of 24-bit registers provide no extra capacity.
    const auto &TRI = *C.MF->getSubtarget().getRegisterInfo();
    Limits.resize(TRI.getNumRegPressureSets());
    for (const auto *RC : {&Z80::B16RegClass, &Z80::A8RegClass,
                           &Z80::F8RegClass, &Z80::Z8RegClass})
      for (MCRegister Reg : C.RegClassInfo->getOrder(RC))
        for (MCRegUnit Unit : TRI.regunits(Reg))
          for (const int *Set = TRI.getRegUnitPressureSets(Unit); *Set >= 0;
               ++Set)
            Limits[*Set] += TRI.getRegUnitWeight(Unit);

    // The merged R8 set also contains alternate registers that cannot
    // satisfy ordinary byte operations.
    Limits[Z80::R8] =
        C.RegClassInfo->getNumAllocatableRegs(&Z80::R16RegClass) * 2 +
        C.RegClassInfo->getNumAllocatableRegs(&Z80::A8RegClass);
  }

  void initPolicy(MachineBasicBlock::iterator Begin,
                  MachineBasicBlock::iterator End,
                  unsigned NumRegionInstrs) override {
    // A short region can exhaust BC and DE even when the primary bank
    // has space. Check narrow classes in regions we already schedule to
    // delay inputs, without building additional scheduling graphs.
    TrackTotal = NumRegionInstrs > unsigned(Limits[Z80::R8]);
    Track = NumRegionInstrs >= 3 &&
            (TrackTotal || hasDelayableInput(Begin, End)) &&
            llvm::any_of(make_range(Begin, End), isArithmetic);
  }
  bool shouldTrackPressure() const override { return Track; }
  bool shouldTrackLaneMasks() const override { return Track; }

  void initialize(ScheduleDAGMI *Graph) override {
    DAG = static_cast<ScheduleDAGMILive *>(Graph);
    Remaining = DAG->SUnits;
    Ready.clear();
    Arithmetic.clear();
  }
  void releaseTopNode(SUnit *) override {}

  void releaseBottomNode(SUnit *SU) override {
    // A producer without a local consumer could move away from the
    // operations sharing its register bank without shortening a live range.
    if (llvm::none_of(SU->Succs, [](const SDep &D) {
          return D.getKind() == SDep::Data && !D.getSUnit()->isBoundaryNode();
        }))
      return;
    if (canDelay(*SU->getInstr()))
      Ready.push_back(SU);
    else if (Track && isArithmetic(*SU->getInstr()))
      Arithmetic.push_back(SU);
  }
  void schedNode(SUnit *, bool) override {}

  SUnit *pickNode(bool &IsTopNode) override {
    IsTopNode = false;
    if (!Ready.empty())
      return Ready.pop_back_val();
    while (!Remaining.empty() && Remaining.back().isScheduled)
      Remaining = Remaining.drop_back();
    if (Remaining.empty())
      return nullptr;
    // All dependencies point forward in the original instruction order.
    SUnit *Best = &Remaining.back();
    assert(Best->isBottomReady());
    if (Arithmetic.empty())
      return Best;

    // Scheduling bottom-up replaces a live result with the inputs needed
    // to compute it. Retain the original order on ties to keep independent
    // accumulator and flag sequences together.
    const auto &Pressure = DAG->getBotRPTracker().getRegSetPressureAtPos();

    // Moving a copy into a fixed register earlier can free its source
    // for arithmetic. Reward a reduction in existing pressure here even
    // if the region still exceeds the capacity of the primary bank.
    const MachineInstr &MI = *Best->getInstr();
    bool FixedCopy = MI.isFullCopy() &&
                     MI.getOperand(0).getReg().isPhysical() &&
                     MI.getOperand(1).getReg().isVirtual();
    int Score = pressureCost(Best, Pressure, FixedCopy);
    while (!Arithmetic.empty() && Arithmetic.back()->isScheduled)
      Arithmetic.pop_back();
    // Bound the ready list search by the size of the register file.
    int MinCost = FixedCopy ? -1 : 0;
    unsigned Budget = Limits[Z80::R8];
    for (SUnit *SU : llvm::reverse(Arithmetic)) {
      if (Score == MinCost || !Budget--)
        break;
      if (SU->isScheduled || SU == Best)
        continue;
      int Cost = pressureCost(SU, Pressure, FixedCopy);
      if (Cost < Score) {
        Best = SU;
        Score = Cost;
      }
    }
    return Best;
  }
};

class Z80DAG final : public ScheduleDAGMILive {
  MachineInstr *movableArithmetic(MachineInstr &MI, SlotIndex After,
                                  const SmallDenseSet<Register, 16> &Seen) {
    if (!isArithmetic(MI) || MI.isConvergent() || MI.mayRaiseFPException() ||
        MI.getNumExplicitDefs() != 1 || !MI.getOperand(0).isReg() ||
        MI.getOperand(0).getSubReg() || MI.getOperand(0).isDead())
      return nullptr;
    Register R = MI.getOperand(0).getReg();
    if (!R.isVirtual() || Seen.contains(R) || !LIS->hasInterval(R) ||
        LIS->getInterval(R).hasSubRanges() ||
        !LIS->getInterval(R).liveAt(After))
      return nullptr;

    // A tied operation must travel with its private input copy.
    auto *First = &MI;
    if (MI.readsRegister(R, TRI)) {
      First = MI.getPrevNode();
      if (!First || First->isBundled() || !First->isFullCopy() ||
          First->getNumOperands() != 2 || First->getOperand(0).getReg() != R)
        return nullptr;
    }
    bool HasInput = false;
    for (auto &Op :
         make_range(First->getIterator(), std::next(MI.getIterator()))) {
      for (const auto &MO : Op.operands()) {
        if (!MO.isReg()) {
          if (!MO.isImm())
            return nullptr;
          continue;
        }
        Register Reg = MO.getReg();
        if (Reg == R && (MO.isDef() || (&Op == &MI && First != &MI)))
          continue;
        if (MO.isDef() && Reg == Z80::F && MO.isDead())
          continue;
        if (!Reg.isVirtual() || MO.isDef() || MO.isUndef() || Reg == R ||
            !LIS->hasInterval(Reg))
          return nullptr;
        auto &LI = LIS->getInterval(Reg);
        if (LI.hasSubRanges() || !LI.liveAt(After) ||
            LI.getVNInfoAt(LIS->getInstructionIndex(Op)) !=
                LI.getVNInfoAt(After))
          return nullptr;
        HasInput = true;
      }
    }
    return HasInput && !Z80::followsEI(*First) ? First : nullptr;
  }

public:
  explicit Z80DAG(MachineSchedContext *C)
      : ScheduleDAGMILive(C, std::make_unique<Z80Strategy>(*C)) {}

  // LLVM schedules the regions on either side of a call separately. Sink
  // arithmetic before the regions are formed when all its inputs already
  // survive the call. This removes one live result without adding a save.
  void startBlock(MachineBasicBlock *BB) override {
    ScheduleDAGMILive::startBlock(BB);
    if (!LIS || BB->hasEHPadSuccessor())
      return;
    for (SlotIndex At : reverse(LIS->getRegMaskSlotsInBlock(BB->getNumber()))) {
      auto *Call = LIS->getInstructionFromIndex(At);
      if (!Call || Call->getOpcode() != Z80::CALL16 || Call->isBundled())
        continue;
      auto Insert = std::next(MachineBasicBlock::iterator(Call));
      SmallDenseSet<Register, 16> Seen;
      SmallVector<MachineInstr *, 4> Moves;
      auto Remember = [&](MachineInstr &MI) {
        for (const auto &MO : MI.operands())
          if (MO.isReg() && MO.getReg().isVirtual())
            Seen.insert(MO.getReg());
      };
      Remember(*Call);
      for (auto I = Call->getReverseIterator(); ++I != BB->rend();) {
        auto &MI = *I;
        if (MI.isCall() || MI.isTerminator() || MI.isInlineAsm() ||
            MI.isBundled() || MI.isPosition() || MI.getOpcode() == Z80::DI ||
            MI.getOpcode() == Z80::EI)
          break;
        if (auto *First = movableArithmetic(MI, At.getBoundaryIndex(), Seen)) {
          if (MI.modifiesRegister(Z80::F, TRI) &&
              BB->computeRegisterLiveness(TRI, Z80::F, Insert) !=
                  MachineBasicBlock::LQR_Dead)
            break;
          Moves.push_back(&MI);
          if (First != &MI) {
            Moves.push_back(First);
            Remember(*First);
            ++I;
          }
        }
        Remember(MI);
      }
      for (auto *MI : Moves) {
        BB->splice(Insert, BB, MI->getIterator());
        LIS->handleMove(*MI, true);
        Insert = MI;
      }
    }
  }

  void schedule() override {
    if (NumRegionInstrs < 3)
      return;
    // Moving the first instruction after EI can change the point at which
    // the processor accepts an interrupt.
    if (Z80::followsEI(*begin()))
      return;
    if (isTrackingPressure() || hasDelayableInput(begin(), end()))
      ScheduleDAGMILive::schedule();
  }
};

} // end anonymous namespace

ScheduleDAGInstrs *
Z80TargetMachine::createMachineScheduler(MachineSchedContext *C) const {
  if (!C->MF->getSubtarget<Z80Subtarget>().enableMachineScheduler())
    return nullptr;
  return new Z80DAG(C);
}
