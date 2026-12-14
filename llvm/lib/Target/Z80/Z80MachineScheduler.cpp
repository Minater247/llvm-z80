//===- Z80MachineScheduler.cpp - Z80 instruction scheduling ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80TargetMachine.h"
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

class Z80Strategy final : public MachineSchedStrategy {
  ScheduleDAGMILive *DAG = nullptr;
  MutableArrayRef<SUnit> Remaining;
  SmallVector<SUnit *, 8> Ready, Arithmetic;
  int Limit;
  bool Track = false;

  int excess(const SUnit *SU, int Pressure) const {
    for (const auto &Change : DAG->getPressureDiff(SU)) {
      if (!Change.isValid())
        break;
      if (Change.getPSet() == Z80::R8) {
        Pressure += Change.getUnitInc();
        break;
      }
    }
    return std::max(0, Pressure - Limit);
  }

public:
  // R8 includes the overlapping byte and word classes. Count each
  // allocatable pair once and add the accumulator. The generated pressure
  // limit also includes units outside the primary 16-bit register file.
  explicit Z80Strategy(const RegisterClassInfo &RCI)
      : Limit(RCI.getNumAllocatableRegs(&Z80::R16RegClass) * 2 +
              RCI.getNumAllocatableRegs(&Z80::A8RegClass)) {}

  void initPolicy(MachineBasicBlock::iterator Begin,
                  MachineBasicBlock::iterator End,
                  unsigned NumRegionInstrs) override {
    // In short regions the bookkeeping for all overlapping register
    // classes costs more than the limited freedom to reorder arithmetic.
    Track = NumRegionInstrs > unsigned(Limit) &&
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
    int Pressure = DAG->getBotRPTracker().getRegSetPressureAtPos()[Z80::R8];
    int Score = excess(Best, Pressure);
    while (!Arithmetic.empty() && Arithmetic.back()->isScheduled)
      Arithmetic.pop_back();
    // Bound the ready list search by the size of the register file.
    unsigned Budget = Limit;
    for (SUnit *SU : llvm::reverse(Arithmetic)) {
      if (!Score || !Budget--)
        break;
      if (SU->isScheduled || SU == Best)
        continue;
      int Cost = excess(SU, Pressure);
      if (Cost < Score) {
        Best = SU;
        Score = Cost;
      }
    }
    return Best;
  }
};

class Z80DAG final : public ScheduleDAGMILive {
public:
  explicit Z80DAG(MachineSchedContext *C)
      : ScheduleDAGMILive(C, std::make_unique<Z80Strategy>(*C->RegClassInfo)) {}
  void schedule() override {
    if (NumRegionInstrs < 3)
      return;
    // Moving the first instruction after EI can change the point at which
    // the processor accepts an interrupt.
    if (begin() != begin()->getParent()->begin() &&
        std::prev(begin())->getOpcode() == Z80::EI)
      return;
    if (isTrackingPressure() ||
        llvm::any_of(make_range(begin(), std::prev(end(), 2)), canDelay))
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
