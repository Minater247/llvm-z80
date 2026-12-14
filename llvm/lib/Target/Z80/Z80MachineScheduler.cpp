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

// An in-order Z80 cannot overlap instructions to hide latency. Shorten live
// ranges by delaying materializations until their first use. Preserve the
// original order elsewhere to avoid extending the lifetimes of other inputs.
class Z80Strategy final : public MachineSchedStrategy {
  MutableArrayRef<SUnit> Remaining;
  SmallVector<SUnit *, 8> Ready;

public:
  bool shouldTrackPressure() const override { return false; }
  void initialize(ScheduleDAGMI *DAG) override {
    Remaining = DAG->SUnits;
    Ready.clear();
  }
  void releaseTopNode(SUnit *) override {}

  void releaseBottomNode(SUnit *SU) override {
    // The scheduler releases a node after scheduling its last successor
    // bottom-up. A value used only outside the region can stay in place.
    if (canDelay(*SU->getInstr()) && llvm::any_of(SU->Succs, [](const SDep &D) {
          return D.getKind() == SDep::Data && !D.getSUnit()->isBoundaryNode();
        }))
      Ready.push_back(SU);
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
    assert(Remaining.back().isBottomReady());
    return &Remaining.back();
  }
};

class Z80DAG final : public ScheduleDAGMILive {
public:
  explicit Z80DAG(MachineSchedContext *C)
      : ScheduleDAGMILive(C, std::make_unique<Z80Strategy>()) {}
  void schedule() override {
    if (NumRegionInstrs < 3)
      return;
    // Moving the first instruction after EI can change the point at which
    // the processor accepts an interrupt.
    if (begin() != begin()->getParent()->begin() &&
        std::prev(begin())->getOpcode() == Z80::EI)
      return;
    if (llvm::any_of(make_range(begin(), std::prev(end(), 2)), canDelay))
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
