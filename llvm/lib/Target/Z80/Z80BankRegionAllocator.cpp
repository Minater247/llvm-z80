//===- Z80BankRegionAllocator.cpp - Allocate switched regions --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Allocate arithmetic regions to alternate registers. Region operands use the
/// active bank or unbanked registers, and live results return to their assigned
/// registers on exit. Run after scheduling and pseudo expansion but before
/// branch relaxation to preserve ordering across EXX.
///
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/InitializePasses.h"
#include "llvm/MC/MCDwarf.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;
#define DEBUG_TYPE "z80-bank-regions"
STATISTIC(NumBankRegions, "Arithmetic regions allocated to the alternate bank");
STATISTIC(NumBankJoins, "Adjacent alternate-bank arithmetic regions joined");

namespace {
MCRegister mainReg(MCRegister Alt) {
  switch (Alt.id()) {
  case Z80::B_ALT:
    return Z80::B;
  case Z80::C_ALT:
    return Z80::C;
  case Z80::D_ALT:
    return Z80::D;
  case Z80::E_ALT:
    return Z80::E;
  case Z80::H_ALT:
    return Z80::H;
  case Z80::L_ALT:
    return Z80::L;
  case Z80::BC_ALT:
    return Z80::BC;
  case Z80::DE_ALT:
    return Z80::DE;
  case Z80::HL_ALT:
    return Z80::HL;
  case Z80::UBC_ALT:
    return Z80::UBC;
  case Z80::UDE_ALT:
    return Z80::UDE;
  case Z80::UHL_ALT:
    return Z80::UHL;
  default:
    return MCRegister();
  }
}

bool switched(MCRegister R, const TargetRegisterInfo &TRI) {
  return TRI.regsOverlap(R, Z80::UBC) || TRI.regsOverlap(R, Z80::UDE) ||
         TRI.regsOverlap(R, Z80::UHL);
}

// An absolute load and rotate take 17 T-states. BIT costs 22 with address
// setup, or 20 between two bank exchanges. Only carry describes the test.
static bool lowerAbsolutePoll(MachineBasicBlock &MBB, const Z80InstrInfo &TII,
                              const TargetRegisterInfo &TRI) {
  if (MBB.succ_size() != 2 || !MBB.isSuccessor(&MBB))
    return false;
  auto Test = MBB.getFirstNonDebugInstr();
  if (Test == MBB.end() || Test->isBundled() ||
      !MBB.getParent()->getRegInfo().isPhysRegModified(Z80::A))
    return false;
  MachineInstr *Setup = nullptr;
  if (Test->getOpcode() == Z80::LD16ri &&
      Test->getOperand(0).getReg() == Z80::HL && Test->getOperand(1).isImm()) {
    Setup = &*Test++;
    if (Test == MBB.end() || Test->isBundled() ||
        Test->getOpcode() != Z80::BIT8pb ||
        Test->getOperand(0).getReg() != Z80::HL)
      return false;
  } else {
    if (Test->getOpcode() != Z80::BANK_BIT8pb ||
        Test->getOperand(0).getReg() != Z80::HL_ALT)
      return false;
    // A dedicated predecessor lets the loop move its bank activation off
    // the backedge. A branch into the loop must pay for both exchanges.
    if (MBB.pred_size() == 2 && llvm::any_of(MBB.predecessors(), [&](auto *P) {
          return P != &MBB && P->succ_size() == 1;
        }))
      return false;
  }
  int64_t Bit = Test->getOperand(1).getImm();
  auto Br = std::next(Test);
  if ((Bit != 0 && Bit != 7) || Br == MBB.end() ||
      Br->getOpcode() != Z80::JQCC || Br->isBundled())
    return false;
  int64_t CC = Br->getOperand(1).getImm();
  if (CC != Z80::COND_NZ && CC != Z80::COND_Z)
    return false;
  if (!llvm::all_of(make_range(std::next(Br), MBB.end()), [](const auto &MI) {
        return MI.isDebugInstr() || MI.getOpcode() == Z80::JQ;
      }))
    return false;
  LiveRegUnits Out(TRI);
  Out.addLiveOuts(MBB);
  if (!Out.available(Z80::A) || !Out.available(Z80::F) ||
      (Setup && !Out.available(Z80::HL)))
    return false;
  if (!Test->hasOneMemOperand())
    return false;
  const MachineMemOperand &MMO = **Test->memoperands_begin();
  auto *Ptr = dyn_cast_if_present<ConstantExpr>(MMO.getValue());
  if (!Ptr || Ptr->getOpcode() != Instruction::IntToPtr ||
      MMO.getAddrSpace() != 0 || MMO.getSize() != 1 || MMO.getOffset() != 0)
    return false;
  auto *Address = dyn_cast<ConstantInt>(Ptr->getOperand(0));
  if (!Address || !Address->getType()->isIntegerTy(16))
    return false;
  if (Setup) {
    if (uint16_t(Setup->getOperand(1).getImm()) != Address->getZExtValue())
      return false;
    Setup->eraseFromParent();
  }
  BuildMI(MBB, Test, Test->getDebugLoc(), TII.get(Z80::LD8am))
      .addImm(Address->getZExtValue())
      .cloneMemRefs(*Test);
  BuildMI(MBB, Test, Test->getDebugLoc(), TII.get(Bit ? Z80::RLCA : Z80::RRCA));
  Br->getOperand(1).setImm(CC == Z80::COND_Z ? Z80::COND_NC : Z80::COND_C);
  Test->eraseFromParent();
  return true;
}

// A shared exit may lead back into the alternate bank through operations
// that use only unbanked registers. Keep the loop in that bank and move
// the next activation onto the other incoming paths.
static bool joinBankedLoop(MachineBasicBlock &Before, MachineBasicBlock &Loop,
                           MachineBasicBlock &After, MachineInstr &Exit,
                           SmallPtrSetImpl<MachineInstr *> &Entries,
                           SmallPtrSetImpl<MachineInstr *> &Exits,
                           const TargetRegisterInfo &TRI) {
  auto Branch = Before.getFirstTerminator();
  if (Branch == Before.begin() || !Exits.contains(&*std::prev(Branch)) ||
      (Branch != Before.end() &&
       (Branch->getOpcode() != Z80::JQ || Branch->isBundled() ||
        std::next(Branch) != Before.end())))
    return false;
  SmallVector<MachineBasicBlock *, 4> Incoming;
  SmallPtrSet<MachineBasicBlock *, 4> Seen;
  auto *Prev = &Loop;
  auto *BB = &After;
  while (Seen.insert(BB).second) {
    if (BB == &Before || BB == &Loop || BB->isEntryBlock() || BB->isEHPad() ||
        BB->hasAddressTaken() || BB->isInlineAsmBrIndirectTarget())
      return false;
    for (auto *Pred : BB->predecessors()) {
      if (Pred == Prev)
        continue;
      // The two adjacent regions and the loop together lose four EXXs.
      if (Incoming.size() == 4 || Pred->succ_size() != 1 ||
          Seen.contains(Pred) ||
          llvm::any_of(Pred->terminators(), [](auto &MI) {
            return MI.getOpcode() != Z80::JQ || MI.isBundled();
          }))
        return false;
      Incoming.push_back(Pred);
    }
    for (auto &MI : *BB) {
      if (Entries.contains(&MI)) {
        if (llvm::any_of(Incoming, [&](auto *P) { return Seen.contains(P); }))
          return false;
        auto &MF = *Loop.getParent();
        for (auto *Pred : Incoming) {
          auto *Enter = MF.CloneMachineInstr(&MI);
          Pred->insert(Pred->getFirstTerminator(), Enter);
          Entries.insert(Enter);
        }
        Entries.erase(&MI);
        MI.eraseFromParent();
        Exits.erase(&Exit);
        Exit.eraseFromParent();
        Before.splice(Branch, &Loop, Loop.begin());
        return true;
      }
      if (MI.getOpcode() == Z80::JQ && !MI.isBundled() && &MI == &BB->back())
        continue;
      if (MI.isPseudo() || MI.isTerminator() || MI.isCall() ||
          MI.isInlineAsm() || MI.isBundled() || MI.hasUnmodeledSideEffects() ||
          llvm::any_of(MI.operands(), [&](const MachineOperand &MO) {
            return MO.isRegMask() ||
                   (MO.isReg() && MO.getReg() &&
                    (switched(MO.getReg(), TRI) || mainReg(MO.getReg())));
          }))
        return false;
    }
    if (BB->succ_size() != 1)
      return false;
    Prev = BB;
    BB = *BB->succ_begin();
  }
  return false;
}

// Moving an exchange can change which bank is live around a cycle. Start
// with empty sets so obsolete live-ins cannot sustain each other on a
// backedge. Only predecessors depend on a block's live-ins.
static void recomputeBankLiveIns(MachineFunction &MF) {
  SmallSetVector<MachineBasicBlock *, 16> Worklist;
  for (auto &MBB : MF) {
    MBB.clearLiveIns();
    Worklist.insert(&MBB);
  }
  while (!Worklist.empty()) {
    auto *MBB = Worklist.pop_back_val();
    if (recomputeLiveIns(*MBB))
      Worklist.insert_range(MBB->predecessors());
  }
}

// When a copy consumes the last use of A, the following exchange can
// transfer ownership to A' without preserving a second copy in a scratch
// register. Both flags must be dead because EX AF,AF' exchanges them too.
static bool sinkAccumulatorSave(MachineBasicBlock &MBB, const Z80InstrInfo &TII,
                                const TargetRegisterInfo &TRI) {
  if (llvm::none_of(MBB, [](auto &MI) {
        return MI.getOpcode() == Z80::ALT_SAVE8 &&
               MI.getOperand(0).getReg() == Z80::A_ALT &&
               MI.getOperand(1).getReg() == Z80::A;
      }))
    return false;
  bool Changed = false;
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(MBB);
  for (auto I = MBB.end(); I != MBB.begin();) {
    auto &Copy = *--I;
    if (I != MBB.begin() &&
        (Copy.getOpcode() == Z80::LD8gg || Copy.getOpcode() == Z80::LD8xx ||
         Copy.getOpcode() == Z80::LD8yy) &&
        Copy.getNumOperands() == 2 && !Copy.isBundled() &&
        Copy.getOperand(1).getReg() == Z80::A &&
        !Copy.getOperand(1).isUndef() && Live.available(Z80::AF) &&
        Live.available(Z80::F_ALT)) {
      auto Save = std::prev(I);
      if (Save->getOpcode() == Z80::ALT_SAVE8 && !Save->isBundled() &&
          Save->getOperand(0).getReg() == Z80::A_ALT &&
          Save->getOperand(1).getReg() == Z80::A &&
          !Save->getOperand(1).isUndef()) {
        auto Swap = BuildMI(MBB, std::next(I), Save->getDebugLoc(),
                            TII.get(Z80::ALT_SWAP_SAVE8), Z80::A_ALT)
                        .addReg(Z80::A);
        Copy.getOperand(1).setIsKill(false);
        Save->eraseFromParent();
        Live.stepBackward(*Swap);
        Changed = true;
      }
    }
    Live.stepBackward(Copy);
  }
  return Changed;
}

// A comparison leaves A intact. If only the fallthrough path needs the
// alternate byte, exchange it back on that edge after consuming the flags.
// The taken path can discard the byte without a scratch register.
static bool testAlternateAccumulator(MachineBasicBlock &MBB,
                                     const Z80InstrInfo &TII,
                                     const TargetRegisterInfo &TRI) {
  if (MBB.succ_size() != 2 || MBB.empty() || MBB.isEndSection())
    return false;
  auto &Br = MBB.back();
  if (Br.getOpcode() != Z80::JQCC || Br.getNumOperands() != 3 ||
      Br.isBundled() || !Br.getOperand(0).isMBB() ||
      Br.getIterator() != MBB.getFirstTerminator() || &Br == &MBB.front())
    return false;
  auto Test = std::prev(Br.getIterator());
  if (Test->getOpcode() != Z80::CP8ai || Test->isBundled() ||
      Test->getNumOperands() != 3 || Test == MBB.begin())
    return false;
  auto Load = std::prev(Test);
  if (Load->getOpcode() != Z80::ALT_LOAD8 || Load->isBundled() ||
      Load->getOperand(0).getReg() != Z80::A ||
      Load->getOperand(1).getReg() != Z80::A_ALT ||
      Load->getOperand(1).isUndef())
    return false;
  auto *Taken = Br.getOperand(0).getMBB();
  auto *Next = MBB.getNextNode();
  if (!Next || Next == Taken || !MBB.isSuccessor(Taken) ||
      !MBB.isSuccessor(Next) || !MBB.sameSection(Next) || Next->isEHPad())
    return false;
  LiveRegUnits Out(TRI);
  Out.addLiveIns(*Taken);
  if (!Out.available(Z80::AF_ALT))
    return false;
  Out.addLiveIns(*Next);
  if (!Out.available(Z80::AF) || !Out.available(Z80::F_ALT) ||
      Out.available(Z80::A_ALT))
    return false;

  auto *MF = MBB.getParent();
  auto *Restore = MF->CreateMachineBasicBlock();
  Restore->setSectionID(MBB.getSectionID());
  MF->insert(Next->getIterator(), Restore);
  MBB.replaceSuccessor(Next, Restore);
  Restore->addSuccessor(Next);
  BuildMI(MBB, Load, Load->getDebugLoc(), TII.get(Z80::ALT_SWAP_LOAD8), Z80::A)
      .addReg(Z80::A_ALT);
  BuildMI(*Restore, Restore->end(), Load->getDebugLoc(),
          TII.get(Z80::ALT_SWAP_SAVE8), Z80::A_ALT)
      .addReg(Z80::A);
  Load->eraseFromParent();
  recomputeLiveIns(*Restore);
  return true;
}

static bool updateAlternateAccumulator(MachineInstr &Load, MachineInstr &Step,
                                       MachineInstr &Save,
                                       const Z80InstrInfo &TII,
                                       const LiveRegUnits &Out) {
  Register Tmp = Load.getOperand(0).getReg();
  if (Load.getOperand(1).getReg() != Z80::A_ALT ||
      Load.getOperand(1).isUndef() || Tmp == Z80::A ||
      (Step.getOpcode() != Z80::INC8r && Step.getOpcode() != Z80::DEC8r) ||
      Step.getOperand(0).getReg() != Tmp ||
      Step.getOperand(1).getReg() != Tmp ||
      Save.getOperand(0).getReg() != Z80::A_ALT ||
      Save.getOperand(1).getReg() != Tmp || Load.isBundled() ||
      Step.isBundled() || Save.isBundled() || Load.getNumOperands() != 2 ||
      Step.getNumOperands() != 3 || Save.getNumOperands() != 2)
    return false;

  // The exchange restores the primary accumulator and its original flags.
  // The update leaves its flags in F' and bypasses the temporary entirely.
  if (!Out.available(Tmp) || !Out.available(Z80::F) ||
      !Out.available(Z80::F_ALT))
    return false;
  auto Exchange = [&](MachineInstr &At, Register Input, Register Preserved) {
    auto Swap =
        BuildMI(*At.getParent(), At, At.getDebugLoc(), TII.get(Z80::EXAF));
    for (auto &MO : Swap->uses())
      MO.setIsUndef(true);
    Swap.addReg(Input, RegState::Implicit);
    if (!Out.available(Z80::A))
      Swap.addReg(Preserved, RegState::Implicit);
  };
  Exchange(Load, Z80::A_ALT, Z80::A);
  Step.getOperand(0).setReg(Z80::A);
  Step.getOperand(0).setIsDead(false);
  Step.getOperand(1).setReg(Z80::A);
  Exchange(Save, Z80::A, Z80::A_ALT);
  Load.eraseFromParent();
  Save.eraseFromParent();
  return true;
}

/// Group alternate-bank accesses and arithmetic into shared activations
/// while preserving the assigned registers at region boundaries.
class Z80BankRegionAllocator final : public MachineFunctionPass {
public:
  static char ID;
  Z80BankRegionAllocator() : MachineFunctionPass(ID) {
    initializeZ80BankRegionAllocatorPass(*PassRegistry::getPassRegistry());
  }
  StringRef getPassName() const override { return "Z80 Bank Region Allocator"; }
  MachineFunctionProperties getRequiredProperties() const override {
    return MachineFunctionProperties().setNoVRegs();
  }
  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // namespace

bool Z80BankRegionAllocator::runOnMachineFunction(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!MF.getProperties().hasTracksLiveness() ||
      MF.getFunction().hasFnAttribute(Attribute::Naked) ||
      MF.getFunction().getCallingConv() == CallingConv::PreserveAll)
    return false;
  const auto &TII = *ST.getInstrInfo();
  const auto &TRI = *ST.getRegisterInfo();
  bool Wide = ST.is24Bit(),
       Bytes = ST.hasEZ80Ops() || MF.getFunction().hasOptSize();
  unsigned Load = Wide ? Z80::ALT_LOAD24 : Z80::ALT_LOAD16;
  unsigned Save = Wide ? Z80::ALT_SAVE24 : Z80::ALT_SAVE16;
  bool Changed = false;
  if (!Wide && !ST.hasEZ80Ops() &&
      !MF.getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion())
    for (auto &MBB : MF)
      Changed |= lowerAbsolutePoll(MBB, TII, TRI);
  if (!ST.useAlternateRegs())
    return Changed;
  bool Split = false;
  if (MF.getRegInfo().isPhysRegUsed(Z80::A_ALT, true))
    for (auto &MBB : MF) {
      Changed |= sinkAccumulatorSave(MBB, TII, TRI);
      Split |= testAlternateAccumulator(MBB, TII, TRI);
    }
  if (Split) {
    MF.RenumberBlocks();
    Changed = true;
  }
  // If AF' has no storage users, it can hold A while the other bank executes
  // a region that neither reads nor writes flags. Calls are region boundaries.
  bool FreeAF = !MF.getRegInfo().isPhysRegUsed(Z80::AF_ALT, true);
  // Interrupt frames save incoming AF' before any word-load region can use
  // it as scratch. Those saves do not occupy AF' within the handler body.
  if (!FreeAF && MF.getFunction().hasFnAttribute("interrupt")) {
    FreeAF = true;
    for (const auto &MBB : MF)
      for (const auto &MI : MBB) {
        if (MI.getFlag(MachineInstr::FrameSetup) ||
            MI.getFlag(MachineInstr::FrameDestroy))
          continue;
        for (const auto &MO : MI.operands())
          if (MO.isReg() && MO.getReg() &&
              TRI.regsOverlap(MO.getReg(), Z80::AF_ALT))
            FreeAF = false;
      }
  }
  SmallPtrSet<MachineInstr *, 8> Entries, Exits;
  // Adjacent operations allocated to the alternate bank can share one
  // activation. Their operands already express residency, so grouping them
  // only removes redundant exchanges.
  auto BankOpcode = [&](const MachineInstr &MI) -> unsigned {
    unsigned Opc = MI.getOpcode(), Op = Opc == Z80::BANK_LD8ap ? 1 : 0;
    unsigned MainOpc = 0;
    switch (Opc) {
    case Z80::BANK_LD8A_POST16:
      MainOpc = Z80::LD8A_POST16;
      Op = 1;
      break;
    case Z80::BANK_BIT8pb:
      MainOpc = Z80::BIT8pb;
      break;
    case Z80::BANK_LD8pi:
      MainOpc = Z80::LD8pi;
      break;
    case Z80::ALT_SAVE8:
    case Z80::ALT_LOAD8:
      Op = Opc == Z80::ALT_LOAD8 ? 1 : 0;
      if (MI.getOperand(1 - Op).getReg() != Z80::A)
        return 0;
      MainOpc = Z80::LD8gg;
      break;
    case Z80::BANK_ADD16:
      if (!mainReg(MI.getOperand(2).getReg()))
        return 0;
      MainOpc = Z80::ADD16rr;
      break;
    case Z80::BANK_SETH16:
      MainOpc = Z80::SETH16;
      break;
    case Z80::BANK_LD16ri:
      MainOpc = Z80::LD16ri;
      break;
    case Z80::BANK_LD16rm:
      MainOpc = mainReg(MI.getOperand(0).getReg()) == Z80::HL
                    ? Z80::LD16am : Z80::LD16gm;
      break;
    case Z80::BANK_LD16mr:
      Op = 1;
      MainOpc = mainReg(MI.getOperand(1).getReg()) == Z80::HL
                    ? Z80::LD16ma : Z80::LD16mg;
      break;
    case Z80::BANK_INCL16:
      MainOpc = Z80::INC8r;
      break;
    case Z80::BANK_DECL16:
      MainOpc = Z80::DEC8r;
      break;
    case Z80::BANK_INC16:
      MainOpc = Z80::INC16r;
      break;
    case Z80::BANK_DEC16:
      MainOpc = Z80::DEC16r;
      break;
    case Z80::BANK_LD8ap:
      MainOpc = Z80::LD8ap;
      break;
    case Z80::BANK_LD8pa:
      MainOpc = Z80::LD8pa;
      break;
    }
    return MainOpc && mainReg(MI.getOperand(Op).getReg()) ? MainOpc : 0;
  };

  // Import an accumulator value before activating its consumers' bank. The
  // move commutes with bank operations that preserve A and its source,
  // avoiding an additional bank switch.
  for (auto &MBB : MF)
    for (auto It = MBB.begin(); It != MBB.end();) {
      auto &MI = *It++;
      unsigned Opc = MI.getOpcode();
      if ((Opc != Z80::LD8gg && Opc != Z80::LD8xx && Opc != Z80::LD8yy &&
           Opc != Z80::LD8ri) ||
          MI.isBundled() || MI.getOperand(0).getReg() != Z80::A ||
          It == MBB.end() || !BankOpcode(*It))
        continue;
      if (Opc == Z80::LD8ri && MI.getNumOperands() == 2 &&
          MI.getOperand(1).isImm() && It->getOpcode() == Z80::BANK_LD8pa &&
          It->getOperand(0).getReg() == Z80::HL_ALT && !It->isBundled() &&
          MBB.computeRegisterLiveness(&TRI, Z80::A, std::next(It)) ==
              MachineBasicBlock::LQR_Dead) {
        It->setDesc(TII.get(Z80::BANK_LD8pi));
        It->getOperand(1).ChangeToImmediate(MI.getOperand(1).getImm());
        MI.eraseFromParent();
        Changed = true;
        continue;
      }
      Register Source =
          MI.getOperand(1).isReg() ? MI.getOperand(1).getReg() : Register();
      auto First = MI.getIterator();
      unsigned Budget = 16;
      while (First != MBB.begin() && Budget--) {
        auto Before = std::prev(First);
        if (!BankOpcode(*Before) || Before->isBundled() ||
            Before->readsRegister(Z80::A, &TRI) ||
            Before->modifiesRegister(Z80::A, &TRI) ||
            (Source && Before->modifiesRegister(Source, &TRI)))
          break;
        First = Before;
      }
      if (First != MI.getIterator()) {
        MBB.splice(First, &MBB, MI.getIterator());
        Changed = true;
      }
    }

  // A leaf whose body uses only resident pairs and unbanked operands can
  // keep one activation through branches and loop backedges. Verify the
  // physical assignment before applying the allocation-time cost estimate.
  if (!Wide && MF.getInfo<Z80MachineFunctionInfo>()->hasSingleBankRegion()) {
    bool Legal = true, HasBank = false;
    for (const auto &MBB : MF)
      for (const auto &MI : MBB) {
        if (BankOpcode(MI)) {
          HasBank = true;
          continue;
        }
        bool Boundary =
            MI.getOpcode() == Z80::DI || MI.getOpcode() == Z80::EI ||
            (MI.isInlineAsm() && !MI.getOperand(0).getSymbolName()[0]);
        if (MI.isCall() || (MI.isInlineAsm() && !Boundary) || MI.isBundled() ||
            (MI.hasUnmodeledSideEffects() && !MI.isReturn() && !Boundary)) {
          Legal = false;
          break;
        }
        if (MI.isReturn())
          continue;
        for (const auto &MO : MI.operands())
          if (MO.isRegMask() ||
              (MO.isReg() && MO.getReg() &&
               (switched(MO.getReg(), TRI) || mainReg(MO.getReg()))))
            Legal = false;
      }
    if (Legal && HasBank) {
      for (auto &MBB : MF) {
        for (auto &MI : MBB) {
          unsigned Opc = BankOpcode(MI);
          if (!Opc)
            continue;
          bool Low = MI.getOpcode() == Z80::BANK_INCL16 ||
                     MI.getOpcode() == Z80::BANK_DECL16;
          MI.setDesc(TII.get(Opc));
          for (auto &MO : MI.operands())
            if (MO.isReg() && MO.getReg()) {
              if (MCRegister R = mainReg(MO.getReg()))
                MO.setReg(Low ? TRI.getSubReg(R, Z80::sub_low) : R);
              if (MO.isDef())
                MO.setIsDead(false);
              else
                MO.setIsKill(false);
            }
          if (MI.getOpcode() == Z80::SETH16)
            TII.expandPostRAPseudo(MI);
        }
        for (auto &MI : MBB)
          if (MI.isReturn()) {
            auto Exit = BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Z80::EXX16));
            for (auto &MO : Exit->operands())
              if (MO.isReg() && MO.isUse())
                MO.setIsUndef(true);
            for (const auto &MO : MI.operands())
              if (MO.isReg() && MO.isUse())
                if (MCRegister R = mainReg(MO.getReg()))
                  Exit.addReg(R, RegState::Implicit);
          }
      }
      auto &Entry = MF.front();
      auto Insert = Entry.begin();
      // An interrupt before a leading DI must see the incoming bank. The
      // link selects the interrupt ABI independently of function features.
      if (MF.getTarget().getMCSubtargetInfo().hasFeature(
              Z80::FeatureWholeProgramInterruptABI)) {
        auto First = Entry.SkipPHIsLabelsAndDebug(Insert);
        if (First != Entry.end() && First->getOpcode() == Z80::DI)
          Insert = std::next(First);
      }
      auto Enter = BuildMI(Entry, Insert, DebugLoc(), TII.get(Z80::EXX16));
      for (auto &MO : Enter->operands())
        if (MO.isReg() && MO.isUse())
          MO.setIsUndef(true);
      for (auto LI : MF.front().liveins())
        Enter.addReg(LI.PhysReg, RegState::Implicit);
      recomputeBankLiveIns(MF);
      ++NumBankRegions;
      return true;
    }
  }

  for (auto &MBB : MF) {
    if (llvm::none_of(MBB, [=](const MachineInstr &MI) {
          return MI.getOpcode() == Load ||
                 (MI.getOpcode() == Z80::ALT_LOAD8 &&
                  MI.getOperand(1).getReg() == Z80::A_ALT);
        }))
      continue;
    // Materialize liveness only at potential region exits to keep the analysis
    // linear apart from the bounded scan at each entry.
    DenseMap<const MachineInstr *, BitVector> LiveAfter;
    LiveRegUnits Live(TRI);
    Live.addLiveOuts(MBB);
    for (const auto &MI : reverse(MBB)) {
      if (MI.getOpcode() == Save || MI.getOpcode() == Z80::ALT_SAVE8 ||
          ((MI.getOpcode() == Z80::LD8ap || MI.getOpcode() == Z80::LD8gp) &&
           MI.getIterator() != MBB.begin() &&
           std::prev(MI.getIterator())->getOpcode() == Load))
        LiveAfter.try_emplace(&MI, Live.getBitVector());
      Live.stepBackward(MI);
    }
    for (auto It = MBB.begin(); It != MBB.end();) {
      auto &Entry = *It++;
      if (Entry.getOpcode() == Z80::ALT_LOAD8 && It != MBB.end()) {
        auto End = std::next(It);
        if (End != MBB.end() && End->getOpcode() == Z80::ALT_SAVE8) {
          LiveRegUnits Out(TRI);
          Out.addUnits(LiveAfter.find(&*End)->second);
          if (updateAlternateAccumulator(Entry, *It, *End, TII, Out)) {
            ++NumBankRegions;
            Changed = true;
          }
        }
        continue;
      }
      if (Entry.getOpcode() != Load)
        continue;
      MCRegister Main = Entry.getOperand(0).getReg();
      MCRegister Alt = Entry.getOperand(1).getReg();
      MCRegister Bank = mainReg(Alt);
      if (!Bank || (!switched(Main, TRI) &&
                    !Z80::I16RegClass.contains(Main) &&
                    !Z80::I24RegClass.contains(Main)))
        continue;
      // A read-only cursor does not need a matching save. Read through its
      // resident bank when the temporary main-bank pointer dies at the load.
      // This also avoids moving an alternate pair through an index register
      // merely to issue a single byte load.
      if (It != MBB.end() &&
          (It->getOpcode() == Z80::LD8ap || It->getOpcode() == Z80::LD8gp) &&
          It->getOperand(1).getReg() == Main) {
        auto &Read = *It;
        LiveRegUnits Out(TRI);
        Out.addUnits(LiveAfter.find(&Read)->second);
        MCRegister Byte = Read.getOperand(0).getReg();
        bool Bridge = Byte != Z80::A;
        bool PreserveA = Bridge && !Out.available(Z80::A);
        // A load may overwrite a lane of its own address. Export its result
        // through A after EXX, requiring only the remaining address lanes to
        // be dead. A live accumulator can cross through unused AF'.
        Out.removeReg(Byte);
        unsigned Cost = (Bytes ? 2 : 8) + Bridge * (Bytes ? 1 : 4) +
                        PreserveA * (Bytes ? 2 : 8);
        if (Z80::G8RegClass.contains(Byte) && Out.available(Main) &&
            (!PreserveA || FreeAF) && Cost < (Bytes ? 4u : 29u)) {
          if (PreserveA)
            BuildMI(MBB, Entry, Entry.getDebugLoc(), TII.get(Z80::EXAF));
          auto Enter = BuildMI(MBB, Entry, Entry.getDebugLoc(),
                               TII.get(Wide ? Z80::EXX24 : Z80::EXX16));
          Entries.insert(Enter);
          for (auto &MO : Enter->operands())
            if (MO.isReg() && MO.isUse() &&
                (switched(MO.getReg(), TRI) ||
                 (mainReg(MO.getReg()) && MO.getReg() != Alt &&
                  Out.available(MO.getReg()))))
              MO.setIsUndef(true);
          for (MCRegister R : {Z80::B, Z80::C, Z80::D, Z80::E, Z80::H, Z80::L})
            if (!Out.available(R))
              Enter.addReg(R, RegState::Implicit);
          if (Wide) {
            for (MCRegister R : {Z80::BC, Z80::DE, Z80::HL})
              Out.removeReg(R);
            for (MCRegister R : {Z80::UBC, Z80::UDE, Z80::UHL})
              if (!Out.available(R))
                Enter.addReg(R, RegState::Implicit);
          }
          Read.setDesc(TII.get(Z80::LD8ap));
          Read.getOperand(0).setReg(Z80::A);
          Read.getOperand(0).setIsDead(false);
          Read.getOperand(1).setReg(Bank);
          Read.getOperand(1).setIsKill(false);
          It = std::next(Read.getIterator());
          Exits.insert(BuildMI(MBB, It, Read.getDebugLoc(),
                               TII.get(Wide ? Z80::EXX24 : Z80::EXX16)));
          if (Bridge)
            BuildMI(MBB, It, Read.getDebugLoc(), TII.get(Z80::LD8gg), Byte)
                .addReg(Z80::A, RegState::Kill);
          if (PreserveA)
            BuildMI(MBB, It, Read.getDebugLoc(), TII.get(Z80::EXAF));
          Entry.eraseFromParent();
          ++NumBankRegions;
          Changed = true;
          continue;
        }
      }
      SmallVector<MachineInstr *, 16> Body;
      MachineInstr *Exit = nullptr;
      MCRegister Bridge;
      bool Import = false, Defined = false, UsesA = false, DefinesF = false;
      bool ReadsF = false;
      bool Legal = true;
      unsigned Count = 0;
      for (auto Scan = It; Scan != MBB.end() && ++Count <= 32; ++Scan) {
        auto &MI = *Scan;
        if (MI.getOpcode() == Save) {
          if (MI.getOperand(0).getReg() == Alt &&
              MI.getOperand(1).getReg() == Main)
            Exit = &MI;
          break;
        }
        // Debug locations, stack/CFA changes, side effects and bank transfers
        // end a region. Keep all original memory accesses in their order.
        if (MI.isPseudo() || MI.isTerminator() || MI.isCall() ||
            MI.isInlineAsm() || MI.isBundled() || MI.isDebugInstr() ||
            MI.hasUnmodeledSideEffects() || MI.isCFIInstruction())
          break;
        bool DefBridge = false;
        for (const auto &MO : MI.operands()) {
          if (MO.isRegMask() || MO.isFI()) {
            Legal = false;
            break;
          }
          if (!MO.isReg() || !MO.getReg())
            continue;
          MCRegister R = MO.getReg();
          if (R == Z80::SPS || R == Z80::SPL || Z80::ALT8RegClass.contains(R) ||
              Z80::ALT16RegClass.contains(R) ||
              Z80::ALT24RegClass.contains(R)) {
            Legal = false;
            break;
          }
          UsesA |= TRI.regsOverlap(R, Z80::A);
          DefinesF |= MO.isDef() && TRI.regsOverlap(R, Z80::F);
          ReadsF |= MO.readsReg() && TRI.regsOverlap(R, Z80::F);
          if (!switched(R, TRI) || TRI.isSubRegisterEq(Main, R))
            continue;
          // One independently live byte can cross through A. A remains in the
          // primary AF bank during EXX, and is preserved when live on exit.
          if (!Z80::G8RegClass.contains(R) || (Bridge && Bridge != R)) {
            Legal = false;
            break;
          }
          Bridge = R;
          Import |= MO.readsReg() && !Defined;
          DefBridge |= MO.isDef();
        }
        Defined |= DefBridge;
        if (!Legal)
          break;
        Body.push_back(&MI);
      }
      if (!Exit || Body.empty() || !Legal || (Bridge && UsesA))
        continue;
      LiveRegUnits Out(TRI);
      Out.addUnits(LiveAfter.find(Exit)->second);
      bool ExportPair = !Out.available(Main);
      bool ExportByte = Bridge && Defined && !Out.available(Bridge);
      bool PreserveA = Bridge && !Out.available(Z80::A);
      // Saving AF must not restore over flags computed by the region.
      if (PreserveA && DefinesF)
        continue;
      bool SwapAF = PreserveA && FreeAF && !ReadsF;
      auto Map = [&](MCRegister R) -> MCRegister {
        if (R == Main)
          return Bank;
        if (unsigned Sub = TRI.getSubRegIndex(Main, R))
          return TRI.getSubReg(Bank, Sub);
        if (R == Bridge)
          return Z80::A;
        return R;
      };
      SmallVector<unsigned, 16> Opcodes;
      for (const auto *MI : Body) {
        unsigned Opc = MI->getOpcode();
        if (Opc == Z80::LD8gp && Map(MI->getOperand(0).getReg()) == Z80::A)
          Opc = Z80::LD8ap;
        if (Opc == Z80::LD8pg && Map(MI->getOperand(1).getReg()) == Z80::A)
          Opc = Z80::LD8pa;
        const auto &Desc = TII.get(Opc);
        unsigned I = 0;
        for (const auto &MO : MI->operands()) {
          if (MO.isReg() && MO.getReg()) {
            MCRegister R = Map(MO.getReg());
            if (MO.isImplicit()) {
              // Fixed implicit registers cannot be renamed without selecting
              // a different instruction (e.g. accumulator arithmetic).
              Legal &= R == MO.getReg().asMCReg();
            } else {
              const auto *RC = TII.getRegClass(Desc, I);
              Legal &= RC && RC->contains(R);
            }
          }
          ++I;
        }
        Opcodes.push_back(Opc);
      }
      if (!Legal)
        continue;
      unsigned NewCost = (Bytes ? 2 : 8) +
                         (Import + ExportByte) * (Bytes ? 1 : 4) +
                         PreserveA * (Bytes ? 2 : (SwapAF ? 8 : 21)) +
                         ExportPair * (Bytes ? 4 : 29);
      if (NewCost >= (Bytes ? 8u : 58u))
        continue;
      auto At = Entry.getIterator();
      auto Emit = [&](unsigned Opc) {
        return BuildMI(MBB, At, Entry.getDebugLoc(), TII.get(Opc));
      };
      auto CFI = [&](int Offset) {
        if (MF.needsFrameMoves() && !ST.getFrameLowering()->hasFP(MF)) {
          unsigned Idx = MF.addFrameInst(
              MCCFIInstruction::createAdjustCfaOffset(nullptr, Offset));
          Emit(TargetOpcode::CFI_INSTRUCTION).addCFIIndex(Idx);
        }
      };
      if (SwapAF)
        Emit(Z80::EXAF);
      else if (PreserveA) {
        Emit(Wide ? Z80::PUSH24AF : Z80::PUSH16AF);
        CFI(Wide ? 3 : 2);
      }
      if (Import)
        Emit(Z80::LD8gg).addDef(Z80::A).addReg(Bridge);
      auto EnterBank = Emit(Wide ? Z80::EXX24 : Z80::EXX16);
      Entries.insert(EnterBank);
      // EXX physically exchanges every pair, but old values overwritten by
      // this region are not semantic inputs. Express partial preservation as
      // byte uses instead of inventing uses of dead halves of a pair.
      LiveRegUnits Restore = Out;
      Restore.removeReg(Main);
      if (Defined && Bridge)
        Restore.removeReg(Bridge);
      for (auto &MO : EnterBank->operands())
        if (MO.isReg() && MO.isUse() &&
            (switched(MO.getReg(), TRI) ||
             (mainReg(MO.getReg()) && MO.getReg() != Alt &&
              Out.available(MO.getReg()))))
          MO.setIsUndef(true);
      for (MCRegister R : {Z80::B, Z80::C, Z80::D, Z80::E, Z80::H, Z80::L})
        if (!Restore.available(R))
          EnterBank.addReg(R, RegState::Implicit);
      if (Wide) {
        for (MCRegister R : {Z80::BC, Z80::DE, Z80::HL})
          Restore.removeReg(R);
        for (MCRegister R : {Z80::UBC, Z80::UDE, Z80::UHL})
          if (!Restore.available(R))
            EnterBank.addReg(R, RegState::Implicit);
      }
      for (unsigned I = 0; I != Body.size(); ++I) {
        auto &MI = *Body[I];
        MI.setDesc(TII.get(Opcodes[I]));
        for (auto &MO : MI.operands())
          if (MO.isReg() && MO.getReg()) {
            MO.setReg(Map(MO.getReg()));
            if (MO.isDef())
              MO.setIsDead(false);
            else
              MO.setIsKill(false);
          }
      }
      At = Exit->getIterator();
      Exits.insert(Emit(Wide ? Z80::EXX24 : Z80::EXX16));
      if (ExportByte)
        Emit(Z80::LD8gg).addDef(Bridge).addReg(Z80::A);
      if (SwapAF)
        Emit(Z80::EXAF);
      else if (PreserveA) {
        Emit(Wide ? Z80::POP24AF : Z80::POP16AF);
        CFI(Wide ? -3 : -2);
      }
      if (ExportPair)
        Emit(Load).addDef(Main).addReg(Alt);
      It = std::next(Exit->getIterator());
      Entry.eraseFromParent();
      Exit->eraseFromParent();
      ++NumBankRegions;
      Changed = true;
    }
  }
  if (!Wide)
    for (auto &MBB : MF) {
      SmallVector<std::pair<MachineInstr *, MachineInstr *>, 8> Groups;
      for (auto I = MBB.begin(); I != MBB.end();) {
        MachineInstr *First = &*I;
        if (I->getOpcode() == Z80::ALT_SAVE16 &&
            std::next(I) != MBB.end() && BankOpcode(*std::next(I)))
          ++I;
        if (!BankOpcode(*I)) {
          ++I;
          continue;
        }
        MachineInstr *Last = &*I;
        while (++I != MBB.end() && BankOpcode(*I))
          Last = &*I;
        if (I != MBB.end() && I->getOpcode() == Z80::ALT_LOAD16)
          Last = &*I++;
        Groups.emplace_back(First, Last);
      }
      if (Groups.empty())
        continue;
      DenseMap<MachineInstr *, BitVector> After;
      for (auto [First, Last] : Groups)
        After.try_emplace(Last);
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(MBB);
      for (auto &MI : reverse(MBB)) {
        auto Found = After.find(&MI);
        if (Found != After.end())
          Found->second = Live.getBitVector();
        Live.stepBackward(MI);
      }
      for (auto [First, Last] : Groups) {
        LiveRegUnits Out(TRI);
        Out.addUnits(After.find(Last)->second);
        LiveRegUnits In = Out;
        auto End = std::next(Last->getIterator());
        for (auto I = End; I != First->getIterator();)
          In.stepBackward(*--I);
        auto DL = First->getDebugLoc();
        auto CFI = [&](MachineBasicBlock::iterator At, int Offset) {
          if (MF.needsFrameMoves() && !ST.getFrameLowering()->hasFP(MF)) {
            unsigned Idx = MF.addFrameInst(
                MCCFIInstruction::createAdjustCfaOffset(nullptr, Offset));
            BuildMI(MBB, At, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
                .addCFIIndex(Idx);
          }
        };
        // Save primary sources before bank activation and restore primary
        // destinations after it so resident arithmetic can share the
        // transfer's bank switch. Form load/store regions first to preserve
        // opportunities for resident memory access.
        if (First->getOpcode() == Z80::ALT_SAVE16) {
          BuildMI(MBB, First, DL, TII.get(Z80::PUSH16r))
              .addReg(First->getOperand(1).getReg(),
                      getUndefRegState(First->getOperand(1).isUndef()));
          CFI(First->getIterator(), 2);
        }
        MCRegister Result;
        if (Last->getOpcode() == Z80::ALT_LOAD16) {
          Result = Last->getOperand(0).getReg();
          Out.removeReg(Result);
        }
        auto Enter = BuildMI(MBB, First, DL, TII.get(Z80::EXX16));
        Entries.insert(Enter);
        for (auto &MO : Enter->operands())
          if (MO.isReg() && MO.isUse())
            MO.setIsUndef(true);
        for (MCRegister R : {Z80::B, Z80::C, Z80::D, Z80::E, Z80::H, Z80::L,
                             Z80::B_ALT, Z80::C_ALT, Z80::D_ALT, Z80::E_ALT,
                             Z80::H_ALT, Z80::L_ALT})
          if (!In.available(R))
            Enter.addReg(R, RegState::Implicit);
        for (auto I = First->getIterator(); I != End;) {
          auto &Operation = *I++;
          if (Operation.getOpcode() == Z80::ALT_SAVE16) {
            BuildMI(MBB, Operation, DL, TII.get(Z80::POP16r),
                    mainReg(Operation.getOperand(0).getReg()));
            CFI(Operation.getIterator(), -2);
            Operation.eraseFromParent();
            continue;
          }
          if (Operation.getOpcode() == Z80::ALT_LOAD16) {
            BuildMI(MBB, Operation, DL, TII.get(Z80::PUSH16r))
                .addReg(mainReg(Operation.getOperand(1).getReg()),
                        getUndefRegState(Operation.getOperand(1).isUndef()));
            CFI(Operation.getIterator(), 2);
            Operation.eraseFromParent();
            continue;
          }
          bool Low = Operation.getOpcode() == Z80::BANK_INCL16 ||
                     Operation.getOpcode() == Z80::BANK_DECL16;
          Operation.setDesc(TII.get(BankOpcode(Operation)));
          for (auto &MO : Operation.operands())
            if (MO.isReg() && MO.getReg()) {
              if (MCRegister Main = mainReg(MO.getReg()))
                MO.setReg(Main);
              if (MO.isUse())
                MO.setIsKill(false);
              else
                MO.setIsDead(false);
            }
          if (Low)
            for (unsigned Op : {0u, 1u})
              Operation.getOperand(Op).setReg(
                  TRI.getSubReg(Operation.getOperand(Op).getReg(), Z80::sub_low));
          if (Operation.getOpcode() == Z80::ADD16rr ||
              Operation.getOpcode() == Z80::SETH16)
            TII.expandPostRAPseudo(Operation);
        }
        auto Exit = BuildMI(MBB, End, DL, TII.get(Z80::EXX16));
        Exits.insert(Exit);
        if (Result) {
          BuildMI(MBB, End, DL, TII.get(Z80::POP16r), Result);
          CFI(End, -2);
        }
        for (auto &MO : Exit->operands())
          if (MO.isReg() && MO.isUse())
            MO.setIsUndef(true);
        for (MCRegister R : {Z80::B_ALT, Z80::C_ALT, Z80::D_ALT, Z80::E_ALT,
                             Z80::H_ALT, Z80::L_ALT}) {
          MCRegister Main = mainReg(R);
          if (!Out.available(R))
            Exit.addReg(Main, RegState::Implicit);
          if (!Out.available(Main))
            Exit.addReg(R, RegState::Implicit);
        }
        ++NumBankRegions;
        Changed = true;
      }
    }
  bool SplitLoop = false;
  bool MovedAcrossBlocks = false;
  // A join can keep the alternate bank active when every incoming edge
  // would restore the primary bank immediately before entering the block.
  if (!Wide && !Entries.empty())
    for (auto &MBB : MF) {
      if (MBB.empty() || !Entries.contains(&MBB.front()) || MBB.pred_empty() ||
          MBB.isEntryBlock() || MBB.hasAddressTaken() || MBB.isEHPad() ||
          MBB.isInlineAsmBrIndirectTarget())
        continue;
      SmallVector<MachineInstr *, 4> Incoming;
      if (!llvm::all_of(MBB.predecessors(), [&](MachineBasicBlock *Pred) {
            if (Pred == &MBB || Pred->succ_size() != 1)
              return false;
            auto End = Pred->getFirstTerminator();
            if (End == Pred->begin() ||
                (End != Pred->end() &&
                 (End->getOpcode() != Z80::JQ || End->isBundled() ||
                  End->getNumOperands() != 1 || std::next(End) != Pred->end())))
              return false;
            auto *Exit = &*std::prev(End);
            Incoming.push_back(Exit);
            return Exits.contains(Exit);
          }))
        continue;
      Entries.erase(&MBB.front());
      MBB.front().eraseFromParent();
      for (auto *Exit : Incoming) {
        Exits.erase(Exit);
        Exit->eraseFromParent();
      }
      ++NumBankJoins;
      MovedAcrossBlocks = Changed = true;
    }
  if (!Wide)
    for (auto &MBB : MF) {
      if (MBB.succ_size() != 2 || MBB.pred_size() < 2 || MBB.empty() ||
          !MBB.isSuccessor(&MBB) || !Entries.contains(&MBB.front()))
        continue;
      auto *Before = *llvm::find_if(MBB.predecessors(),
                                    [&](auto *B) { return B != &MBB; });
      auto *After =
          *llvm::find_if(MBB.successors(), [&](auto *B) { return B != &MBB; });
      if (MBB.isEntryBlock() || MBB.hasAddressTaken() || MBB.isEHPad() ||
          MBB.isInlineAsmBrIndirectTarget() || After->isEntryBlock() ||
          After->hasAddressTaken() || After->isEHPad() ||
          After->isInlineAsmBrIndirectTarget())
        continue;
      auto Branch = MBB.getFirstTerminator();
      if (Branch == MBB.begin())
        continue;
      auto Exit = std::prev(Branch);
      if (!Exits.contains(&*Exit))
        continue;
      bool Legal = true, UsesA = false;
      for (auto I = std::next(MBB.begin()); I != Exit; ++I) {
        Legal &= !I->isBundled() && !I->isCall() && !I->isInlineAsm() &&
                 !I->isCFIInstruction() && !I->isDebugInstr() &&
                 !I->hasUnmodeledSideEffects() &&
                 I->getOpcode() != Z80::EXX16 && I->getOpcode() != Z80::EXX24 &&
                 !Entries.contains(&*I) && !Exits.contains(&*I);
        UsesA |=
            I->readsRegister(Z80::A, &TRI) || I->modifiesRegister(Z80::A, &TRI);
      }
      for (auto I = Branch; I != MBB.end(); ++I)
        Legal &=
            I->isBranch() && llvm::none_of(I->operands(), [&](auto &MO) {
              return MO.isRegMask() ||
                     (MO.isReg() && MO.getReg() &&
                      (switched(MO.getReg(), TRI) || mainReg(MO.getReg())));
            });
      if (!Legal)
        continue;
      if (MBB.pred_size() != 2 || Before->succ_size() != 1) {
        // Keep all incoming edges on the original block. Only the direct
        // backedge skips the exchange, so the loop and its continuation
        // can share one activation even with several incoming edges.
        if (After->pred_size() != 1 || After->empty() ||
            !Entries.contains(&After->front()) ||
            !llvm::any_of(make_range(Branch, MBB.end()), [&](auto &MI) {
              return (MI.getOpcode() == Z80::JQCC ||
                      MI.getOpcode() == Z80::JQ) &&
                     MI.getOperand(0).isMBB() &&
                     MI.getOperand(0).getMBB() == &MBB;
            }))
          continue;
        auto *Loop = MBB.splitAt(MBB.front(), /*UpdateLiveIns=*/false);
        Loop->ReplaceUsesOfBlockWith(&MBB, Loop);
        After->splice(After->begin(), Loop, Exit);
        SplitLoop = MovedAcrossBlocks = Changed = true;
        continue;
      }
      if (After->pred_size() != 1) {
        if (joinBankedLoop(*Before, MBB, *After, *Exit, Entries, Exits, TRI))
          MovedAcrossBlocks = Changed = true;
        continue;
      }
      // A single-entry polling loop can retain the active bank across its
      // backedge. Dedicated incoming and outgoing blocks allow activation
      // before the loop and restoration after it without changing the bank on
      // other paths.
      if (!UsesA && !After->empty()) {
        auto &Import = After->front();
        unsigned Opc = Import.getOpcode();
        if ((Opc == Z80::LD8gg || Opc == Z80::LD8xx || Opc == Z80::LD8yy ||
             Opc == Z80::LD8ri) &&
            !Import.isBundled() && Import.getOperand(0).getReg() == Z80::A) {
          Register Source = Import.getOperand(1).isReg()
                                ? Import.getOperand(1).getReg()
                                : Register();
          bool Stable =
              !Source ||
              llvm::none_of(
                  make_range(std::next(MBB.begin()), Exit),
                  [&](auto &MI) { return MI.modifiesRegister(Source, &TRI); });
          // This pure import is executed on every loop exit, and neither A
          // nor its source changes while waiting. Loading it before entry
          // also lets the following bank operation share the activation.
          if (Stable)
            Before->splice(Before->getFirstTerminator(), After,
                           Import.getIterator());
        }
      }
      Before->splice(Before->getFirstTerminator(), &MBB, MBB.begin());
      After->splice(After->begin(), &MBB, Exit);
      MovedAcrossBlocks = true;
      Changed = true;
    }
  if (!Changed)
    return false;
  for (auto &MBB : MF) {
    // Independently allocated regions can share a bank activation across
    // unbanked arithmetic. Primary-bank operands, control flow, debug
    // locations and unwind changes end the region.
    MachineInstr *LastExit = nullptr;
    for (auto It = MBB.begin(); It != MBB.end();) {
      auto &MI = *It++;
      // Saturating byte arithmetic expands atomically and touches only its
      // declared operands and AF. An index-memory operand remains accessible
      // while either bank is active, just like an ordinary accumulator op.
      bool AtomicArithmetic = MI.getOpcode() == Z80::SADDSAT8ar ||
                              MI.getOpcode() == Z80::SADDSAT8ai ||
                              MI.getOpcode() == Z80::SADDSAT8ap;
      if (Entries.contains(&MI) && LastExit) {
        Exits.erase(LastExit);
        Entries.erase(&MI);
        LastExit->eraseFromParent();
        MI.eraseFromParent();
        LastExit = nullptr;
        ++NumBankJoins;
      } else if (Exits.contains(&MI)) {
        LastExit = &MI;
      } else if ((MI.isPseudo() && !AtomicArithmetic) ||
                 MI.isTerminator() || MI.isCall() ||
                 MI.isInlineAsm() || MI.isBundled() ||
                 MI.hasUnmodeledSideEffects() ||
                 llvm::any_of(MI.operands(), [&](const MachineOperand &MO) {
                   return MO.isRegMask() ||
                          (MO.isReg() && MO.getReg() &&
                           (switched(MO.getReg(), TRI) ||
                            Z80::ALT8RegClass.contains(MO.getReg()) ||
                            Z80::ALT16RegClass.contains(MO.getReg()) ||
                            Z80::ALT24RegClass.contains(MO.getReg())));
                 })) {
        LastExit = nullptr;
      }
    }
  }
  if (SplitLoop)
    MF.RenumberBlocks();
  if (MovedAcrossBlocks) {
    for (auto &MBB : MF) {
      for (auto &MI : MBB)
        for (auto &MO : MI.operands())
          if (MO.isReg()) {
            if (MO.isUse())
              MO.setIsKill(false);
            else
              MO.setIsDead(false);
          }
    }
    recomputeBankLiveIns(MF);
  }
  return Changed;
}

char Z80BankRegionAllocator::ID = 0;
INITIALIZE_PASS(Z80BankRegionAllocator, DEBUG_TYPE, "Z80 Bank Region Allocator",
                false, false)
FunctionPass *llvm::createZ80BankRegionAllocator() {
  return new Z80BankRegionAllocator();
}
