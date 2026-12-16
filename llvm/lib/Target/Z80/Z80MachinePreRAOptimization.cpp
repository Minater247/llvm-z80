//=== lib/Target/Z80/Z80MachinePreRAOptimization.cpp ----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does combining of machine instructions at the generic MI level,
// before register allocation.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80CallingConv.h"
#include "Z80InstrInfo.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include <optional>
#include <tuple>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "z80-machine-prera-opt"

using namespace llvm;
static cl::opt<bool> CompleteLowCopies(
    "z80-complete-low-copies", cl::Hidden, cl::init(true),
    cl::desc("Complete low-byte copies with matching high lanes"));
static cl::opt<bool> ReuseIncomingCopies(
    "z80-reuse-incoming-copies", cl::Hidden, cl::init(true),
    cl::desc("Reuse cursor pairs equated by incoming copies"));

static cl::opt<bool> ScalarStreamLoads(
    "z80-scalar-stream-loads", cl::Hidden, cl::init(true),
    cl::desc("Use free accumulators for repeated scalar byte loads"));

namespace {
static void useByteAddress(MachineInstr &MI, Register Pointer) {
  const auto &ST = MI.getMF()->getSubtarget<Z80Subtarget>();
  bool Load = MI.getOpcode() == Z80::LD8am;
  MachineOperand A =
      Load ? *MI.findRegisterDefOperand(Z80::A, ST.getRegisterInfo())
           : *MI.findRegisterUseOperand(Z80::A, ST.getRegisterInfo());
  A.setImplicit(false);
  auto New = BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
                     ST.getInstrInfo()->get(Load ? Z80::LD8ap : Z80::LD8pa));
  if (Load)
    New.add(A).addReg(Pointer);
  else
    New.addReg(Pointer).add(A);
  New.cloneMemRefs(MI).setMIFlags(MI.getFlags());
  MI.eraseFromParent();
}

/// Offer a shared pointer for repeated absolute accumulator accesses.
/// Memory operations retain their position and metadata. Allocation can keep
/// the pointer in either bank or rematerialize its direct-address accesses.
static bool
shareAbsoluteByteAddresses(MachineFunction &MF,
                           std::optional<MachineDominatorTree> &Dominators) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops() ||
      MF.getFunction().hasFnAttribute(Attribute::Naked))
    return false;
  MapVector<int64_t, SmallVector<MachineInstr *, 8>> Accesses;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (MI.isCall() || MI.isInlineAsm())
        return false;
      if ((MI.getOpcode() == Z80::LD8am || MI.getOpcode() == Z80::LD8ma) &&
          !MI.isBundled() && MI.getOperand(0).isImm())
        Accesses[MI.getOperand(0).getImm()].push_back(&MI);
    }
  const auto &TII = *ST.getInstrInfo();
  auto &MRI = MF.getRegInfo();
  bool Changed = false;
  for (auto &[Address, Uses] : Accesses) {
    if (Uses.size() < 3)
      continue;
    MachineBasicBlock *Block = Uses.front()->getParent();
    for (auto *MI : drop_begin(Uses)) {
      if (Block == MI->getParent())
        continue;
      if (!Dominators)
        Dominators.emplace(MF);
      Block = Dominators->findNearestCommonDominator(Block, MI->getParent());
      if (!Block)
        break;
    }
    if (!Block)
      continue;
    MF.getProperties().resetNoVRegs();
    // A shared absolute address saves six cycles per access in a primary
    // pair. An index register adds six cycles and saves no instruction bytes.
    Register Pointer = MRI.createVirtualRegister(&Z80::G16RegClass);
    auto First = llvm::find_if(
        Uses, [&](MachineInstr *MI) { return MI->getParent() == Block; });
    auto Insert = First == Uses.end() ? Block->getFirstTerminator()
                                      : MachineBasicBlock::iterator(*First);
    BuildMI(*Block, Insert, DebugLoc(), TII.get(Z80::LD16ri), Pointer)
        .addImm(Address);
    for (auto *MI : Uses)
      useByteAddress(*MI, Pointer);
    Changed = true;
  }
  return Changed;
}

// Only HL can store an immediate through a primary register pair. With
// the first address in HL', the second byte can stay in A through both
// stores and one pair of bank exchanges pays for both accesses.
static bool foldBankStoreImmediate(MachineInstr &Store, MachineInstr &Second,
                                   Register Pointer, bool Shared) {
  auto &MBB = *Store.getParent();
  auto &MF = *MBB.getParent();
  auto &MRI = MF.getRegInfo();
  auto *Def = MRI.getUniqueVRegDef(Pointer);
  if (!Def || !((Def->getOpcode() == Z80::BANK_KNOWN16 &&
                 Def->getOperand(1).getReg() == Z80::HL_ALT) ||
                (Shared && Def->getOpcode() == Z80::LD16ri &&
                 MRI.getRegClass(Pointer) == &Z80::A16RegClass)))
    return false;
  auto I = Store.getIterator();
  if (I == MBB.instr_begin())
    return false;
  auto After = std::next(I);
  if (After == MBB.instr_end())
    return false;
  auto &Next = *After;
  if (!Next.isFullCopy() || Next.getOperand(0).getReg() != Z80::A ||
      Next.getNumOperands() != 2 || Next.getOperand(1).getReg() == Z80::A ||
      Next.isBundled() || std::next(After) != Second.getIterator())
    return false;
  auto &Load = *std::prev(I);
  if (!Load.isFullCopy() || Load.getOperand(0).getReg() != Z80::A ||
      Load.getNumOperands() != 2 || Load.isBundled() ||
      Load.getOperand(1).isUndef() || !Load.getOperand(1).getReg().isVirtual())
    return false;
  auto *Value = MRI.getUniqueVRegDef(Load.getOperand(1).getReg());
  if (!Value || Value->getOpcode() != Z80::LD8ri ||
      Value->getOperand(0).getSubReg() || !Value->getOperand(1).isImm() ||
      Value->getNumOperands() != 2 || Value->isBundled() ||
      !MRI.constrainRegClass(Pointer, &Z80::A16RegClass))
    return false;
  BuildMI(MBB, Store.getIterator(), Store.getDebugLoc(),
          MF.getSubtarget().getInstrInfo()->get(Z80::LD8pi))
      .addReg(Pointer)
      .addImm(Value->getOperand(1).getImm())
      .cloneMemRefs(Store)
      .setMIFlags(Store.getFlags());
  Load.eraseFromParent();
  Store.eraseFromParent();
  if (MRI.use_nodbg_empty(Value->getOperand(0).getReg())) {
    MRI.markUsesInDebugValueAsUndef(Value->getOperand(0).getReg());
    Value->eraseFromParent();
  }
  return true;
}

// A caller can reuse constant pointers that it supplies in preserved bank
// registers. Group nearby accesses so the savings repay both bank exchanges.
static bool
reuseBankAddressArguments(MachineFunction &MF,
                          SmallPtrSetImpl<MachineBasicBlock *> &Regions) {
  auto &MRI = MF.getRegInfo();
  DenseMap<int64_t, Register> Pointers;
  for (auto &MI : MF.front()) {
    bool Incoming = MI.getOpcode() == Z80::BANK_KNOWN16;
    if (!Incoming && MI.getOpcode() != Z80::LD16ri)
      continue;
    Register R = MI.getOperand(0).getReg();
    const auto &Value = MI.getOperand(Incoming ? 2 : 1);
    if (!R.isVirtual() || !MRI.hasOneDef(R) || MI.getOperand(0).getSubReg() ||
        !Value.isImm())
      continue;
    if (Incoming ||
        llvm::any_of(MRI.use_nodbg_instructions(R), [](const auto &Use) {
          return Use.isFullCopy() &&
                 Z80::ALT16RegClass.contains(Use.getOperand(0).getReg());
        }))
      Pointers.try_emplace(Value.getImm(), R);
  }
  if (Pointers.empty())
    return false;
  SmallDenseSet<Register, 4> Extended;
  for (auto &MBB : MF) {
    if (&MBB == &MF.front())
      continue;
    SmallVector<MachineInstr *, 8> Group;
    bool Masked = false;
    auto Flush = [&] {
      bool Share = Group.size() >= 3;
      for (unsigned I = 1; I < Group.size(); ++I) {
        auto *First = Group[I - 1];
        auto *Second = Group[I];
        if (!First || First->getOpcode() != Z80::LD8ma ||
            Second->getOpcode() != Z80::LD8ma)
          continue;
        Register P = Pointers.lookup(First->getOperand(0).getImm());
        if (foldBankStoreImmediate(*First, *Second, P, Share || Masked)) {
          Extended.insert(P);
          Group[I - 1] = nullptr;
          Share = true;
        }
      }
      if (Share) {
        Regions.insert(&MBB);
        for (auto *MI : Group) {
          if (!MI)
            continue;
          Register P = Pointers.lookup(MI->getOperand(0).getImm());
          Extended.insert(P);
          useByteAddress(*MI, P);
        }
      }
      Group.clear();
    };
    for (auto &MI : MBB) {
      if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
          MI.hasUnmodeledSideEffects()) {
        Flush();
        if (!MI.isInlineAsm() || MI.getOperand(0).getSymbolName()[0])
          Masked = MI.getOpcode() == Z80::DI;
        continue;
      }
      // BIT can read through HL' without disturbing the accumulator. A
      // constant address materialized for several tests may otherwise be
      // rematerialized on every iteration of a polling loop.
      if (MI.getOpcode() == Z80::BIT8pb &&
          MI.getOperand(0).getReg().isVirtual() &&
          !MI.getOperand(0).getSubReg()) {
        auto *Base = MRI.getUniqueVRegDef(MI.getOperand(0).getReg());
        if (!Base || Base->getOpcode() != Z80::LD16ri || Base->isBundled() ||
            Base->getNumOperands() != 2 || !Base->getOperand(1).isImm() ||
            Base->getOperand(0).getSubReg())
          continue;
        Register P = Pointers.lookup(Base->getOperand(1).getImm());
        auto *Known = P ? MRI.getUniqueVRegDef(P) : nullptr;
        if (!Known || Known->getOpcode() != Z80::BANK_KNOWN16 ||
            Known->getOperand(1).getReg() != Z80::HL_ALT ||
            !MRI.constrainRegClass(P, &Z80::A16RegClass))
          continue;
        MI.getOperand(0).setReg(P);
        Register Old = Base->getOperand(0).getReg();
        if (MRI.use_nodbg_empty(Old)) {
          MRI.markUsesInDebugValueAsUndef(Old);
          Base->eraseFromParent();
        }
        Extended.insert(P);
        continue;
      }
      if ((MI.getOpcode() == Z80::LD8ma || MI.getOpcode() == Z80::LD8am) &&
          MI.getNumOperands() == 2 && MI.getOperand(0).isImm() &&
          Pointers.contains(MI.getOperand(0).getImm()))
        Group.push_back(&MI);
    }
    Flush();
  }
  for (Register R : Extended) {
    MRI.getUniqueVRegDef(R)->getOperand(0).setIsDead(false);
    MRI.clearKillFlags(R);
  }
  return !Extended.empty();
}

/// Retain invariant index arguments through calls in a single-block loop.
/// Accept a whole-pair copy near a call when both argument setup and the call
/// preserve its value. Require one loop entry. Return true when copies were
/// introduced, leaving exceptional exits unchanged.
static bool retainPreservedArguments(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  auto &MRI = MF.getRegInfo();
  bool Changed = false;
  for (auto &MBB : MF)
    for (auto &Call : MBB) {
      if (!Call.isCall() || Call.isTerminator() || Call.isBundled() ||
          !llvm::is_contained(MBB.successors(), &MBB) ||
          MBB.hasEHPadSuccessor() ||
          llvm::none_of(Call.operands(), [](const MachineOperand &MO) {
            return MO.isRegMask();
          }))
        continue;
      MachineBasicBlock *Entry = nullptr;
      bool SingleEntry = true;
      for (auto *Pred : MBB.predecessors())
        if (Pred != &MBB) {
          SingleEntry &= !Entry || Entry == Pred;
          Entry = Pred;
        }
      if (!SingleEntry || !Entry || Entry->succ_size() != 1)
        continue;
      SmallSet<Register, 4> Retained;
      for (const auto &Arg : Call.operands()) {
        if (!Arg.isReg() || !Arg.isUse() || Arg.isUndef() ||
            !Z80::R16RegClass.contains(Arg.getReg()) ||
            Call.modifiesRegister(Arg.getReg(), &TRI))
          continue;
        Register P = Arg.getReg();
        auto It = Call.getIterator();
        unsigned Budget = 16;
        SmallSet<Register, 8> Modified;
        while (It != MBB.begin() && Budget--) {
          auto &MI = *--It;
          if (MI.isCopy() && MI.getOperand(0).getReg() == P &&
              !MI.getOperand(0).getSubReg() &&
              !MI.getOperand(1).getSubReg()) {
            const auto &Src = MI.getOperand(1);
            Register R = Src.getReg();
            if (R.isVirtual() && !Src.isUndef() && !Src.isKill() &&
                Z80::I16RegClass.hasSubClassEq(MRI.getRegClass(R)) &&
                MRI.getRegClass(R)->contains(P) &&
                llvm::none_of(MRI.def_operands(R), [&](const auto &Def) {
                  return Def.getParent()->getParent() == &MBB;
                }) &&
                !Modified.contains(R) && Retained.insert(R).second) {
              Register Local = MRI.createVirtualRegister(MRI.getRegClass(R));
              for (auto &Use : llvm::make_early_inc_range(MRI.use_operands(R)))
                if (Use.getParent()->getParent() == &MBB)
                  Use.setReg(Local);
              // A copy after the call ends the fixed argument overlap,
              // allowing allocation to retain the value in its argument
              // register. Confine that reaching value to the loop to avoid
              // extending unrelated lifetimes.
              BuildMI(*Entry, Entry->getFirstTerminator(), Call.getDebugLoc(),
                      TII.get(TargetOpcode::COPY), Local).addReg(R);
              BuildMI(MBB, std::next(Call.getIterator()), Call.getDebugLoc(),
                      TII.get(TargetOpcode::COPY), Local).addReg(P);
              MRI.clearKillFlags(R);
              for (auto &MO : Call.operands())
                if (MO.isReg() && MO.isUse() && TRI.regsOverlap(MO.getReg(), P))
                  MO.setIsKill(false);
              MRI.leaveSSA();
              Changed = true;
            }
            break;
          }
          if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
              MI.modifiesRegister(P, &TRI))
            break;
          for (const auto &Def : MI.defs())
            if (Def.isReg() && Def.getReg().isVirtual())
              Modified.insert(Def.getReg());
        }
      }
    }
  return Changed;
}

// When a call replaces a pair but a later instruction still needs one of
// its bytes, only that byte has to survive the call. Keeping the complete
// pair live would prevent it from sharing the argument register.
static bool splitBankArgumentByte(MachineFunction &MF, Register R) {
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  MachineOperand *Read = nullptr;
  for (auto &MO : MRI.reg_nodbg_operands(R)) {
    const auto &MI = *MO.getParent();
    if (MI.isBundled())
      return false;
    if (!MO.getSubReg()) {
      if (!MI.isFullCopy())
        return false;
      continue;
    }
    if (MO.isDef() || MO.isUndef() || MO.isTied() || MO.isImplicit() ||
        (MO.getSubReg() != Z80::sub_low && MO.getSubReg() != Z80::sub_high))
      return false;
    if (MI.isCopy())
      continue;
    if (Read)
      return false;
    Read = &MO;
  }
  if (!Read)
    return false;
  auto &Use = *Read->getParent();
  const auto *RC =
      Use.getRegClassConstraint(Read - &Use.getOperand(0), &TII, &TRI);
  if (!RC || !Z80::R8RegClass.hasSubClassEq(RC))
    return false;
  auto *Block = Use.getParent();
  auto I = Use.getIterator();
  MachineInstr *Call = nullptr;
  for (unsigned Budget = 64; Budget; --Budget) {
    if (I == Block->instr_begin()) {
      Call = nullptr;
      if (Block->pred_size() != 1 || Block->isEHPad() || Block->isEntryBlock())
        return false;
      Block = *Block->pred_begin();
      I = Block->instr_end();
      continue;
    }
    auto &MI = *--I;
    if (MI.isDebugInstr())
      continue;
    if (MI.isBundled())
      return false;
    if (MI.isCall())
      Call = &MI;
    if (MI.modifiesRegister(R, &TRI))
      return false;
    if (!Call || !MI.isFullCopy() || MI.getOperand(1).getReg() != R)
      continue;
    Register P = MI.getOperand(0).getReg();
    if (!Z80::ALT16RegClass.contains(P) || !Call->readsRegister(P, &TRI) ||
        !Call->modifiesRegister(P, &TRI))
      return false;
    Register Byte = MRI.createVirtualRegister(RC);
    // If the byte was already read through A, capture it there and
    // reuse the snapshot for later reads before this call.
    MachineInstr *First = nullptr;
    for (auto J = I; J != Block->instr_begin() && Budget; --Budget) {
      auto &Prev = *--J;
      if (Prev.modifiesRegister(R, &TRI) || Prev.isCall() || Prev.isBundled())
        break;
      if (Prev.isCopy() && Prev.getOperand(1).getReg() == R &&
          Prev.getOperand(1).getSubReg() == Read->getSubReg() &&
          Prev.getOperand(0).getReg() == Z80::A &&
          !Prev.getOperand(1).isUndef()) {
        if (First) {
          First->getOperand(1).setReg(Byte);
          First->getOperand(1).setSubReg(0);
          First->getOperand(1).setIsKill(false);
        }
        First = &Prev;
      }
    }
    if (First) {
      First->getOperand(0).setIsDead(false);
      BuildMI(*Block, std::next(First->getIterator()), First->getDebugLoc(),
              TII.get(TargetOpcode::COPY), Byte)
          .addReg(Z80::A);
    } else {
      BuildMI(*Block, MI, MI.getDebugLoc(), TII.get(TargetOpcode::COPY), Byte)
          .addReg(R, {}, Read->getSubReg());
    }
    Read->setReg(Byte);
    Read->setIsKill(false);
    Read->setSubReg(0);
    MRI.clearKillFlags(R);
    return true;
  }
  return false;
}

/// Expose alternate-bank placements for whole-pair cursors and accumulator
/// accesses after coalescing. Preserve primary-register constraints on other
/// byte operands.
static bool selectBankInstructions(MachineFunction &MF) {
  bool changed = false;
  auto &MRI = MF.getRegInfo();
  const auto *TII = MF.getSubtarget().getInstrInfo();
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (MF.getFunction().getCallingConv() == CallingConv::Z80_BankState ||
      MF.getFunction().hasFnAttribute("z80-address-arguments")) {
    auto Text = MF.getFunction()
                    .getFnAttribute(
                        MF.getFunction().hasFnAttribute("z80-address-arguments")
                            ? "z80-address-arguments"
                            : "z80-bank-addresses")
                    .getValueAsString();
    SmallVector<StringRef, 2> Addresses;
    Text.split(Addresses, ',');
    auto Regs = getZ80BankLayout(MF.getFunction());
    unsigned First =
        MF.getFunction().hasFnAttribute("z80-address-arguments") ? 0 : 1;
    for (unsigned I = 0; I != Addresses.size() && First + I < Regs.size();
         ++I) {
      uint64_t Value = 0;
      if (Addresses[I].getAsInteger(10, Value))
        continue;
      for (auto &MI : MF.front())
        if (MI.isCopy() && MI.getOperand(0).getReg().isVirtual() &&
            !MI.getOperand(0).getSubReg() && !MI.getOperand(1).getSubReg()) {
          Register Src = MI.getOperand(1).getReg();
          if (Src == Regs[First + I]) {
            MI.setDesc(TII->get(Z80::BANK_KNOWN16));
            MI.addOperand(MF, MachineOperand::CreateImm(Value));
            // Return the incoming addresses explicitly. This gives allocation
            // live ranges for preserving them rather than merely promising
            // preservation in a register mask.
            if (MF.getFunction().hasFnAttribute("z80-address-arguments")) {
              MI.getOperand(0).setIsDead(false);
              Register Address = MI.getOperand(0).getReg();
              MRI.clearKillFlags(Address);
              for (auto &Block : MF)
                for (auto &Ret : Block)
                  if (Ret.isReturn()) {
                    BuildMI(Block, Ret, Ret.getDebugLoc(),
                            TII->get(TargetOpcode::COPY), Src)
                        .addReg(Address);
                    Ret.addOperand(MF,
                                   MachineOperand::CreateReg(Src, false, true));
                  }
            }
            changed = true;
          }
        }
    }
  }
  // Carry the state channel through helpers that leave it unchanged. These
  // physical uses also keep late bank-region scratch out of the channel.
  if (MF.getFunction().hasFnAttribute("z80-preserve-state-bank")) {
    for (MCRegister R : getZ80BankLayout(MF.getFunction())) {
      MRI.addLiveIn(R);
      for (auto &MBB : MF) {
        MBB.addLiveIn(R);
        for (auto &MI : MBB)
          if (MI.isReturn())
            MI.addOperand(MF, MachineOperand::CreateReg(R, false, true));
      }
    }
    changed = true;
  }
  if (!ST.useAlternateRegs() || !ST.is16Bit() || ST.hasEZ80Ops() ||
      MF.getFunction().hasFnAttribute(Attribute::Naked) ||
      MF.getFunction().getCallingConv() == CallingConv::PreserveAll)
    return changed;
  for (const auto &MBB : MF)
    for (const auto &MI : MBB)
      if (MI.isInlineAsm() && MI.getOperand(0).getSymbolName()[0])
        return changed;

  SmallPtrSet<MachineBasicBlock *, 4> BankAccessBlocks;
  changed |= reuseBankAddressArguments(MF, BankAccessBlocks);

  // Whole-pair pointer chains can stay in either bank. Subregister consumers
  // and instructions requiring a primary pair keep their existing classes.
  SmallDenseSet<Register, 32> Bankable;
  SmallDenseSet<Register, 16> BankAddresses;
  SmallDenseSet<Register, 16> BankArguments;
  SmallVector<Register, 16> Work;
  auto AddBankArgument = [&](Register R) {
    if (R.isVirtual() && BankArguments.insert(R).second)
      Work.push_back(R);
  };
  for (const auto &MBB : MF)
    for (const auto &MI : MBB)
      if ((MI.isCopy() || MI.getOpcode() == Z80::BANK_KNOWN16) &&
          !MI.getOperand(0).getSubReg() && !MI.getOperand(1).getSubReg()) {
        if (Z80::ALT16RegClass.contains(MI.getOperand(0).getReg()))
          AddBankArgument(MI.getOperand(1).getReg());
        if (Z80::ALT16RegClass.contains(MI.getOperand(1).getReg()))
          AddBankArgument(MI.getOperand(0).getReg());
      }
  while (!Work.empty()) {
    Register R = Work.pop_back_val();
    for (const auto &MO : MRI.reg_nodbg_operands(R)) {
      const auto &MI = *MO.getParent();
      if ((MI.isCopy() || MI.getOpcode() == Z80::BANK_KNOWN16) &&
          !MI.getOperand(0).getSubReg() && !MI.getOperand(1).getSubReg())
        AddBankArgument(MI.getOperand(MO.isDef() ? 1 : 0).getReg());
    }
  }
  SmallPtrSet<const MachineInstr *, 32> AccumulatorStores;
  for (const auto &MBB : MF) {
    LiveRegUnits Live(*ST.getRegisterInfo());
    Live.addLiveOuts(MBB);
    for (const auto &MI : llvm::reverse(MBB)) {
      if (MI.getOpcode() == Z80::LD8pg && Live.available(Z80::A))
        AccumulatorStores.insert(&MI);
      Live.stepBackward(MI);
    }
  }
  // Scalar loads can use a free accumulator and copy the result, allowing
  // BC/DE addresses. Word assembly keeps direct byte loads because routing
  // each constituent byte through A adds transfers without freeing the cursor.
  DenseMap<Register, unsigned> LoadCounts;
  SmallDenseSet<Register, 16> Advanced;
  SmallVector<MachineInstr *, 32> Loads;
  for (auto &MBB : MF) {
    LiveRegUnits Live(*ST.getRegisterInfo());
    Live.addLiveOuts(MBB);
    for (auto &MI : llvm::reverse(MBB)) {
      Live.stepBackward(MI);
      if (MI.getOpcode() == Z80::INC16r ||
          MI.getOpcode() == Z80::INCL16 ||
          (MI.getOpcode() == Z80::INC8r &&
           MI.getOperand(0).getSubReg() == Z80::sub_low))
        Advanced.insert(MI.getOperand(0).getReg());
      bool Post = MI.getOpcode() == Z80::LD8_POST16;
      unsigned PointerOp = Post ? 2 : 1;
      if ((MI.getOpcode() == Z80::LD8gp || Post) && !MI.isBundled() &&
          Live.available(Z80::A) && MI.getOperand(PointerOp).getReg().isVirtual() &&
          !MI.getOperand(PointerOp).getSubReg() &&
          MI.getOperand(0).getReg().isVirtual() &&
          !MI.getOperand(0).getSubReg()) {
        Register Value = MI.getOperand(0).getReg();
        if (llvm::any_of(MRI.reg_nodbg_instructions(Value),
                         [&](const MachineInstr &Use) {
              return Use.isCopy() && Use.getOperand(1).getReg() == Value &&
                     Use.getOperand(0).getSubReg();
            }))
          continue;
        Loads.push_back(&MI);
        Register Pointer = MI.getOperand(PointerOp).getReg();
        ++LoadCounts[Pointer];
        if (Post)
          Advanced.insert(Pointer);
      }
    }
  }
  // A copied cursor and a fused postincrement belong to the same access
  // stream. Include nearby whole-pair copies when choosing load forms so
  // fusion preserves the stream's register choices.
  DenseMap<Register, unsigned> StreamLoads;
  for (auto [Pointer, Count] : LoadCounts) {
    SmallDenseSet<Register, 8> Neighbors;
    Neighbors.insert(Pointer);
    unsigned Budget = 32;
    bool Steps = Advanced.contains(Pointer);
    for (const auto &MI : MRI.reg_nodbg_instructions(Pointer)) {
      if (!Budget--)
        break;
      if (!MI.isFullCopy() || MI.getOperand(1).isUndef())
        continue;
      Register Other = MI.getOperand(MI.getOperand(0).getReg() == Pointer ? 1 : 0)
                           .getReg();
      if (Other.isVirtual() && Neighbors.insert(Other).second) {
        Count += LoadCounts.lookup(Other);
        Steps |= Advanced.contains(Other);
      }
    }
    if (Steps)
      StreamLoads[Pointer] = Count;
  }
  // Include existing accumulator accesses in a contiguous stream, including
  // across a two-block loop's backedge. Conditional future reads cannot
  // justify the cost of rerouting an earlier load.
  SmallPtrSet<MachineInstr *, 32> ScalarLoads(Loads.begin(), Loads.end());
  SmallPtrSet<MachineInstr *, 32> MixedLoads;
  SmallPtrSet<MachineBasicBlock *, 16> StreamBlocks;
  for (auto *MI : Loads)
    StreamBlocks.insert(MI->getParent());
  for (auto &MBB : MF) {
    if (!StreamBlocks.contains(&MBB))
      continue;
    struct Stream {
      unsigned Count = 0;
      bool Advanced = false;
      SmallVector<MachineInstr *, 4> Loads;
    };
    SmallVector<Stream, 8> Streams;
    DenseMap<Register, unsigned> Cursors;
    auto GetStream = [&](Register R) {
      auto [It, New] = Cursors.try_emplace(R, Streams.size());
      if (New)
        Streams.emplace_back();
      return It->second;
    };
    auto *Pred = MBB.getSinglePredecessor();
    if (Pred == &MBB)
      Pred = nullptr;
    bool Cyclic = false;
    if (!Pred)
      for (auto *Succ : MBB.successors())
        if (Succ != &MBB && Succ->getSinglePredecessor() == &MBB &&
            Succ->succ_size() == 1 && *Succ->succ_begin() == &MBB) {
          Pred = Succ;
          Cyclic = true;
          break;
        }
    if (Pred && llvm::hasNItemsOrMore(*Pred, 65)) {
      Pred = nullptr;
      Cyclic = false;
    }
    for (auto *Part : {Pred, &MBB}) {
      if (!Part)
        continue;
      for (auto &MI : *Part) {
        unsigned Opc = MI.getOpcode();
        if (MI.isCall()) {
          if (!Cyclic)
            Cursors.clear();
          continue;
        }
        if (MI.isFullCopy() && MI.getOperand(0).getReg().isVirtual() &&
            MI.getOperand(1).getReg().isVirtual() &&
            !MI.getOperand(1).isUndef() &&
            Z80::R16RegClass.hasSubClassEq(
                MRI.getRegClass(MI.getOperand(0).getReg()))) {
          unsigned Index = GetStream(MI.getOperand(1).getReg());
          Cursors[MI.getOperand(0).getReg()] = Index;
          continue;
        }
        bool Post = Opc == Z80::LD8_POST16 || Opc == Z80::LD8A_POST16;
        if (ScalarLoads.contains(&MI) || Opc == Z80::LD8ap ||
            Opc == Z80::LD8A_POST16) {
          const auto &Pointer = MI.getOperand(Post ? 2 : 1);
          if (Pointer.getReg().isVirtual() && !Pointer.getSubReg()) {
            unsigned Index = GetStream(Pointer.getReg());
            auto &S = Streams[Index];
            ++S.Count;
            if (Part == &MBB && ScalarLoads.contains(&MI))
              S.Loads.push_back(&MI);
            if (Post) {
              Cursors[MI.getOperand(1).getReg()] = Index;
              S.Advanced = true;
              continue;
            }
          }
        }
        if (Opc == Z80::INC16r || Opc == Z80::INCL16 ||
            (Opc == Z80::INC8r &&
             MI.getOperand(0).getSubReg() == Z80::sub_low)) {
          Streams[GetStream(MI.getOperand(0).getReg())].Advanced = true;
          continue;
        }
        for (const auto &MO : MI.defs())
          if (MO.isReg() && MO.getReg().isVirtual())
            Cursors.erase(MO.getReg());
      }
    }
    for (const auto &S : Streams)
      if (S.Count >= 3 && S.Advanced)
        MixedLoads.insert(S.Loads.begin(), S.Loads.end());
  }
  SmallDenseSet<Register, 16> Widened;
  for (auto *MI : Loads) {
    bool Post = MI->getOpcode() == Z80::LD8_POST16;
    Register Pointer = MI->getOperand(Post ? 2 : 1).getReg();
    if (!ScalarStreamLoads ||
        (StreamLoads.lookup(Pointer) < 3 && !MixedLoads.contains(MI)))
      continue;
    auto &MBB = *MI->getParent();
    auto Load = BuildMI(MBB, MI, MI->getDebugLoc(),
                        TII->get(Post ? Z80::LD8A_POST16 : Z80::LD8ap));
    Load.addReg(Z80::A, RegState::Define | (Post ? RegState::EarlyClobber
                                                 : RegState::NoFlags));
    if (Post) {
      Load.add(MI->getOperand(1));
      Widened.insert(MI->getOperand(1).getReg());
    }
    Load.add(MI->getOperand(Post ? 2 : 1))
        .cloneMemRefs(*MI)
        .setMIFlags(MI->getFlags());
    auto Result = MI->getOperand(0);
    Result.setIsEarlyClobber(false);
    BuildMI(MBB, MI, MI->getDebugLoc(), TII->get(TargetOpcode::COPY))
        .add(Result)
        .addReg(Z80::A, RegState::Kill);
    MI->eraseFromParent();
    if (Pointer.isVirtual())
      Widened.insert(Pointer);
    changed = true;
  }
  for (Register Pointer : Widened)
    MRI.recomputeRegClass(Pointer);
  std::optional<MachineDominatorTree> Dominators;
  for (unsigned I = 0, E = MRI.getNumVirtRegs(); I != E; ++I) {
    Register R = Register::index2VirtReg(I);
    if (MRI.reg_nodbg_empty(R) ||
        !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(R)))
      continue;
    if (BankArguments.contains(R))
      changed |= splitBankArgumentByte(MF, R);
    bool Eligible = true, HasBankOperation = false, MemoryAddress = false;
    SmallVector<MachineOperand *, 2> ByteDefs;
    SmallVector<MachineOperand *, 2> ByteUses;
    bool WholeCopy = false;
    bool WholeDef = false;
    bool NeedsTerminalByte = false, DropsHighByte = false;
    bool GenericStore = false, AccumulatorStore = false;
    for (auto &MO : MRI.reg_nodbg_operands(R)) {
      const auto &MI = *MO.getParent();
      if (MI.isBundled()) {
        Eligible = false;
        break;
      }
      unsigned Opc = MI.getOpcode();
      if (MO.getSubReg()) {
        if ((Opc == Z80::INC8r || Opc == Z80::DEC8r) &&
            MO.getSubReg() == Z80::sub_low && MI.getOperand(0).getReg() == R &&
            MI.getOperand(1).getReg() == R &&
            MI.getOperand(0).getSubReg() == Z80::sub_low &&
            MI.getOperand(1).getSubReg() == Z80::sub_low &&
            !MI.getOperand(1).isUndef()) {
          DropsHighByte |= MI.getOperand(0).isUndef();
          NeedsTerminalByte |= !BankArguments.contains(R);
          HasBankOperation = true;
          continue;
        }
        if (MO.isDef() &&
            (MO.getSubReg() == Z80::sub_low ||
             MO.getSubReg() == Z80::sub_high) &&
            (MI.isCopy() || Opc == Z80::LD8ri || Opc == Z80::LD8r0) &&
            ByteDefs.size() < 2) {
          ByteDefs.push_back(&MO);
          continue;
        }
        if (MO.isUse() && MI.isCopy() &&
            (MO.getSubReg() == Z80::sub_low ||
             MO.getSubReg() == Z80::sub_high)) {
          ByteUses.push_back(&MO);
          continue;
        }
        Eligible = false;
        break;
      }
      WholeDef |= MO.isDef();
      if (MI.isCopy() || Opc == Z80::BANK_KNOWN16) {
        const auto &Other = MI.getOperand(MO.isDef() ? 1 : 0);
        Register CopyReg = Other.getReg();
        WholeCopy |= MO.isUse() && CopyReg.isVirtual();
        HasBankOperation |= CopyReg.isPhysical() &&
                            Z80::ALT16RegClass.contains(CopyReg);
        if (Other.getSubReg() ||
            (CopyReg.isPhysical()
                 ? !Z80::B16RegClass.contains(CopyReg)
                 : !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(CopyReg)))) {
          Eligible = false;
          break;
        }
      }
      bool CanUseAccumulator = Opc == Z80::LD8pg &&
                               AccumulatorStores.contains(&MI);
      GenericStore |= CanUseAccumulator;
      AccumulatorStore |= Opc == Z80::LD8pa;
      MemoryAddress |= Opc == Z80::LD8ap || Opc == Z80::LD8pa ||
                       Opc == Z80::LD8A_POST16 || CanUseAccumulator;
      HasBankOperation |= Opc == Z80::SETH16 ||
                          Opc == Z80::INCL16 || Opc == Z80::DECL16 ||
                          Opc == Z80::ADD16rr || Opc == Z80::INC16r ||
                          Opc == Z80::DEC16r || Opc == Z80::LD8ap ||
                          Opc == Z80::LD8pa || Opc == Z80::LD8A_POST16;
      // Fixed bank arguments already pay for residency. Address-specialized
      // leaves also expose local memory cursors so the allocator can price
      // their placement together with the resident address accesses.
      bool BankMemory =
          (BankArguments.contains(R) ||
           MF.getFunction().hasFnAttribute("z80-address-arguments") ||
           BankAccessBlocks.contains(MI.getParent())) &&
          (Opc == Z80::LD16rm || Opc == Z80::LD16mr || Opc == Z80::BIT8pb ||
           Opc == Z80::LD8pi);
      if (BankMemory && (Opc == Z80::BIT8pb || Opc == Z80::LD8pi))
        BankAddresses.insert(R);
      if (Opc != TargetOpcode::COPY && Opc != Z80::BANK_KNOWN16 &&
          Opc != Z80::LD16ri && !BankMemory && Opc != Z80::ADD16rr &&
          Opc != Z80::SETH16 && Opc != Z80::INCL16 &&
          Opc != Z80::DECL16 && Opc != Z80::INC16r &&
          Opc != Z80::DEC16r && Opc != Z80::LD8ap && Opc != Z80::LD8pa &&
          Opc != Z80::LD8A_POST16 && !CanUseAccumulator) {
        Eligible = false;
        break;
      }
    }
    // A final byte observation can share the last memory region's bank
    // activation because no later address use requires a transfer back.
    // Interleaved byte and address uses require primary-register constraints
    // because their costs are not modeled together.
    bool TerminalByte = false;
    if (MemoryAddress && ByteDefs.empty() && ByteUses.size() == 1) {
      auto *Read = ByteUses.front()->getParent();
      SmallPtrSet<const MachineInstr *, 32> Before;
      auto At = Read->getIterator();
      Before.insert(Read);
      for (unsigned Budget = 32; At != Read->getParent()->begin() && Budget--;)
        Before.insert(&*--At);
      TerminalByte = llvm::all_of(
          MRI.reg_nodbg_operands(R), [&](const MachineOperand &MO) {
            return Before.contains(MO.getParent());
          });
    }
    // Lane liveness may mark the high byte dead at the final low-byte
    // update. The bank instruction can preserve it when the pair was
    // defined as a word and only the low byte remains observable.
    if (DropsHighByte && (!WholeDef || !TerminalByte ||
                          ByteUses.front()->getSubReg() != Z80::sub_low))
      continue;
    // Widen mixed accumulator and ordinary stores together so existing
    // accumulator traffic can amortize scratch transfers. Cursors serving only
    // ordinary stores keep their direct-address placement choices.
    if ((GenericStore && !AccumulatorStore) ||
        (NeedsTerminalByte && !TerminalByte) || !Eligible ||
        (!HasBankOperation && !(WholeCopy && !ByteDefs.empty())) ||
        (ByteDefs.empty() && !ByteUses.empty() && MemoryAddress && !TerminalByte))
      continue;
    if (!ByteDefs.empty()) {
      if (WholeDef || ByteDefs.size() != 2 ||
          ByteDefs[0]->getSubReg() == ByteDefs[1]->getSubReg() ||
          ByteDefs[0]->getParent()->getParent() !=
              ByteDefs[1]->getParent()->getParent())
        continue;
      // Local constructions have little opportunity to recover the extra
      // transfer. Expose the choice for lifetimes extending beyond this
      // block, where calls and loops can otherwise force repeated spills.
      auto *DefBlock = ByteDefs[0]->getParent()->getParent();
      if (llvm::none_of(MRI.use_nodbg_operands(R), [&](const MachineOperand &MO) {
            return !MO.getSubReg() &&
                   MO.getParent()->getParent() != DefBlock;
          }))
        continue;
      if (!Dominators)
        Dominators.emplace(MF);
      if (Dominators->dominates(ByteDefs[1]->getParent(),
                                ByteDefs[0]->getParent()))
        std::swap(ByteDefs[0], ByteDefs[1]);
      auto *Last = ByteDefs[1]->getParent();
      if (!ByteDefs[0]->isUndef() || ByteDefs[1]->isUndef() ||
          llvm::any_of(MRI.use_nodbg_operands(R), [&](const MachineOperand &MO) {
            return !MO.getSubReg() &&
                   !Dominators->dominates(Last, MO.getParent());
          }))
        continue;
      // Byte assembly requires the primary bank, but that constraint ends
      // once both lanes are defined. Separate the construction from the
      // whole-pair lifetime so a long-lived address can reside in either
      // bank. The allocator can coalesce the copy when it stays primary.
      Register Built = MRI.createVirtualRegister(MRI.getRegClass(R));
      for (auto *MO : ByteDefs)
        MO->setReg(Built);
      for (auto *MO : ByteUses)
        MO->setReg(Built);
      BuildMI(*Last->getParent(), std::next(Last->getIterator()),
              Last->getDebugLoc(), TII->get(TargetOpcode::COPY), R)
          .addReg(Built);
      changed = true;
    }
    Bankable.insert(R);
  }
  // A tied update must admit the same bank on both sides. Propagate rejected
  // endpoints through the chain before widening any register class.
  auto UpdateOperand = [](const MachineInstr &MI) -> std::optional<unsigned> {
    switch (MI.getOpcode()) {
    case Z80::SETH16:
    case Z80::INCL16:
    case Z80::DECL16:
    case Z80::INC16r:
    case Z80::DEC16r:
      return 0;
    case Z80::LD8A_POST16:
      return 1;
    default:
      return std::nullopt;
    }
  };
  SmallVector<Register, 16> Rejected;
  auto Reject = [&](Register R) {
    if (Bankable.erase(R))
      Rejected.push_back(R);
  };
  for (auto &MBB : MF)
    for (auto &MI : MBB)
      if (auto Op = UpdateOperand(MI)) {
        Register Dst = MI.getOperand(*Op).getReg(),
                 Src = MI.getOperand(*Op + 1).getReg();
        if (!Bankable.contains(Dst) || !Bankable.contains(Src)) {
          Reject(Dst);
          Reject(Src);
        }
      }
  while (!Rejected.empty()) {
    Register R = Rejected.pop_back_val();
    for (const auto &MI : MRI.reg_nodbg_instructions(R))
      if (auto Op = UpdateOperand(MI)) {
        Reject(MI.getOperand(*Op).getReg());
        Reject(MI.getOperand(*Op + 1).getReg());
      }
  }
  // A value used only as the right input of primary-only adds would need
  // a saved scratch pair at every use. Retain its primary class so spilling
  // and rematerialization can provide the cheaper native input directly.
  SmallVector<Register, 16> PrimaryInputs;
  for (Register R : Bankable) {
    bool HasBankUse = false;
    for (const auto &MO : MRI.reg_nodbg_operands(R)) {
      const auto &MI = *MO.getParent();
      if (MI.getOpcode() == Z80::ADD16rr) {
        unsigned Op = &MO - &MI.getOperand(0);
        HasBankUse |= Op != 2 || Bankable.contains(MI.getOperand(0).getReg());
      } else if (MI.isCopy()) {
        HasBankUse |= MO.isUse() &&
                      (Bankable.contains(MI.getOperand(0).getReg()) ||
                       Z80::ALT16RegClass.contains(MI.getOperand(0).getReg()));
      } else if (MI.getOpcode() != Z80::LD16ri)
        HasBankUse = true;
    }
    if (!HasBankUse)
      PrimaryInputs.push_back(R);
  }
  for (Register R : PrimaryInputs)
    Bankable.erase(R);

  // Adjacent observations of both lanes share one primary pair. Otherwise
  // an alternate assignment would preserve A and exchange banks separately
  // for each byte. Keep isolated byte observations direct so they do not
  // extend a primary pair's lifetime.
  for (auto &MBB : MF)
    for (auto I = MBB.begin(), E = MBB.end(); I != E; ++I) {
      if (!I->isCopy() || !I->getOperand(1).getSubReg())
        continue;
      Register R = I->getOperand(1).getReg();
      if (!Bankable.contains(R))
        continue;
      auto Next = std::next(I);
      while (Next != E && Next->isDebugInstr())
        ++Next;
      if (Next == E || !Next->isCopy() || Next->getOperand(1).getReg() != R ||
          !Next->getOperand(1).getSubReg() ||
          Next->getOperand(1).getSubReg() == I->getOperand(1).getSubReg())
        continue;
      Register Pair = MRI.createVirtualRegister(&Z80::R16RegClass);
      BuildMI(MBB, I, I->getDebugLoc(), TII->get(TargetOpcode::COPY), Pair)
          .addReg(R);
      I->getOperand(1).setReg(Pair);
      I->getOperand(1).setIsKill(false);
      Next->getOperand(1).setReg(Pair);
      Next->getOperand(1).setIsKill(false);
      I = Next;
      changed = true;
    }

  for (Register R : Bankable)
    MRI.setRegClass(R, BankAddresses.contains(R) ? &Z80::BA16RegClass
                                                 : &Z80::B16RegClass);
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      unsigned Opc = MI.getOpcode(), NewOpc = 0, Op = 0;
      if (Opc == Z80::ADD16rr) {
        if (Bankable.contains(MI.getOperand(0).getReg()) ||
            Bankable.contains(MI.getOperand(1).getReg()) ||
            Bankable.contains(MI.getOperand(2).getReg())) {
          MI.setDesc(TII->get(Z80::BANK_ADD16));
          Register Src = MI.getOperand(2).getReg();
          if (Src.isVirtual())
            MRI.constrainRegClass(Src, &Z80::BO16RegClass);
          changed = true;
        }
        continue;
      }
      switch (Opc) {
      case Z80::BIT8pb:
        NewOpc = Z80::BANK_BIT8pb;
        break;
      case Z80::LD8pi:
        NewOpc = Z80::BANK_LD8pi;
        break;
      case Z80::LD16rm:
        NewOpc = Z80::BANK_LD16rm;
        break;
      case Z80::LD16mr:
        NewOpc = Z80::BANK_LD16mr;
        Op = 1;
        break;
      case Z80::INC8r:
      case Z80::DEC8r:
        if (Bankable.contains(MI.getOperand(0).getReg())) {
          MI.setDesc(TII->get(Opc == Z80::INC8r ? Z80::BANK_INCL16
                                              : Z80::BANK_DECL16));
          MI.getOperand(0).setIsUndef(false);
          MI.getOperand(0).setSubReg(0);
          MI.getOperand(1).setSubReg(0);
          changed = true;
        }
        continue;
      case Z80::LD8pg:
        if (Bankable.contains(MI.getOperand(0).getReg())) {
          // The accumulator scratch is dead here. Keep the byte store
          // generic until placement chooses whether that scratch is needed.
          NewOpc = Z80::BANK_LD8pg;
        }
        break;
      case Z80::LD16ri:
        NewOpc = Z80::BANK_LD16ri;
        break;
      case Z80::SETH16:
        NewOpc = Z80::BANK_SETH16;
        break;
      case Z80::INCL16:
        NewOpc = Z80::BANK_INCL16;
        break;
      case Z80::DECL16:
        NewOpc = Z80::BANK_DECL16;
        break;
      case Z80::INC16r:
        NewOpc = Z80::BANK_INC16;
        break;
      case Z80::DEC16r:
        NewOpc = Z80::BANK_DEC16;
        break;
      case Z80::LD8ap:
        NewOpc = Z80::BANK_LD8ap;
        Op = 1;
        break;
      case Z80::LD8A_POST16:
        NewOpc = Z80::BANK_LD8A_POST16;
        Op = 1;
        break;
      case Z80::LD8pa:
        NewOpc = Z80::BANK_LD8pa;
        break;
      }
      if (NewOpc && Bankable.contains(MI.getOperand(Op).getReg())) {
        MI.setDesc(TII->get(NewOpc));
        if (NewOpc == Z80::BANK_LD8pg)
          MI.addOperand(
              MF, MachineOperand::CreateReg(Z80::A, true, true, false, true));
        changed = true;
      }
    }
  return changed;
}

/// Reuse an invariant bank argument after a call that preserves its register.
/// The returned reaching definition ends the fixed argument overlap while
/// preserving the same constant on every path through the function.
static bool retainBankConstants(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.useAlternateRegs() || !ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  SmallDenseMap<Register, int64_t, 16> Constants;
  for (const auto &MBB : MF)
    for (const auto &MI : MBB) {
      unsigned Opc = MI.getOpcode();
      if (Opc != Z80::BANK_LD16ri && Opc != Z80::BANK_KNOWN16)
        continue;
      Register R = MI.getOperand(0).getReg();
      const auto &Imm = MI.getOperand(Opc == Z80::BANK_KNOWN16 ? 2 : 1);
      if (R.isVirtual() && MRI.hasOneDef(R) && Imm.isImm())
        Constants.try_emplace(R, Imm.getImm());
    }
  if (Constants.empty())
    return false;
  bool Changed = false;
  for (auto &MBB : MF)
    for (auto &Call : MBB) {
      if (!Call.isCall() || Call.isTerminator() || Call.isBundled() ||
          MBB.hasEHPadSuccessor() ||
          llvm::none_of(Call.operands(), [](const MachineOperand &MO) {
            return MO.isRegMask();
          }))
        continue;
      for (auto &Arg : Call.operands()) {
        if (!Arg.isReg() || !Arg.isUse() || Arg.isUndef() ||
            !Z80::ALT16RegClass.contains(Arg.getReg()) ||
            Call.modifiesRegister(Arg.getReg(), &TRI))
          continue;
        Register P = Arg.getReg();
        auto It = Call.getIterator();
        unsigned Budget = 16;
        SmallDenseSet<Register, 8> Modified;
        while (It != MBB.begin() && Budget--) {
          auto &MI = *--It;
          if (MI.isFullCopy() && MI.getOperand(0).getReg() == P) {
            Register R = MI.getOperand(1).getReg();
            auto Known = Constants.find(R);
            if (Known != Constants.end() && !MI.getOperand(1).isUndef() &&
                !Modified.contains(R)) {
              BuildMI(MBB, std::next(Call.getIterator()), Call.getDebugLoc(),
                      TII.get(Z80::BANK_KNOWN16), R)
                  .addReg(P)
                  .addImm(Known->second);
              MRI.clearKillFlags(R);
              Arg.setIsKill(false);
              MRI.leaveSSA();
              Changed = true;
            }
            break;
          }
          if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
              MI.modifiesRegister(P, &TRI))
            break;
          for (const auto &Def : MI.defs())
            if (Def.isReg())
              Modified.insert(Def.getReg());
        }
      }
    }
  return Changed;
}

/// Price a leaf's bank operations as one activation across its control flow.
/// Every word operand must admit alternate placement, and byte temporaries
/// must be accumulator copies. Interrupt-control instructions and empty memory
/// barriers retain their positions. Calls, stack accesses and primary operands
/// retain the ordinary regional allocation costs.
static void identifySingleBankRegion(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.useAlternateRegs() || !ST.is16Bit() || ST.hasEZ80Ops() ||
      MF.getFunction().hasFnAttribute(Attribute::Naked) ||
      MF.getFunction().getCallingConv() == CallingConv::PreserveAll)
    return;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  SmallDenseSet<Register, 4> Accumulators;
  bool HasBank = false;
  for (const auto &MBB : MF)
    for (const auto &MI : MBB) {
      unsigned Opc = MI.getOpcode();
      bool Bank = Opc == Z80::BANK_BIT8pb || Opc == Z80::BANK_LD8pi ||
                  Opc == Z80::BANK_LD8ap || Opc == Z80::BANK_LD8pa ||
                  Opc == Z80::BANK_INCL16 || Opc == Z80::BANK_DECL16 ||
                  Opc == Z80::BANK_INC16 || Opc == Z80::BANK_DEC16 ||
                  Opc == Z80::BANK_SETH16 ||
                  Opc == Z80::BANK_LD16ri || Opc == Z80::BANK_KNOWN16 ||
                  Opc == Z80::BANK_LD8A_POST16 || Opc == Z80::BANK_LD16rm ||
                  Opc == Z80::BANK_LD16mr;
      bool Boundary =
          Opc == Z80::DI || Opc == Z80::EI ||
          (MI.isInlineAsm() && !MI.getOperand(0).getSymbolName()[0]);
      HasBank |= Bank;
      if (!Bank && !Boundary && !MI.isCopy() && Opc != Z80::LD8am &&
          Opc != Z80::LD8ma && Opc != Z80::JQ && Opc != Z80::JQCC &&
          Opc != Z80::RET16 && !MI.isDebugInstr())
        return;
      for (const auto &MO : MI.operands()) {
        if (!MO.isReg() || !MO.getReg())
          continue;
        Register R = MO.getReg();
        if (MO.getSubReg()) {
          if (!MI.isCopy() || MO.isDef() ||
              MI.getOperand(0).getReg() != Z80::A || !R.isVirtual() ||
              (MO.getSubReg() != Z80::sub_low &&
               MO.getSubReg() != Z80::sub_high) ||
              !TRI.getCommonSubClass(MRI.getRegClass(R), &Z80::ALT16RegClass))
            return;
          continue;
        }
        if (R.isVirtual()) {
          const auto *RC = MRI.getRegClass(R);
          if (TRI.getCommonSubClass(RC, &Z80::ALT16RegClass))
            continue;
          if (!MI.isCopy())
            return;
          const auto &Other = MI.getOperand(MO.isDef() ? 1 : 0);
          if (Other.getReg() != Z80::A || Other.getSubReg())
            return;
          Accumulators.insert(R);
        } else if (R != Z80::A && R != Z80::F && R != Z80::SPS &&
                   !Z80::ALT16RegClass.contains(R))
          return;
      }
    }
  if (!HasBank)
    return;
  for (Register R : Accumulators)
    MRI.constrainRegClass(R, &Z80::A8RegClass);
  MF.getInfo<Z80MachineFunctionInfo>()->setHasSingleBankRegion();
}

/// Widen low-byte copies whose high bytes agree on every incoming path.
/// Return whether any copies changed.
static bool completeLowByteCopies(MachineFunction &MF) {
  if (!CompleteLowCopies)
    return false;
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  bool Changed = false;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (!MI.isCopy() || MI.getNumOperands() != 2 || MI.isBundled() ||
          MI.getOperand(0).getSubReg() != Z80::sub_low ||
          MI.getOperand(1).getSubReg() != Z80::sub_low ||
          MI.getOperand(0).isUndef() || MI.getOperand(1).isUndef())
        continue;
      Register Dst = MI.getOperand(0).getReg(), Src = MI.getOperand(1).getReg();
      if (!Dst.isVirtual() || !Src.isVirtual() || Dst == Src ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Dst)) ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Src)))
        continue;
      SmallPtrSet<MachineBasicBlock *, 16> Seen;
      unsigned Budget = 256;
      auto Equal = [&](auto &&Self, MachineBasicBlock &BB,
                       MachineBasicBlock::instr_iterator End) -> bool {
        while (End != BB.instr_begin()) {
          if (!Budget--)
            return false;
          auto &Def = *--End;
          if (Def.isBundled())
            return false;
          bool ChangesHigh = false;
          for (auto &MO : Def.defs()) {
            if (!MO.isReg() || (MO.getReg() != Dst && MO.getReg() != Src))
              continue;
            if (MO.getSubReg() == Z80::sub_low && !MO.isUndef())
              continue;
            if ((Def.getOpcode() == Z80::INCL16 ||
                 Def.getOpcode() == Z80::DECL16) &&
                Def.getOperand(1).getReg() == MO.getReg() &&
                !Def.getOperand(1).isUndef())
              continue;
            ChangesHigh = true;
          }
          if (!ChangesHigh)
            continue;
          return Def.isCopy() && Def.getNumOperands() == 2 &&
                 !Def.getOperand(1).isUndef() &&
                 ((Def.getOperand(0).getReg() == Dst &&
                   Def.getOperand(1).getReg() == Src) ||
                  (Def.getOperand(0).getReg() == Src &&
                   Def.getOperand(1).getReg() == Dst)) &&
                 Def.getOperand(0).getSubReg() ==
                     Def.getOperand(1).getSubReg() &&
                 (!Def.getOperand(0).getSubReg() ||
                  Def.getOperand(0).getSubReg() == Z80::sub_high);
        }
        if (BB.pred_empty())
          return false;
        for (auto *Pred : BB.predecessors()) {
          // Each entry must establish equality, which the cycle then
          // preserves.
          if (!Seen.insert(Pred).second)
            continue;
          if (Seen.size() > 32 || !Self(Self, *Pred, Pred->instr_end()))
            return false;
        }
        return true;
      };
      if (!Equal(Equal, MBB, MI.getIterator()))
        continue;
      MI.getOperand(0).setSubReg(0);
      // A dead low byte does not imply a dead high byte.
      MI.getOperand(0).setIsDead(false);
      MI.getOperand(1).setSubReg(0);
      MRI.clearKillFlags(Src);
      Changed = true;
    }
  return Changed;
}

/// Reuse cursor pairs equated on every incoming edge, delaying updates past
/// reads of the entry value. Return whether any uses changed.
static bool reuseIncomingCursorCopies(MachineFunction &MF) {
  if (!ReuseIncomingCopies)
    return false;
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *ST.getRegisterInfo();
  auto SameOnEdge = [&](MachineBasicBlock *Pred, Register A, Register B) {
    unsigned Budget = 32;
    for (auto &MI : llvm::reverse(*Pred)) {
      if (!Budget-- || MI.isBundled())
        break;
      if (MI.modifiesRegister(A, &TRI) || MI.modifiesRegister(B, &TRI))
        return MI.isFullCopy() && MI.getNumOperands() == 2 &&
               !MI.getOperand(1).isUndef() &&
               ((MI.getOperand(0).getReg() == A &&
                 MI.getOperand(1).getReg() == B) ||
                (MI.getOperand(0).getReg() == B &&
                 MI.getOperand(1).getReg() == A));
    }
    return false;
  };
  bool Changed = false;
  for (auto &MBB : MF) {
    if (MBB.pred_size() < 2 || MBB.pred_size() > 4)
      continue;
    SmallSet<Register, 32> Defined;
    unsigned Prefix = 64;
    for (auto &Step : llvm::make_early_inc_range(MBB)) {
      if (!Prefix--)
        break;
      unsigned Opc = Step.getOpcode();
      bool Candidate = Opc == Z80::INC16r || Opc == Z80::DEC16r ||
                       Opc == Z80::INCL16 || Opc == Z80::DECL16;
      Register R = Candidate ? Step.getOperand(0).getReg() : Register();
      bool First = R && !Defined.contains(R);
      for (auto &MO : Step.operands())
        if (MO.isReg() && MO.isDef() && MO.getReg().isVirtual())
          Defined.insert(MO.getReg());
      if (!Candidate || !First || !R.isVirtual() || Step.isBundled() ||
          Step.getOperand(1).getReg() != R ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(R)))
        continue;
      bool Flags = Step.modifiesRegister(Z80::F, &TRI);
      if (Flags && !Step.registerDefIsDead(Z80::F, &TRI))
        continue;
      SmallSet<Register, 8> Choices;
      auto End = std::next(Step.getIterator());
      unsigned Budget = 24;
      for (; End != MBB.end() && Budget--; ++End) {
        if (End->isCall() || End->isInlineAsm() || End->isBundled() ||
            End->isTerminator() || End->readsRegister(R, &TRI) ||
            End->modifiesRegister(R, &TRI) ||
            (Flags && (End->readsRegister(Z80::F, &TRI) ||
                       (End->modifiesRegister(Z80::F, &TRI) &&
                        !End->registerDefIsDead(Z80::F, &TRI)))))
          break;
      }
      for (auto It = MBB.instr_begin(); It != End; ++It)
        for (auto &MO : It->operands())
          if (MO.isReg() && MO.isUse() && !MO.isUndef() &&
              MO.getReg().isVirtual() && MO.getReg() != R &&
              !Defined.contains(MO.getReg()) && Choices.size() < 8 &&
              Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(MO.getReg())))
            Choices.insert(MO.getReg());
      for (Register S : Choices) {
        if (!llvm::all_of(MBB.predecessors(), [&](auto *Pred) {
              return SameOnEdge(Pred, R, S);
            }))
          continue;
        auto Last = Step.getIterator();
        bool AfterStep = false, Valid = true;
        for (auto It = MBB.instr_begin(); It != End; ++It) {
          if (It->modifiesRegister(S, &TRI)) {
            Valid = false;
            break;
          }
          AfterStep |= &*It == &Step;
          if (AfterStep && It->readsRegister(S, &TRI))
            Last = It;
        }
        if (!Valid)
          continue;
        auto *Common = TRI.getCommonSubClass(MRI.getRegClass(R),
                                             MRI.getRegClass(S));
        if (!Common)
          continue;
        MRI.setRegClass(R, Common);
        for (auto It = MBB.instr_begin(); It != End; ++It)
          for (auto &MO : It->operands())
            if (MO.isReg() && MO.isUse() && MO.getReg() == S) {
              MO.setReg(R);
              MO.setIsKill(false);
            }
        if (Last != Step.getIterator())
          MBB.splice(std::next(Last), &MBB, Step.getIterator());
        MRI.clearKillFlags(R);
        MRI.clearKillFlags(S);
        Changed = true;
        break;
      }
    }
  }
  return Changed;
}

/// Delay copied cursor updates past nearby reads of the source, preserving
/// register and flag dependencies. Return whether any updates moved.
static bool delayCopiedPairSteps(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *ST.getRegisterInfo();
  bool Changed = false;
  SmallSet<Register, 16> ChangedRegisters;
  SmallVector<MachineInstr *, 16> Remove;
  for (auto &MBB : MF)
    for (auto &MI : llvm::make_early_inc_range(MBB)) {
      if (!MI.isFullCopy() || MI.getNumOperands() != 2 || MI.isBundled())
        continue;
      Register Dst = MI.getOperand(0).getReg(), Src = MI.getOperand(1).getReg();
      if (!Dst.isVirtual() || !Src.isVirtual() || Dst == Src ||
          MI.getOperand(1).isUndef() ||
          (!Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Dst)) &&
           MRI.getRegClass(Dst) != &Z80::B16RegClass))
        continue;
      auto Step = std::next(MI.getIterator());
      if (Step == MBB.end() || Step->getNumExplicitOperands() != 2 ||
          Step->isBundled() ||
          (Step->getOpcode() != Z80::INC16r &&
           Step->getOpcode() != Z80::DEC16r &&
           Step->getOpcode() != Z80::INCL16 &&
           Step->getOpcode() != Z80::DECL16 &&
           Step->getOpcode() != Z80::BANK_INC16 &&
           Step->getOpcode() != Z80::BANK_DEC16 &&
           Step->getOpcode() != Z80::BANK_INCL16 &&
           Step->getOpcode() != Z80::BANK_DECL16) ||
          Step->getOperand(0).getReg() != Dst ||
          Step->getOperand(1).getReg() != Dst)
        continue;
      bool SetsFlags = Step->modifiesRegister(Z80::F, &TRI);
      if (SetsFlags && !Step->registerDefIsDead(Z80::F, &TRI))
        continue;
      auto End = std::next(Step), Last = End;
      bool Found = false;
      unsigned Budget = 24;
      for (; End != MBB.end() && Budget--; ++End) {
        if (End->isCall() || End->isInlineAsm() || End->isBundled() ||
            End->isTerminator() || End->readsRegister(Dst, &TRI) ||
            End->modifiesRegister(Dst, &TRI) ||
            End->modifiesRegister(Src, &TRI) ||
            (SetsFlags && (End->readsRegister(Z80::F, &TRI) ||
                          (End->modifiesRegister(Z80::F, &TRI) &&
                           !End->registerDefIsDead(Z80::F, &TRI)))))
          break;
        if (End->readsRegister(Src, &TRI)) {
          Last = End;
          Found = true;
        }
      }
      if (!Found) {
        if (SetsFlags || End == MBB.end() || !End->isTerminator() ||
            MBB.succ_size() != 2 || MBB.hasEHPadSuccessor() ||
            llvm::any_of(make_range(End, MBB.instr_end()), [&](const auto &Term) {
              return (!Term.isTerminator() && !Term.isDebugInstr()) ||
                     Term.readsRegister(Src, &TRI) ||
                     Term.modifiesRegister(Src, &TRI) ||
                     Term.readsRegister(Dst, &TRI) ||
                     Term.modifiesRegister(Dst, &TRI);
            }))
          continue;
        SmallVector<MachineInstr *, 2> After;
        for (auto *Succ : MBB.successors()) {
          if (Succ->pred_size() != 1)
            break;
          MachineInstr *Read = nullptr;
          unsigned Scan = 24;
          for (auto &Use : *Succ) {
            if (!Scan-- || Use.isCall() || Use.isInlineAsm() ||
                Use.isBundled() || Use.isTerminator() ||
                Use.modifiesRegister(Src, &TRI) ||
                Use.readsRegister(Dst, &TRI) ||
                Use.modifiesRegister(Dst, &TRI))
              break;
            if (Use.readsRegister(Src, &TRI))
              Read = &Use;
          }
          if (!Read)
            break;
          After.push_back(Read);
        }
        if (After.size() != 2)
          continue;
        for (auto *Read : After) {
          auto *Succ = Read->getParent();
          auto At = std::next(Read->getIterator());
          Succ->insert(At, MF.CloneMachineInstr(&MI));
          Succ->insert(At, MF.CloneMachineInstr(&*Step));
        }
        Remove.push_back(&MI);
        Remove.push_back(&*Step);
        ChangedRegisters.insert(Src);
        ChangedRegisters.insert(Dst);
        MRI.leaveSSA();
        Changed = true;
        continue;
      }
      auto Insert = std::next(Last);
      MBB.splice(Insert, &MBB, MI.getIterator(), std::next(Step));
      ChangedRegisters.insert(Src);
      ChangedRegisters.insert(Dst);
      Changed = true;
    }
  for (auto *MI : Remove)
    MI->eraseFromParent();
  for (Register R : ChangedRegisters)
    MRI.clearKillFlags(R);
  return Changed;
}

/// Separate sparse indexed accesses from cursors with broader uses in other
/// blocks. Widen the remaining range when every operand permits a primary
/// pair. Return true if constraints were separated. Tied accesses keep their
/// original ranges.
static bool isolateIndexedOperands(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  bool Changed = false;
  for (unsigned N = 0, E = MRI.getNumVirtRegs(); N != E; ++N) {
    Register R = Register::index2VirtReg(N);
    if (MRI.getRegClass(R) != &Z80::I16RegClass || MRI.reg_nodbg_empty(R))
      continue;
    SmallVector<MachineOperand *, 4> Indexed;
    const TargetRegisterClass *Wider = &Z80::R16RegClass;
    SmallPtrSet<MachineBasicBlock *, 4> Blocks;
    unsigned Other = 0, PrimaryAccesses = 0, FixedIndexCopies = 0, Budget = 128;
    bool Legal = true;
    for (auto &MO : MRI.reg_nodbg_operands(R)) {
      auto &MI = *MO.getParent();
      if (!Budget-- || MI.isBundled()) {
        Legal = false;
        break;
      }
      unsigned Op = &MO - &MI.getOperand(0);
      auto *Constraint =
          MI.getRegClassConstraintEffect(Op, &Z80::R16RegClass, &TII, &TRI);
      if (Constraint && Z80::I16RegClass.hasSubClassEq(Constraint) &&
          MO.isUse() && !MO.isTied() && !MO.getSubReg() &&
          MI.mayLoadOrStore()) {
        Indexed.push_back(&MO);
        continue;
      }
      Wider = MI.getRegClassConstraintEffect(Op, Wider, &TII, &TRI);
      if (!Wider || !TRI.getCommonSubClass(Wider, &Z80::G16RegClass)) {
        Legal = false;
        break;
      }
      Other += MO.isUse();
      PrimaryAccesses += MO.isUse() && MI.mayLoadOrStore();
      FixedIndexCopies += MO.isUse() && MI.isFullCopy() &&
                          Z80::I16RegClass.contains(MI.getOperand(0).getReg());
      Blocks.insert(MI.getParent());
    }
    // Primary memory accesses can repay local index transfers. Fixed index
    // arguments also require transfers, so include their cost when estimating
    // the saving for a hot loop.
    if (!Legal || Indexed.empty() || Indexed.size() > 4 || Other < 4 ||
        Blocks.size() < 2 ||
        PrimaryAccesses <= Indexed.size() + FixedIndexCopies)
      continue;
    for (auto *MO : Indexed) {
      auto &MI = *MO->getParent();
      Register Local = MRI.createVirtualRegister(&Z80::I16RegClass);
      BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
              TII.get(TargetOpcode::COPY), Local)
          .addReg(R);
      MO->setReg(Local);
    }
    MRI.setRegClass(R, Wider);
    MRI.clearKillFlags(R);
    Changed = true;
  }
  return Changed;
}

/// Update copied byte cursors in their address-pair lane within a local group.
/// The final byte is published before a call, another definition or an escaping
/// use. Complete chains keep just their initial byte-to-pair copy.
static bool coalesceCursorUpdates(MachineFunction &MF) {
  if (!MF.getSubtarget<Z80Subtarget>().is16Bit())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  bool Changed = false;
  for (auto &MBB : MF) {
    DenseMap<const MachineInstr *, unsigned> Positions;
    for (auto &First : MBB) {
      if (!First.isCopy() || First.isBundled() || First.getNumOperands() != 2)
        continue;
      const auto &Dst = First.getOperand(0);
      const auto &Src = First.getOperand(1);
      bool Extract = !Dst.getSubReg() && Src.getSubReg();
      Register Pair = Extract ? Src.getReg() : Dst.getReg();
      Register Byte = Extract ? Dst.getReg() : Src.getReg();
      unsigned Sub = Extract ? Src.getSubReg() : Dst.getSubReg();
      if (!Pair.isVirtual() || !Byte.isVirtual() ||
          (!Extract && Src.getSubReg()) ||
          Src.isUndef() || (Sub != Z80::sub_low && Sub != Z80::sub_high) ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Pair)) ||
          !Z80::R8RegClass.hasSubClassEq(MRI.getRegClass(Byte)) ||
          !llvm::hasNItemsOrMore(MRI.def_operands(Byte), 3))
        continue;
      SmallVector<MachineInstr *, 8> Updates, Copies;
      auto It = std::next(First.getIterator());
      unsigned Budget = 128;
      for (; It != MBB.end() && Budget--; ++It) {
        auto &MI = *It;
        if (MI.isDebugInstr())
          continue;
        if (MI.isCall() || MI.isInlineAsm() || MI.isTerminator() ||
            MI.isBundled())
          break;
        bool Boundary = false, UsesByte = false;
        for (const auto &MO : MI.operands()) {
          Boundary |=
              MO.isRegMask() ||
              (MO.isReg() && MO.getReg() == Pair && MO.isDef() &&
               (!MO.getSubReg() || MO.getSubReg() == Sub || MO.isUndef()));
          UsesByte |= MO.isReg() && MO.getReg() == Byte;
        }
        if (Boundary)
          break;
        if (!UsesByte)
          continue;
        if ((MI.getOpcode() != Z80::INC8r && MI.getOpcode() != Z80::DEC8r) ||
            MI.getOperand(0).getReg() != Byte ||
            MI.getOperand(1).getReg() != Byte || MI.getOperand(1).isUndef())
          break;
        auto Next = std::next(It);
        unsigned Distance = 16;
        while (Next != MBB.end() && Distance--) {
          if (Next->isDebugInstr()) {
            ++Next;
            continue;
          }
          if (Next->isCopy() && Next->getOperand(0).getReg() == Pair &&
              Next->getOperand(0).getSubReg() == Sub)
            break;
          // Delay a dead-flag update until its copy. An intervening load
          // must still observe the old address, while unrelated dead flag
          // definitions may remain in place.
          const auto *TRI = MF.getSubtarget().getRegisterInfo();
          if (!MI.registerDefIsDead(Z80::F, TRI) || Next->isCall() ||
              Next->isInlineAsm() || Next->isTerminator() || Next->isBundled() ||
              Next->readsRegister(Z80::F, TRI) ||
              (Next->modifiesRegister(Z80::F, TRI) &&
               !Next->registerDefIsDead(Z80::F, TRI)) ||
              llvm::any_of(Next->operands(), [&](const MachineOperand &MO) {
                return MO.isRegMask() ||
                       (MO.isReg() &&
                        (MO.getReg() == Byte ||
                         (MO.getReg() == Pair && MO.isDef() &&
                          (!MO.getSubReg() || MO.getSubReg() == Sub ||
                           MO.isUndef()))));
              }))
            break;
          ++Next;
        }
        if (Next == MBB.end() || !Next->isCopy() || Next->isBundled() ||
            Next->getNumOperands() != 2 ||
            Next->getOperand(0).getReg() != Pair ||
            Next->getOperand(0).getSubReg() != Sub ||
            Next->getOperand(0).isUndef() ||
            Next->getOperand(1).getReg() != Byte ||
            Next->getOperand(1).getSubReg() || Next->getOperand(1).isUndef())
          break;
        Updates.push_back(&MI);
        Copies.push_back(&*Next);
        It = Next;
      }
      if (Updates.size() < 2)
        continue;
      if (Positions.empty()) {
        unsigned Position = 0;
        for (const auto &MI : MBB)
          Positions[&MI] = Position++;
      }
      // The pair equals the byte at entry and after each matched update.
      // Publish it before the next observer when later uses need the byte,
      // allowing independent register choices across calls.
      for (auto [MI, Copy] : llvm::zip(Updates, Copies)) {
        MBB.splice(Copy->getIterator(), &MBB, MI->getIterator());
        for (unsigned Op : {0u, 1u}) {
          auto &MO = MI->getOperand(Op);
          MO.setReg(Pair);
          MO.setSubReg(Sub);
          if (MO.isDef()) {
            MO.setIsUndef(false);
            MO.setIsDead(false);
          } else
            MO.setIsKill(false);
        }
      }
      for (auto *MI : Copies)
        MI->eraseFromParent();
      First.getOperand(0).setIsDead(false);
      bool Escapes = llvm::any_of(
          MRI.use_nodbg_instructions(Byte), [&](const MachineInstr &MI) {
            return MI.getParent() != &MBB ||
                   Positions.lookup(&MI) > Positions.lookup(&First);
          });
      if (Escapes)
        BuildMI(MBB, It, First.getDebugLoc(), TII.get(TargetOpcode::COPY), Byte)
            .addReg(Pair, RegState::NoFlags, Sub);
      MRI.markUsesInDebugValueAsUndef(Byte);
      MRI.clearKillFlags(Pair);
      Changed = true;
    }
  }
  return Changed;
}

/// Copy only the observed byte when the other lane is overwritten locally.
/// A whole-word use or a use of the old lane ends the bounded search.
static bool trimOverwrittenCopyLanes(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *ST.getRegisterInfo();
  bool Changed = false;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (!MI.isCopy() || MI.isBundled() || MI.getOperand(0).getSubReg() ||
          MI.getOperand(1).getSubReg() || MI.getOperand(1).isUndef())
        continue;
      Register Dst = MI.getOperand(0).getReg();
      Register Src = MI.getOperand(1).getReg();
      if (!Dst.isVirtual() ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Dst)) ||
          (Src.isPhysical() ? !Z80::R16RegClass.contains(Src)
                            : !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(Src))))
        continue;
      for (unsigned DeadSub : {Z80::sub_high, Z80::sub_low}) {
        bool Overwritten = false, Observed = false;
        unsigned Remaining = 32;
        for (auto It = std::next(MI.getIterator());
             It != MBB.end() && Remaining--; ++It) {
          if (It->isDebugInstr())
            continue;
          if (It->isBundled() || It->isInlineAsm())
            break;
          for (const auto &MO : It->operands()) {
            if (!MO.isReg() || MO.getReg() != Dst)
              continue;
            if (MO.isUse() && !MO.isUndef() &&
                (!MO.getSubReg() || MO.getSubReg() == DeadSub))
              Observed = true;
            if (MO.isDef() && MO.getSubReg() == DeadSub)
              Overwritten = true;
            if (MO.isDef() && !MO.getSubReg())
              Observed = true;
          }
          if (Overwritten || Observed)
            break;
        }
        if (!Overwritten || Observed)
          continue;
        unsigned LiveSub = DeadSub == Z80::sub_high ? Z80::sub_low : Z80::sub_high;
        MI.getOperand(0).setSubReg(LiveSub);
        MI.getOperand(0).setIsUndef(true);
        if (Src.isPhysical())
          MI.getOperand(1).setReg(TRI.getSubReg(Src, LiveSub));
        else
          MI.getOperand(1).setSubReg(LiveSub);
        Changed = true;
        break;
      }
    }
  return Changed;
}

/// Return whether a whole-word use may observe this lane definition.
/// Exhausting the bounded search conservatively counts as an observation.
static bool hasFollowingWordUse(const MachineInstr &Def, Register R, unsigned Sub) {
  SmallVector<std::pair<const MachineBasicBlock *,
                        MachineBasicBlock::const_instr_iterator>, 8> Work;
  SmallPtrSet<const MachineBasicBlock *, 16> Seen;
  Work.emplace_back(Def.getParent(), std::next(Def.getIterator()));
  unsigned Budget = 256;
  while (!Work.empty()) {
    auto [MBB, It] = Work.pop_back_val();
    bool Overwritten = false;
    for (; It != MBB->instr_end(); ++It) {
      if (!Budget--)
        return true;
      for (const auto &MO : It->operands()) {
        if (!MO.isReg() || MO.getReg() != R)
          continue;
        if (MO.isUse() && !MO.getSubReg() && !MO.isUndef())
          return true;
        Overwritten |= MO.isDef() &&
                       (!MO.getSubReg() || MO.getSubReg() == Sub);
      }
      if (Overwritten)
        break;
    }
    if (Overwritten)
      continue;
    for (auto *Succ : MBB->successors())
      if (Seen.insert(Succ).second) {
        if (Seen.size() > 16)
          return true;
        Work.emplace_back(Succ, Succ->instr_begin());
      }
  }
  return false;
}

/// Separate byte-lane lifetimes between word uses when one lane is constant or
/// defined once. Reconstruct words at their uses and update both lanes after
/// word definitions to preserve carries and replacements. Keep memory
/// operations in place.
static bool separateStableLanes(MachineFunction &MF, unsigned StableSub) {
  unsigned VariableSub = StableSub == Z80::sub_high ? Z80::sub_low : Z80::sub_high;
  if (!MF.getSubtarget<Z80Subtarget>().is16Bit())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  bool Changed = false;
  DenseMap<std::pair<Register, unsigned>, std::optional<int64_t>> Constants;
  auto Constant = [&](auto &&Self, Register R, unsigned Sub,
                      unsigned Depth) -> std::optional<int64_t> {
    if (!R.isVirtual() || Depth == 8)
      return std::nullopt;
    auto Key = std::make_pair(R, Sub);
    auto Found = Constants.find(Key);
    if (Found != Constants.end())
      return Found->second;
    auto Compute = [&]() -> std::optional<int64_t> {
      std::optional<int64_t> Value;
      for (const auto &MO : MRI.def_operands(R)) {
        if (MO.getSubReg() && MO.getSubReg() != Sub) {
          if (!Sub)
            return std::nullopt;
          continue;
        }
        const auto &MI = *MO.getParent();
        std::optional<int64_t> V;
        // Whole-pair copies preserve a known lane just as partial copies do.
        // Arithmetic definitions still invalidate it because a carry can
        // change the page byte. Require every definition to agree.
        if (Sub && !MO.getSubReg()) {
          if (MI.isCopy() && !MI.getOperand(1).isUndef() &&
              !MI.getOperand(1).getSubReg())
            V = Self(Self, MI.getOperand(1).getReg(), Sub, Depth + 1);
          else if (MI.getOpcode() == Z80::LD16ri && MI.getOperand(1).isImm())
            V = (MI.getOperand(1).getImm() >> (Sub == Z80::sub_high ? 8 : 0)) &
                255;
        } else if (MI.getOpcode() == Z80::LD8r0)
          V = 0;
        else if (MI.getOpcode() == Z80::LD8ri && MI.getOperand(1).isImm())
          V = MI.getOperand(1).getImm();
        else if (MI.isCopy() && !MI.getOperand(1).isUndef())
          V = Self(Self, MI.getOperand(1).getReg(),
                   MI.getOperand(1).getSubReg(), Depth + 1);
        if (!V || (Value && (*Value & 255) != (*V & 255)))
          return std::nullopt;
        Value = *V & 255;
      }
      return Value;
    };
    auto Value = Compute();
    Constants[Key] = Value;
    return Value;
  };
  SmallVector<std::tuple<Register, std::optional<int64_t>, bool>, 16> Candidates;
  for (unsigned I = 0; I != MRI.getNumVirtRegs(); ++I) {
    Register R = Register::index2VirtReg(I);
    if (MRI.reg_nodbg_empty(R) ||
        !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(R)))
      continue;
    auto StableValue = Constant(Constant, R, StableSub, 0);
    bool Eligible = true, ShortUses = true, CrossBlock = false;
    bool StableUses = false, MultipleUseBlocks = false;
    bool FreshVariableDefs = true;
    const MachineBasicBlock *UseBlock = nullptr;
    const MachineBasicBlock *StableBlock = nullptr;
    unsigned VariableDefs = 0, StableDefs = 0, WholeDefs = 0;
    unsigned FullUses = 0, AdjacentUses = 0;
    for (const auto &MO : MRI.def_operands(R)) {
      if (MO.getSubReg() == VariableSub) {
        ++VariableDefs;
        for (const auto &Use : MO.getParent()->uses())
          if (Use.isReg() && Use.getReg() == R && Use.readsReg())
            FreshVariableDefs = false;
        // Byte additions use A before copying their result back into the
        // pair. Follow that bounded accumulator chain so a recurrence keeps
        // its stable lane just like an explicit subregister increment.
        if (MO.getParent()->isCopy() &&
            MO.getParent()->getOperand(1).getReg() == Z80::A) {
          auto It = MO.getParent()->getIterator();
          auto Begin = MO.getParent()->getParent()->begin();
          unsigned Budget = 16;
          while (It != Begin && Budget--) {
            --It;
            if (It->isCall() || It->isInlineAsm() || It->isBundled())
              break;
            if (!It->modifiesRegister(Z80::A, MF.getSubtarget().getRegisterInfo()))
              continue;
            for (const auto &Use : It->uses())
              if (Use.isReg() && Use.getReg() == R && Use.readsReg())
                FreshVariableDefs = false;
            if (!It->readsRegister(Z80::A, MF.getSubtarget().getRegisterInfo()))
              break;
          }
        }
      } else if (MO.getSubReg() == StableSub) {
        ++StableDefs;
        StableBlock = MO.getParent()->getParent();
      } else if (MO.getSubReg())
        Eligible = false;
      else
        ++WholeDefs;
    }
    bool ObservedStable = false;
    if (!StableValue && StableDefs > 1 && !WholeDefs) {
      for (const auto &MO : MRI.def_operands(R)) {
        if (MO.getSubReg() != StableSub ||
            !hasFollowingWordUse(*MO.getParent(), R, StableSub))
          continue;
        const auto &Def = *MO.getParent();
        std::optional<int64_t> Value;
        if (Def.getOpcode() == Z80::LD8r0)
          Value = 0;
        else if (Def.getOpcode() == Z80::LD8ri && Def.getOperand(1).isImm())
          Value = Def.getOperand(1).getImm() & 255;
        else if (Def.isCopy() && !Def.getOperand(1).isUndef())
          Value = Constant(Constant, Def.getOperand(1).getReg(),
                           Def.getOperand(1).getSubReg(), 0);
        if (!Value || (StableValue && *StableValue != *Value)) {
          StableValue.reset();
          break;
        }
        StableValue = Value;
      }
      ObservedStable = StableValue.has_value();
    }
    if (!Eligible || !VariableDefs ||
        (!StableValue && (StableDefs != 1 || VariableDefs < 2)))
      continue;
    for (const auto &MO : MRI.reg_nodbg_operands(R)) {
      if (MO.getParent()->isBundled() || MO.getParent()->isInlineAsm()) {
        Eligible = false;
        break;
      }
      if (MO.isDef())
        continue;
      StableUses |= MO.getSubReg() == StableSub;
      if (!MO.getSubReg()) {
        AdjacentUses += MO.getParent()->getOpcode() == Z80::LD8_ADJ ||
                        MO.getParent()->getOpcode() == Z80::ST8_ADJ;
        Eligible &= !MO.isUndef();
        ++FullUses;
        if (UseBlock && UseBlock != MO.getParent()->getParent())
          MultipleUseBlocks = true;
        UseBlock = MO.getParent()->getParent();
        CrossBlock |= MO.getParent()->getParent() != StableBlock;
        if (!StableValue)
          continue;
        auto I = MO.getParent()->getIterator();
        auto Begin = MO.getParent()->getParent()->begin();
        bool NearbyDef = false;
        unsigned Distance = 0;
        while (I != Begin && Distance < 3) {
          --I;
          if (I->isDebugInstr())
            continue;
          ++Distance;
          for (const auto &Def : I->defs())
            NearbyDef |= Def.isReg() && Def.getReg() == R &&
                         Def.getSubReg() == VariableSub;
          if (NearbyDef)
            break;
        }
        ShortUses &= NearbyDef;
      } else if (MO.getSubReg() != VariableSub &&
                 MO.getSubReg() != StableSub)
        Eligible = false;
    }
    // A nearby word use saves little live-register space, while rebuilding
    // a simple loop-carried counter would reload its constant byte on
    // every iteration. Keep those compact pair ranges intact. Separate shared
    // constants used as individual bytes or by several blocks, where they
    // would otherwise extend pair lifetimes and inhibit rematerialization.
    // A nonconstant stable byte pays for separation when several word uses
    // share its lifetime across blocks and independent variable-byte
    // definitions. A recurrence instead benefits from retaining its pair.
    // A fresh byte assembled with a hoisted constant is a temporary word,
    // rather than a loop-carried counter. Reconstructing that constant keeps
    // its pair from spanning calls and other iterations solely for one lane.
    bool FreshWord = StableDefs == 1 && FreshVariableDefs && CrossBlock &&
                     MF.getFrameInfo().hasCalls();
    bool Profitable =
        StableValue
            ? ((!ShortUses || MultipleUseBlocks || StableUses || FreshWord) &&
               !(VariableDefs > 1 && FullUses == 1 && !StableUses))
            : (StableDefs == 1 && VariableDefs > 1 && FullUses > 1 && CrossBlock &&
               FreshVariableDefs);
    // Repeated neighboring accesses share a stable address. Preserve that pair
    // lifetime so allocation can choose its placement without reconstructing
    // it at every branch and call.
    if (VariableDefs == 1 &&
        (AdjacentUses > 1 ||
         (!WholeDefs && FullUses > 1 && !MF.getFrameInfo().hasCalls() &&
          Z80::I16RegClass.hasSubClassEq(MRI.getRegClass(R)))))
      Profitable = false;
    if (Eligible && VariableDefs && FullUses && Profitable)
      Candidates.emplace_back(R, StableValue, ObservedStable);
  }
  for (auto [R, StableValue, ObservedStable] : Candidates) {
    const auto *RC = MRI.getRegClass(R);
    bool IndexedAddress = StableValue && Z80::I16RegClass.hasSubClassEq(RC);
    // Coalescing can tie one shared byte to unrelated variable-byte
    // definitions. Rebuild only the pairs needed by word instructions, so
    // the lanes can occupy or spill individual byte registers.
    Register Variable = MRI.createVirtualRegister(&Z80::G8RegClass);
    Register Stable = MRI.createVirtualRegister(&Z80::G8RegClass);
    SmallVector<MachineOperand *, 16> Operands;
    for (auto &MO : MRI.reg_nodbg_operands(R))
      Operands.push_back(&MO);
    DenseMap<MachineInstr *, Register> Pairs;
    SmallPtrSet<MachineInstr *, 4> PairDefs;
    MRI.markUsesInDebugValueAsUndef(R);
    {
      // Group consecutive word accesses and byte updates into bounded regions.
      // Indexed addresses can retain their pair across ordinary calls. End
      // other pair lifetimes at calls to release arithmetic registers, and
      // publish the changing byte for later regions.
      SmallVector<MachineBasicBlock *, 8> Blocks;
      for (auto *MO : Operands)
        Blocks.push_back(MO->getParent()->getParent());
      llvm::sort(Blocks, [](const auto *L, const auto *R) {
        return L->getNumber() < R->getNumber();
      });
      Blocks.erase(std::unique(Blocks.begin(), Blocks.end()), Blocks.end());
      for (auto *MBB : Blocks) {
        auto End = MBB->end();
        for (auto It = MBB->begin(); It != End;) {
          auto Begin = It;
          auto Last = End;
          unsigned WholeUses = 0, Scanned = 0;
          bool Updated = false, UpdatedAtLast = false;
          bool Loaded = false, Stored = false;
          bool IndexedUse = false, AdjacentUse = false;
          unsigned ScanLimit = IndexedAddress ? 256 : 64;
          for (; It != End && Scanned != ScanLimit; ++It, ++Scanned) {
            auto &MI = *It;
            // Neighboring accesses can use primary pairs even when another
            // region requires an index register. Recreate their constant
            // lane after calls instead of carrying a whole word through.
            bool AcrossCall = IndexedAddress &&
                              (IndexedUse || !AdjacentUse) && MI.isCall() &&
                              !MBB->hasEHPadSuccessor();
            bool Boundary = (MI.isCall() && !AcrossCall) || MI.isInlineAsm() ||
                            MI.isTerminator() || MI.isBundled();
            bool WholeUse = false, VariableDef = false, VariableUse = false;
            for (const auto &MO : MI.operands()) {
              Boundary |= MO.isRegMask() && !AcrossCall;
              if (!MO.isReg() || MO.getReg() != R)
                continue;
              Boundary |= MO.isDef() && !MO.getSubReg();
              Boundary |=
                  (!StableValue || ObservedStable) && MO.isDef() &&
                  MO.getSubReg() == StableSub;
              WholeUse |= MO.isUse() && !MO.getSubReg();
              VariableDef |= MO.isDef() && MO.getSubReg() == VariableSub;
              VariableUse |= MO.isUse() && !MO.isUndef() &&
                             MO.getSubReg() == VariableSub;
            }
            Boundary |= VariableDef && !VariableUse;
            // Arithmetic address temporaries compete for general pairs.
            // Release a general-pair cursor before that computation. An
            // index-only cursor can coexist with the arithmetic temporary.
            if (WholeUses && !Boundary && !IndexedAddress &&
                MI.modifiesRegister(Z80::F,
                                    MF.getSubtarget().getRegisterInfo()))
              Boundary |=
                  llvm::any_of(MI.defs(), [&, PairReg = R](const auto &MO) {
                    return MO.isReg() && MO.getReg().isVirtual() &&
                           MO.getReg() != PairReg && !MO.getSubReg() &&
                           Z80::R16RegClass.hasSubClassEq(
                               MRI.getRegClass(MO.getReg()));
                  });
            // Separate byte lifetimes for arithmetic operands to release pairs
            // while other inputs and results are live. Group memory accesses
            // and indexed argument copies so they can share the reconstructed
            // address.
            Boundary |= WholeUse && !MI.mayLoad() && !MI.mayStore() &&
                        !(IndexedAddress && MI.isCopy());
            if (Boundary) {
              ++It;
              break;
            }
            if (WholeUse) {
              if (!WholeUses)
                Begin = It;
              ++WholeUses;
              Last = It;
              UpdatedAtLast = Updated;
              AdjacentUse |= MI.getOpcode() == Z80::LD8_ADJ ||
                             MI.getOpcode() == Z80::ST8_ADJ;
              for (unsigned Op = 0; Op != MI.getNumExplicitOperands(); ++Op) {
                const auto &MO = MI.getOperand(Op);
                if (!MO.isReg() || MO.getReg() != R || MO.getSubReg())
                  continue;
                const auto *UseRC = TII.getRegClass(MI.getDesc(), Op);
                IndexedUse |= UseRC && Z80::I16RegClass.hasSubClassEq(UseRC);
              }
              Loaded |= MI.mayLoad();
              Stored |= MI.mayStore();
            }
            // Retain a trailing cursor step with its accesses. Publishing
            // the byte first would require another copy merely to advance
            // it, and a repeated definition of its known lane is harmless.
            if (WholeUses && VariableDef) {
              Updated = true;
              Last = It;
              UpdatedAtLast = true;
            }
          }
          // A neighboring store can step the address in place. Keeping
          // the pair through both stores avoids reloading its constant
          // lane and leaves the choice of address register open.
          if (WholeUses < 2 ||
              (!IndexedAddress && !UpdatedAtLast && !(Loaded && Stored) &&
               !(AdjacentUse && Stored && StableValue)) ||
              (!StableValue && !Loaded))
            continue;
          Register Pair = MRI.createVirtualRegister(RC);
          BuildMI(*MBB, Begin, Begin->getDebugLoc(), TII.get(TargetOpcode::COPY))
              .addReg(Pair, RegState::Define | RegState::Undef, VariableSub)
              .addReg(Variable);
          if (StableValue)
            BuildMI(*MBB, Begin, Begin->getDebugLoc(), TII.get(Z80::LD8ri))
                .addReg(Pair, RegState::Define, StableSub)
                .addImm(*StableValue);
          else
            BuildMI(*MBB, Begin, Begin->getDebugLoc(),
                    TII.get(TargetOpcode::COPY))
                .addReg(Pair, RegState::Define, StableSub)
                .addReg(Stable);
          Pairs[&*Begin] = Pair;
          auto After = std::next(Last);
          for (auto Region = Begin; Region != After; ++Region)
            for (auto &MO : Region->operands()) {
              if (!MO.isReg() || MO.getReg() != R)
                continue;
              MO.setReg(Pair);
              if (MO.isDef()) {
                MO.setIsUndef(false);
                MO.setIsDead(false);
              } else {
                MO.setIsKill(false);
              }
            }
          BuildMI(*MBB, After, Last->getDebugLoc(), TII.get(TargetOpcode::COPY),
                  Variable)
              .addReg(Pair, RegState::NoFlags, VariableSub);
        }
      }
    }
    for (auto *MO : Operands) {
      if (MO->getReg() != R)
        continue;
      if (unsigned Sub = MO->getSubReg()) {
        MO->setReg(Sub == VariableSub ? Variable : Stable);
        MO->setSubReg(0);
        if (MO->isDef())
          MO->setIsUndef(false);
      } else {
        MachineInstr &MI = *MO->getParent();
        Register &Pair = Pairs[&MI];
        if (!Pair) {
          Pair = MRI.createVirtualRegister(RC);
          bool ReadsPair =
              llvm::any_of(MI.operands(), [PairReg = R](const auto &Op) {
                return Op.isReg() && Op.getReg() == PairReg && Op.isUse() &&
                       !Op.getSubReg() && !Op.isUndef();
              });
          if (ReadsPair) {
            BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
                    TII.get(TargetOpcode::COPY))
                .addReg(Pair, RegState::Define | RegState::Undef, VariableSub)
                .addReg(Variable);
            if (StableValue)
              BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
                      TII.get(Z80::LD8ri))
                  .addReg(Pair, RegState::Define, StableSub)
                  .addImm(*StableValue);
            else
              BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
                      TII.get(TargetOpcode::COPY))
                  .addReg(Pair, RegState::Define, StableSub)
                  .addReg(Stable);
          }
        }
        MO->setReg(Pair);
        if (MO->isDef()) {
          MO->setIsDead(false);
          PairDefs.insert(&MI);
        }
      }
    }
    // A word operation may change both lanes between partial definitions.
    // Publish its result back to the independent byte ranges, including the
    // high byte when arithmetic carries out of the low byte.
    for (MachineInstr *MI : PairDefs) {
      auto Insert = std::next(MI->getIterator());
      Register Pair = Pairs[MI];
      BuildMI(*MI->getParent(), Insert, MI->getDebugLoc(),
              TII.get(TargetOpcode::COPY), Variable)
          .addReg(Pair, RegState::NoFlags, VariableSub);
      BuildMI(*MI->getParent(), Insert, MI->getDebugLoc(),
              TII.get(TargetOpcode::COPY), Stable)
          .addReg(Pair, RegState::NoFlags, StableSub);
    }
    // A range may originally require an index pair for an offset load. Its
    // other word uses, such as call arguments, can use ordinary pairs once
    // separated. Retaining the old class would add unnecessary transfers.
    for (const auto &Entry : Pairs)
      MRI.recomputeRegClass(Entry.second);
    MRI.recomputeRegClass(Variable);
    SmallVector<MachineInstr *, 16> ConstantCopies;
    for (auto &MI : MRI.use_nodbg_instructions(Stable)) {
      if (!StableValue || ObservedStable || !MI.isCopy())
        continue;
      const auto &Dst = MI.getOperand(0);
      Register D = Dst.getReg();
      bool ByteDestination =
          D.isPhysical()
              ? Z80::R8RegClass.contains(D)
              : (Dst.getSubReg()
                     ? Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(D))
                     : Z80::R8RegClass.hasSubClassEq(MRI.getRegClass(D)));
      if (ByteDestination)
        ConstantCopies.push_back(&MI);
    }
    for (auto *MI : ConstantCopies) {
      MI->setDesc(TII.get(Z80::LD8ri));
      MI->getOperand(1).ChangeToImmediate(*StableValue);
    }
    MRI.recomputeRegClass(Stable);
    // Rematerializing the stable byte can make its original definitions and
    // their input copies dead. Remove those chains before they become tiny
    // unspillable intervals competing with live values during allocation.
    SmallVector<Register, 8> DeadInputs{Stable};
    while (!DeadInputs.empty()) {
      Register Dead = DeadInputs.pop_back_val();
      if (!MRI.use_nodbg_empty(Dead))
        continue;
      for (MachineInstr &MI :
           llvm::make_early_inc_range(MRI.def_instructions(Dead))) {
        if (!MI.isDead(MRI))
          continue;
        for (const auto &MO : MI.uses())
          if (MO.isReg() && MO.getReg().isVirtual())
            DeadInputs.push_back(MO.getReg());
        MI.eraseFromParent();
      }
    }
    Changed = true;
  }
  return Changed;
}

/// Describe an address use that can share an updated cursor.
struct CursorRebase {
  MachineInstr *Use;
  MachineInstr *Add;
  Register Base, Cursor;
  unsigned Operand;
  int64_t Offset;
};

/// Reuse updated cursors for memory fields and adjacent constant sums.
/// Reaching values must match at the update and use, including across
/// backedges.
static SmallVector<CursorRebase, 16> findCursorRebases(MachineFunction &MF,
                                                    LiveIntervals &LIS) {
  SmallVector<CursorRebase, 16> Result;
  if (!MF.getSubtarget<Z80Subtarget>().is16Bit() ||
      MF.getSubtarget<Z80Subtarget>().hasEZ80Ops())
    return Result;
  auto &MRI = MF.getRegInfo();
  SmallPtrSet<MachineInstr *, 16> Seen;
  std::optional<MachineDominatorTree> Dominators;
  auto Constant = [&](Register R) -> std::optional<int64_t> {
    if (!R.isVirtual())
      return std::nullopt;
    auto *Def = MRI.getUniqueVRegDef(R);
    if (!Def || Def->getOpcode() != Z80::LD16ri || !Def->getOperand(1).isImm())
      return std::nullopt;
    return Def->getOperand(1).getImm();
  };
  for (auto &MBB : MF)
    for (auto &Step : MBB) {
      unsigned StepOpc = Step.getOpcode();
      if ((StepOpc != Z80::ADD16rr && StepOpc != Z80::INC16r &&
           StepOpc != Z80::DEC16r) ||
          Step.isBundled())
        continue;
      Register Cursor = Step.getOperand(0).getReg();
      if (!Cursor.isVirtual() || Step.getOperand(0).getSubReg() ||
          Step.getOperand(1).getReg() != Cursor || !LIS.hasInterval(Cursor))
        continue;
      auto Delta =
          StepOpc == Z80::ADD16rr
              ? Constant(Step.getOperand(2).getReg())
              : std::optional<int64_t>(StepOpc == Z80::INC16r ? 1 : -1);
      // The adjusted cursor may be far from its original base. Only the
      // difference used by each subsequent access must fit a displacement.
      if (!Delta || !*Delta || !isInt<16>(*Delta))
        continue;
      auto &CursorLI = LIS.getInterval(Cursor);
      SlotIndex AtStep = LIS.getInstructionIndex(Step);
      auto *Before = CursorLI.getVNInfoAt(AtStep);
      auto *After = CursorLI.getVNInfoAt(AtStep.getRegSlot());
      if (!Before || !After || Before == After ||
          !LIS.isLiveOutOfMBB(CursorLI, &MBB))
        continue;
      auto *Copy = LIS.getInstructionFromIndex(Before->def);
      if (!Copy || !Copy->isFullCopy() || Copy->getOperand(1).isUndef())
        continue;
      bool CanExtend = llvm::all_of(MRI.def_instructions(Cursor),
                                   [&](const MachineInstr &MI) {
                                     return &MI == Copy || &MI == &Step;
                                   });
      Register Base = Copy->getOperand(1).getReg();
      if (!Base.isVirtual() || Base == Cursor || !LIS.hasInterval(Base))
        continue;
      auto &BaseLI = LIS.getInterval(Base);
      auto *BaseValue = BaseLI.getVNInfoAt(LIS.getInstructionIndex(*Copy));
      if (!BaseValue)
        continue;
      unsigned Budget = 128;
      for (auto &Use : MRI.use_nodbg_instructions(Base)) {
        if (!Budget--)
          break;
        if (Use.isBundled() || Seen.contains(&Use))
          continue;
        SlotIndex AtUse = LIS.getInstructionIndex(Use);
        auto *CursorValue = CursorLI.getVNInfoAt(AtUse);
        if (BaseLI.getVNInfoAt(AtUse) != BaseValue ||
            (CursorValue && CursorValue != After) ||
            (!CursorValue && !CanExtend))
          continue;
        unsigned Operand;
        int64_t Offset;
        MachineInstr *Add = nullptr;
        switch (Use.getOpcode()) {
        case Z80::LD8go:
        case Z80::LD8ro:
        case Z80::LD88ro:
          Operand = 1;
          break;
        case Z80::LD8og:
        case Z80::LD8or:
        case Z80::LD8oi:
        case Z80::LD88or:
        case Z80::INC8o:
        case Z80::DEC8o:
        case Z80::SET8ob:
        case Z80::RES8ob:
          Operand = 0;
          break;
        case TargetOpcode::COPY: {
          if (!Use.isFullCopy())
            continue;
          auto Next = std::next(Use.getIterator());
          if (Next == Use.getParent()->end() || Next->isBundled() ||
              Next->getOpcode() != Z80::ADD16rr ||
              Next->findRegisterDefOperandIdx(Z80::F, nullptr, true) == -1 ||
              Next->getOperand(0).getReg() != Use.getOperand(0).getReg() ||
              Next->getOperand(1).getReg() != Use.getOperand(0).getReg())
            continue;
          auto OtherDelta = Constant(Next->getOperand(2).getReg());
          if (!OtherDelta)
            continue;
          Offset = *OtherDelta;
          Operand = 1;
          Add = &*Next;
          break;
        }
        default:
          continue;
        }
        if (Use.getOperand(Operand).getReg() != Base ||
            Use.getOperand(Operand).getSubReg())
          continue;
        if (!Add)
          Offset = Use.getOperand(Operand + 1).getImm();
        int64_t NewOffset = Offset - *Delta;
        unsigned Width =
            Use.getOpcode() == Z80::LD88ro || Use.getOpcode() == Z80::LD88or
                ? 2
                : 1;
        if (!isInt<8>(NewOffset) || !isInt<8>(NewOffset + Width - 1))
          continue;
        // A unique update can supply a successor that used the old cursor when
        // it dominates that successor. The reaching-value checks above also
        // protect paths with other definitions.
        if (!CursorValue) {
          if (!Dominators)
            Dominators.emplace(MF);
          if (!Dominators->dominates(&Step, &Use))
            continue;
        }
        Result.push_back({&Use, Add, Base, Cursor, Operand, NewOffset});
        Seen.insert(&Use);
      }
    }
  return Result;
}

/// Delay incoming address-register copies until the first block of use when
/// every path preserves the incoming value. Calls and irregular control flow
/// keep their original copies.
static bool sinkIncomingCopies(MachineFunction &MF) {
  auto &MRI = MF.getRegInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  auto &Entry = MF.front();
  bool Changed = false;
  for (auto &Copy : llvm::make_early_inc_range(Entry)) {
    if (!Copy.isCopy() || Copy.isBundled())
      continue;
    const auto &Dst = Copy.getOperand(0);
    const auto &Src = Copy.getOperand(1);
    if (!Dst.getReg().isVirtual() || Dst.getSubReg() ||
        !Src.getReg().isPhysical() || Src.getSubReg() || Src.isUndef() ||
        !MRI.isLiveIn(Src.getReg()))
      continue;
    if (!Z80::A16RegClass.hasSubClassEq(MRI.getRegClass(Dst.getReg())) &&
        !Z80::A24RegClass.hasSubClassEq(MRI.getRegClass(Dst.getReg())))
      continue;
    MachineBasicBlock *UseBlock = nullptr;
    bool Safe = true;
    for (auto &MO : MRI.reg_nodbg_operands(Dst.getReg())) {
      if (MO.getParent() == &Copy)
        continue;
      auto *MBB = MO.getParent()->getParent();
      if (MBB == &Entry || (UseBlock && UseBlock != MBB)) {
        Safe = false;
        break;
      }
      UseBlock = MBB;
    }
    if (!Safe || !UseBlock || UseBlock->isPredecessor(UseBlock))
      continue;
    auto First = llvm::find_if(*UseBlock, [&](const auto &MI) {
      return !MI.isDebugInstr() && llvm::any_of(MI.operands(), [&](const auto &MO) {
        return MO.isReg() && MO.getReg() == Dst.getReg();
      });
    });
    SmallVector<MachineBasicBlock *, 8> Region;
    auto *MBB = UseBlock;
    while (MBB != &Entry && Safe) {
      if (Region.size() == 8 || llvm::is_contained(Region, MBB)) {
        Safe = false;
        break;
      }
      Region.push_back(MBB);
      MachineBasicBlock *Pred = nullptr;
      for (auto *P : MBB->predecessors())
        if (P != MBB) {
          if (Pred && Pred != P)
            Safe = false;
          Pred = P;
        }
      if (!Pred) {
        Safe = false;
        break;
      }
      for (auto *S : Pred->successors())
        Safe &= S == Pred || S == MBB;
      MBB = Pred;
    }
    if (!Safe)
      continue;
    Region.push_back(&Entry);
    unsigned Scanned = 0;
    for (auto *Block : Region) {
      auto Begin = Block == &Entry ? std::next(Copy.getIterator())
                                  : Block->begin();
      auto End = Block == UseBlock ? First : Block->end();
      for (auto I = Begin; I != End; ++I) {
        if (I->isDebugInstr())
          continue;
        if (++Scanned > 128 || I->isCall() || I->isInlineAsm() ||
            I->isBundled() || I->modifiesRegister(Src.getReg(), &TRI)) {
          Safe = false;
          break;
        }
      }
      if (!Safe)
        break;
    }
    if (!Safe)
      continue;
    // Pin the incoming register across the polling blocks. Its constrained
    // destination can then occupy the poll's address register after exit.
    for (auto *Block : Region) {
      if (!Block->isLiveIn(Src.getReg()))
        Block->addLiveIn(Src.getReg());
      auto Begin = Block == &Entry ? std::next(Copy.getIterator())
                                  : Block->begin();
      auto End = Block == UseBlock ? First : Block->end();
      for (auto I = Begin; I != End; ++I)
        for (auto &MO : I->operands())
          if (MO.isReg() && MO.isUse() && MO.getReg().isPhysical() &&
              TRI.regsOverlap(MO.getReg(), Src.getReg()))
            MO.setIsKill(false);
    }
    MRI.markUsesInDebugValueAsUndef(Dst.getReg());
    Copy.getOperand(1).setIsKill(false);
    UseBlock->splice(First, &Entry, Copy.getIterator());
    Changed = true;
  }
  return Changed;
}

/// Retain an accumulator result through a tree of comparisons. Capture a
/// virtual value before paths overwrite A, use another register, or join.
/// Preserve instruction and memory-operation order.
static bool sinkAccumulatorCaptures(MachineFunction &MF) {
  auto &MRI = MF.getRegInfo();
  if (!MF.getProperties().hasNoPHIs() || MRI.isSSA())
    return false;
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  SmallVector<MachineInstr *, 16> Candidates;
  for (auto &MBB : MF)
    for (auto &MI : MBB)
      if (MI.isFullCopy() && MI.getOperand(0).getReg().isVirtual() &&
          MI.getOperand(1).getReg() == Z80::A &&
          !MI.getOperand(1).isUndef() && !MI.isBundled() &&
          !MRI.hasOneNonDBGUse(MI.getOperand(0).getReg()))
        Candidates.push_back(&MI);
  bool Changed = false;
  for (auto *Capture : Candidates) {
    Register R = Capture->getOperand(0).getReg();
    SmallVector<MachineBasicBlock *, 8> Blocks{Capture->getParent()};
    SmallVector<MachineInstr *, 8> Frontiers, Redundant;
    SmallVector<MachineInstr *, 32> Retained;
    unsigned Budget = 64;
    bool Eligible = true;
    for (unsigned N = 0; N != Blocks.size(); ++N) {
      auto *MBB = Blocks[N];
      auto It = N ? MBB->begin() : std::next(Capture->getIterator());
      bool Stop = false;
      for (; It != MBB->end(); ++It) {
        auto &MI = *It;
        if (MI.isDebugInstr())
          continue;
        bool CopyBack = MI.isFullCopy() &&
                        MI.getOperand(0).getReg() == Z80::A &&
                        MI.getOperand(1).getReg() == R &&
                        !MI.getOperand(1).isUndef();
        if (!Budget || MI.isBundled() || MI.isInlineAsm() ||
            (!CopyBack && (MI.modifiesRegister(Z80::A, &TRI) ||
                           MI.modifiesRegister(R, &TRI) ||
                           MI.readsRegister(R, &TRI)))) {
          Frontiers.push_back(&MI);
          Stop = true;
          break;
        }
        --Budget;
        if (CopyBack)
          Redundant.push_back(&MI);
        else
          Retained.push_back(&MI);
      }
      if (Stop || MBB->succ_empty())
        continue;
      // Every entered block has one predecessor, so A has the same value
      // on all incoming paths. Capture before a join or backedge instead of
      // imposing a physical-register agreement on unrelated paths.
      bool Enter = Blocks.size() + MBB->succ_size() <= 8;
      for (auto *Succ : MBB->successors())
        Enter &= Succ->pred_size() == 1 &&
                 !llvm::is_contained(Blocks, Succ) &&
                 (Succ->empty() || !Succ->front().isPHI());
      if (Enter)
        Blocks.append(MBB->succ_begin(), MBB->succ_end());
      else {
        auto Terminator = MBB->getFirstTerminator();
        if (Terminator == MBB->end()) {
          Eligible = false;
          break;
        }
        Frontiers.push_back(&*Terminator);
      }
    }
    if (!Eligible || Blocks.size() < 2 || Redundant.size() < 2)
      continue;
    for (auto *Before : Frontiers)
      BuildMI(*Before->getParent(), Before, Capture->getDebugLoc(),
              TII.get(TargetOpcode::COPY), R).addReg(Z80::A);
    for (auto *MI : Redundant)
      MI->eraseFromParent();
    MRI.clearKillFlags(R);
    for (auto *MBB : ArrayRef(Blocks).drop_front())
      if (!MBB->isLiveIn(Z80::A))
        MBB->addLiveIn(Z80::A);
    for (auto *MI : Retained)
      MI->clearRegisterKills(Z80::A, &TRI);
    MRI.markUsesInDebugValueAsUndef(R);
    Capture->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

/// Give disconnected definitions independent intervals before allocation.
/// Lane separation can expose components formerly joined by a constant byte.
/// Prepare cursor and byte-lane lifetimes for allocation after coalescing.
class Z80PrepareLiveRanges : public MachineFunctionPass {
public:
  static char ID;
  Z80PrepareLiveRanges() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override { return "Z80 Prepare Live Ranges"; }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<SlotIndexesWrapperPass>();
    AU.addPreserved<SlotIndexesWrapperPass>();
    AU.addRequired<LiveIntervalsWrapperPass>();
    AU.addPreserved<LiveIntervalsWrapperPass>();
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    auto &LIS = getAnalysis<LiveIntervalsWrapperPass>().getLIS();
    auto &MRI = MF.getRegInfo();
    SmallVector<LiveInterval *, 8> Split;
    bool Changed = false;
    for (unsigned I = 0, E = MRI.getNumVirtRegs(); I != E; ++I) {
      Register R = Register::index2VirtReg(I);
      if (LIS.hasInterval(R) && LIS.getInterval(R).getNumValNums() > 1) {
        Split.clear();
        LIS.splitSeparateComponents(LIS.getInterval(R), Split);
        Changed |= !Split.empty();
      }
    }
    return Changed;
  }
};

class Z80MachinePreRAOptimization : public MachineFunctionPass {
public:
  static char ID;

  Z80MachinePreRAOptimization() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "Z80 Machine Pre-RA Optimization";
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LiveIntervalsWrapperPass>();
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // end anonymous namespace

bool Z80MachinePreRAOptimization::runOnMachineFunction(MachineFunction &MF) {
  bool Changed = false;
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  const TargetRegisterInfo &TRI = *MF.getSubtarget().getRegisterInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  SmallSet<Register, 16> FoldAsLoadDefCandidates;

  auto &LIS = getAnalysis<LiveIntervalsWrapperPass>().getLIS();
  auto CursorRebases = findCursorRebases(MF, LIS);
  // Collect address reuse and construction edits while live intervals still
  // describe the input. Reaching-value checks preserve captured addresses
  // and individual lanes of other pairs.
  SmallVector<std::tuple<MachineInstr *, MachineInstr *, MachineInstr *,
                         MachineInstr *>, 8>
      PairConstructions;
  std::optional<MachineDominatorTree> Dominators;
  SmallVector<std::pair<MachineInstr *, Register>, 8> AdvancedLoads;
  SmallVector<std::pair<MachineInstr *, MachineInstr *>, 8> PostLoads;
  SmallPtrSet<MachineInstr *, 8> PostLoadSeen;
  if (MF.getSubtarget<Z80Subtarget>().is16Bit())
    for (unsigned N = 0, End = MRI.getNumVirtRegs(); N != End; ++N) {
      Register R = Register::index2VirtReg(N);
      if (!LIS.hasInterval(R) || MRI.reg_nodbg_empty(R) ||
          !TRI.getCommonSubClass(MRI.getRegClass(R), &Z80::A16RegClass))
        continue;
      MachineInstr *Copy = nullptr, *Step = nullptr;
      bool Eligible = true;
      for (auto &Def : MRI.def_instructions(R)) {
        if (Def.isBundled() || !Def.getOperand(0).isReg() ||
            Def.getOperand(0).getReg() != R || Def.getOperand(0).getSubReg()) {
          Eligible = false;
          break;
        }
        if (Def.isCopy() && Def.getNumOperands() == 2 && !Copy &&
            !Def.getOperand(1).getSubReg() && !Def.getOperand(1).isUndef())
          Copy = &Def;
        else if (!Step &&
                 (Def.getOpcode() == Z80::INC16r ||
                  Def.getOpcode() == Z80::DEC16r) &&
                 Def.getOperand(1).getReg() == R)
          Step = &Def;
        else {
          Eligible = false;
          break;
        }
      }
      if (!Eligible || !Copy || !Step ||
          Copy->getParent() != Step->getParent() ||
          LIS.getInstructionIndex(*Copy) >= LIS.getInstructionIndex(*Step))
        continue;
      Register Base = Copy->getOperand(1).getReg();
      if (!Base.isVirtual() || Base == R || !LIS.hasInterval(Base))
        continue;
      const auto &BaseLI = LIS.getInterval(Base);
      auto *Value = BaseLI.getVNInfoAt(LIS.getInstructionIndex(*Copy));
      if (!Value)
        continue;
      if (Step->getOpcode() == Z80::INC16r) {
        unsigned ScanBudget = 32;
        for (auto It = std::next(Step->getIterator());
             It != Step->getParent()->end() && ScanBudget--; ++It) {
          if (It->isDebugInstr())
            continue;
          if (It->isCall() || It->isInlineAsm() || It->isBundled() ||
              It->isTerminator() ||
              llvm::any_of(It->operands(), [&](const MachineOperand &MO) {
                return MO.isReg() && MO.getReg() == R;
              }))
            break;
          if (It->getOpcode() == Z80::LD8gp &&
              It->getOperand(1).getReg() == Base &&
              !BaseLI.liveAt(LIS.getInstructionIndex(*It).getDeadSlot()) &&
              BaseLI.getVNInfoAt(LIS.getInstructionIndex(*It)) == Value) {
            if (PostLoadSeen.insert(&*It).second)
              PostLoads.emplace_back(&*It, Step);
            break;
          }
        }
      }
      int64_t Offset = Step->getOpcode() == Z80::INC16r ? 1 : -1;
      unsigned Budget = 128;
      for (auto &Use : MRI.use_nodbg_instructions(Base)) {
        if (!Budget--)
          break;
        if (Use.getOpcode() != Z80::LD8go || Use.isBundled() ||
            Use.getOperand(1).getReg() != Base ||
            Use.getOperand(2).getImm() != Offset ||
            BaseLI.getVNInfoAt(LIS.getInstructionIndex(Use)) != Value)
          continue;
        if (!Dominators)
          Dominators.emplace(MF);
        if (Dominators->dominates(Step, &Use))
          AdvancedLoads.emplace_back(&Use, R);
      }
    }
  for (unsigned N = 0, End = MRI.getNumVirtRegs(); N != End; ++N) {
    Register R = Register::index2VirtReg(N);
    if (!LIS.hasInterval(R) || MRI.reg_nodbg_empty(R) ||
        !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(R)))
      continue;
    SmallVector<MachineInstr *, 2> Parts;
    MachineInstr *FirstUpdate = nullptr;
    bool Eligible = true;
    for (auto &MO : MRI.def_operands(R)) {
      if (!MO.getSubReg()) {
        auto *MI = MO.getParent();
        if (!FirstUpdate ||
            LIS.getInstructionIndex(*MI) < LIS.getInstructionIndex(*FirstUpdate))
          FirstUpdate = MI;
        continue;
      }
      auto *MI = MO.getParent();
      if (Parts.size() == 2 || MI->isBundled() ||
          (MO.getSubReg() != Z80::sub_low &&
           MO.getSubReg() != Z80::sub_high) ||
          (!MI->isCopy() && MI->getOpcode() != Z80::LD8ri) ||
          MI->getNumOperands() != 2) {
        Eligible = false;
        break;
      }
      Parts.push_back(MI);
    }
    if (!Eligible || Parts.size() != 2 ||
        Parts[0]->getOperand(0).getSubReg() ==
            Parts[1]->getOperand(0).getSubReg() ||
        Parts[0]->getParent() != Parts[1]->getParent())
      continue;
    if (LIS.getInstructionIndex(*Parts[1]) < LIS.getInstructionIndex(*Parts[0]))
      std::swap(Parts[0], Parts[1]);
    if (!Parts[0]->getOperand(0).isUndef() ||
        Parts[1]->getOperand(0).isUndef())
      continue;
    MachineInstr *First = nullptr;
    for (auto &MI : MRI.use_nodbg_instructions(R))
      if (!First || LIS.getInstructionIndex(MI) < LIS.getInstructionIndex(*First))
        First = &MI;
    if (!First || First->isBundled() ||
        First->getParent() == Parts[0]->getParent())
      continue;
    if (!Dominators)
      Dominators.emplace(MF);
    if (!Dominators->dominates(Parts[1], First) ||
        llvm::any_of(MRI.use_nodbg_instructions(R), [&](MachineInstr &MI) {
          return !Dominators->dominates(First, &MI);
        }))
      continue;
    auto AtUse = LIS.getInstructionIndex(*First).getBaseIndex();
    auto AtDef = LIS.getInstructionIndex(*Parts[1]).getRegSlot();
    const auto &LI = LIS.getInterval(R);
    if (!LI.getVNInfoAt(AtUse) || LI.getVNInfoAt(AtUse) != LI.getVNInfoAt(AtDef))
      continue;
    // Rebuild the pair at its first use when each source byte is already live
    // there. Reaching-value checks exclude loop paths that would move
    // construction past an update.
    for (auto *MI : Parts) {
      if (!MI->isCopy())
        continue;
      const auto &Src = MI->getOperand(1);
      Register S = Src.getReg();
      if (!S.isVirtual() || S == R || Src.isUndef() ||
          !LIS.hasInterval(S)) {
        Eligible = false;
        break;
      }
      const auto &Source = LIS.getInterval(S);
      auto SameValue = [&](const LiveRange &Range) {
        return Range.getVNInfoAt(AtUse) &&
               Range.getVNInfoAt(AtUse) ==
                   Range.getVNInfoAt(LIS.getInstructionIndex(*MI).getBaseIndex());
      };
      bool Available = SameValue(Source);
      if (Src.getSubReg() && Source.hasSubRanges()) {
        auto Needed = TRI.getSubRegIndexLaneMask(Src.getSubReg());
        Available = true;
        for (const auto &SR : Source.subranges())
          if ((SR.LaneMask & Needed).any()) {
            Available &= SameValue(SR);
            Needed &= ~SR.LaneMask;
          }
        Available &= Needed.none();
      }
      if (!Available) {
        Eligible = false;
        break;
      }
    }
    if (FirstUpdate) {
      auto BeforeUpdate = LIS.getInstructionIndex(*FirstUpdate).getBaseIndex();
      if (FirstUpdate->isBundled() || !FirstUpdate->readsVirtualRegister(R) ||
          LI.getVNInfoAt(BeforeUpdate) != LI.getVNInfoAt(AtDef) ||
          llvm::any_of(MRI.def_operands(R), [&](const MachineOperand &MO) {
            return !MO.getSubReg() &&
                   !Dominators->dominates(FirstUpdate, MO.getParent());
          }))
        FirstUpdate = nullptr;
    }
    if (Eligible)
      PairConstructions.emplace_back(Parts[0], Parts[1], First, FirstUpdate);
  }
  // A terminating whole-pair update can use its own pair, allowing earlier
  // byte lanes to vary independently. Its incoming copy preserves the value at
  // the boundary.
  struct LocalPair {
    Register Reg;
    MachineBasicBlock *Block;
    unsigned IncomingSubReg;
  };
  SmallVector<LocalPair, 8> LocalPairs;
  if (MF.getSubtarget<Z80Subtarget>().is16Bit())
    for (unsigned N = 0; N != MRI.getNumVirtRegs(); ++N) {
      Register R = Register::index2VirtReg(N);
      if (!LIS.hasInterval(R) || MRI.reg_nodbg_empty(R) ||
          !Z80::R16RegClass.hasSubClassEq(MRI.getRegClass(R)))
        continue;
      unsigned HighDefs = 0, LowDefs = 0;
      SmallPtrSet<MachineBasicBlock *, 4> WholeDefs;
      for (auto &MO : MRI.def_operands(R)) {
        if (MO.getSubReg() == Z80::sub_high)
          ++HighDefs;
        else if (MO.getSubReg() == Z80::sub_low)
          ++LowDefs;
        else if (!MO.getSubReg())
          WholeDefs.insert(MO.getParent()->getParent());
      }
      if (HighDefs != 1 || LowDefs < 2)
        continue;
      const auto &LI = LIS.getInterval(R);
      for (auto *MBB : WholeDefs) {
        if (LIS.isLiveOutOfMBB(LI, MBB))
          continue;
        unsigned Sub = 0;
        if (LI.hasSubRanges() && LIS.isLiveInToMBB(LI, MBB)) {
          LaneBitmask Live = LaneBitmask::getNone();
          for (const auto &SR : LI.subranges())
            if (LIS.isLiveInToMBB(SR, MBB))
              Live |= SR.LaneMask;
          for (unsigned Lane : {Z80::sub_high, Z80::sub_low})
            if (Live == TRI.getSubRegIndexLaneMask(Lane))
              Sub = Lane;
          // A partial copy pays off when it frees a pair used directly in
          // another block. Copies already allow independent lane placement.
          if (Sub && llvm::none_of(MRI.use_nodbg_operands(R),
                                   [&](const MachineOperand &MO) {
                                     return !MO.getSubReg() &&
                                            !MO.getParent()->isCopy() &&
                                            MO.getParent()->getParent() != MBB;
                                   }))
            continue;
        }
        LocalPairs.push_back({R, MBB, Sub});
      }
    }
  llvm::sort(LocalPairs, [](const auto &A, const auto &B) {
    return A.Reg != B.Reg ? A.Reg < B.Reg
                          : A.Block->getNumber() < B.Block->getNumber();
  });
  for (auto [R, MBB, Sub] : LocalPairs) {
    Register Local = MRI.createVirtualRegister(MRI.getRegClass(R));
    bool LiveIn = LIS.isLiveInToMBB(LIS.getInterval(R), MBB);
    for (auto &MI : *MBB)
      for (auto &MO : MI.operands())
        if (MO.isReg() && MO.getReg() == R)
          MO.setReg(Local);
    if (LiveIn)
      BuildMI(*MBB, MBB->begin(), DebugLoc(), TII.get(TargetOpcode::COPY))
          .addDef(Local, Sub ? RegState::Undef : RegState::NoFlags, Sub)
          .addReg(R, RegState::NoFlags, Sub);
    MRI.markUsesInDebugValueAsUndef(R);
    Changed = true;
  }
  for (auto [FirstPart, SecondPart, Use, Update] : PairConstructions) {
    for (auto *MI : {FirstPart, SecondPart})
      Use->getParent()->splice(Use->getIterator(), MI->getParent(),
                               MI->getIterator());
    Register R = FirstPart->getOperand(0).getReg();
    if (Update) {
      // Separate a byte construction from later whole-pair arithmetic so its
      // constant lanes can be reconstructed across calls. Keep the arithmetic
      // suffix together to preserve carries and subsequent whole-word uses.
      Register Updated = MRI.createVirtualRegister(MRI.getRegClass(R));
      SmallVector<MachineOperand *, 16> Suffix;
      for (auto &MO : MRI.reg_nodbg_operands(R))
        if (Dominators->dominates(Update, MO.getParent()))
          Suffix.push_back(&MO);
      for (auto *MO : Suffix)
        MO->setReg(Updated);
      BuildMI(*Update->getParent(), Update, Update->getDebugLoc(),
              TII.get(TargetOpcode::COPY), Updated).addReg(R);
    }
    MRI.markUsesInDebugValueAsUndef(R);
    Changed = true;
  }

  // Reuse an available incremented cursor for indexed accesses so the original
  // cursor can occupy an ordinary pair. Preserve memory order and access
  // width, and verify reaching values to exclude intervening base updates.
  SmallSet<Register, 8> AdvancedBases;
  for (auto [MI, R] : AdvancedLoads) {
    if (MI->getOpcode() != Z80::LD8go)
      continue;
    AdvancedBases.insert(MI->getOperand(1).getReg());
    MI->setDesc(TII.get(Z80::LD8gp));
    MI->getOperand(1).setReg(R);
    MI->getOperand(1).setIsKill(false);
    MI->removeOperand(2);
    MRI.constrainRegClass(R, &Z80::A16RegClass);
    MRI.clearKillFlags(R);
    Changed = true;
  }
  for (Register R : AdvancedBases)
    MRI.recomputeRegClass(R);

  SmallSet<Register, 16> RebasedRegisters, OldOffsets;
  SmallPtrSet<MachineInstr *, 16> EraseRebased;
  DenseMap<std::pair<Register, int64_t>, Register> RebasedOffsets;
  for (const auto &Rebase : CursorRebases) {
    auto &Use = *Rebase.Use;
    if (!Use.getOperand(Rebase.Operand).isReg() ||
        Use.getOperand(Rebase.Operand).getReg() != Rebase.Base)
      continue;
    if (!Rebase.Add && !MRI.constrainRegClass(Rebase.Cursor, &Z80::I16RegClass))
      continue;
    Use.getOperand(Rebase.Operand).setReg(Rebase.Cursor);
    Use.getOperand(Rebase.Operand).setIsKill(false);
    if (Rebase.Add) {
      Register OldOffset = Rebase.Add->getOperand(2).getReg();
      OldOffsets.insert(OldOffset);
      auto Next = std::next(Rebase.Add->getIterator());
      while (Next != Use.getParent()->end() && Next->isDebugInstr())
        ++Next;
      unsigned Indexed = 0;
      if (Next != Use.getParent()->end() && !Next->isBundled())
        switch (Next->getOpcode()) {
        case Z80::INC8p:
          Indexed = Z80::INC8o;
          break;
        case Z80::DEC8p:
          Indexed = Z80::DEC8o;
          break;
        case Z80::SET8pb:
          Indexed = Z80::SET8ob;
          break;
        case Z80::RES8pb:
          Indexed = Z80::RES8ob;
          break;
        default:
          break;
        }
      Register Address = Use.getOperand(0).getReg();
      if (Indexed && Next->getOperand(0).getReg() == Address &&
          llvm::hasNItems(MRI.use_nodbg_operands(Address), 2) &&
          llvm::all_of(MRI.def_instructions(Address),
                       [&](const auto &MI) {
                         return &MI == &Use || &MI == Rebase.Add;
                       }) &&
          MRI.constrainRegClass(Rebase.Cursor, &Z80::I16RegClass)) {
        // The field address is consumed immediately by an indexed-capable
        // update. Fold its displacement into that access, retaining the
        // shared cursor and the update's flag and memory contracts.
        auto MIB = BuildMI(*Next->getParent(), &*Next, Next->getDebugLoc(),
                           TII.get(Indexed));
        MIB.addReg(Rebase.Cursor).addImm(Rebase.Offset);
        for (unsigned N = 1; N < Next->getNumExplicitOperands(); ++N)
          MIB.add(Next->getOperand(N));
        MIB.cloneMemRefs(*Next).setMIFlags(Next->getFlags());
        MRI.markUsesInDebugValueAsUndef(Address);
        EraseRebased.insert(&Use);
        EraseRebased.insert(Rebase.Add);
        EraseRebased.insert(&*Next);
      } else if (Rebase.Offset >= -1 && Rebase.Offset <= 1) {
        if (!Rebase.Offset) {
          EraseRebased.insert(Rebase.Add);
        } else {
          Rebase.Add->setDesc(
              TII.get(Rebase.Offset == 1 ? Z80::INC16r : Z80::DEC16r));
          while (Rebase.Add->getNumOperands() > 2)
            Rebase.Add->removeOperand(2);
          Rebase.Add->setFlags(0);
        }
      } else {
        Register &Offset = RebasedOffsets[{OldOffset, Rebase.Offset}];
        if (!Offset) {
          auto *Def = MRI.getUniqueVRegDef(OldOffset);
          Offset = MRI.createVirtualRegister(&Z80::O16RegClass);
          BuildMI(*Def->getParent(), Def, Def->getDebugLoc(),
                  TII.get(Z80::LD16ri), Offset)
              .addImm(Rebase.Offset);
        }
        Rebase.Add->getOperand(2).setReg(Offset);
        Rebase.Add->getOperand(2).setIsKill(false);
        Rebase.Add->setFlags(0);
      }
    } else {
      Use.getOperand(Rebase.Operand + 1).setImm(Rebase.Offset);
    }
    RebasedRegisters.insert(Rebase.Base);
    RebasedRegisters.insert(Rebase.Cursor);
    Changed = true;
  }
  for (auto *MI : EraseRebased)
    MI->eraseFromParent();
  for (Register R : OldOffsets)
    if (MRI.use_nodbg_empty(R)) {
      MRI.markUsesInDebugValueAsUndef(R);
      MRI.getUniqueVRegDef(R)->eraseFromParent();
    }
  for (Register R : RebasedRegisters) {
    MRI.recomputeRegClass(R);
    MRI.clearKillFlags(R);
  }

  // An unobserved next-address calculation can follow the old-address read.
  // Express the read and update together so allocation need not preserve two
  // cursors. Keep the memory access in place and exclude intervening users of
  // the incremented address.
  for (auto [Load, Step] : PostLoads) {
    if (Load->getOpcode() != Z80::LD8gp)
      continue;
    Register R = Step->getOperand(0).getReg();
    // Address reuse above may introduce a use of the advanced value.
    if (llvm::any_of(
            make_range(std::next(Step->getIterator()), Load->getIterator()),
            [&](const MachineInstr &MI) {
              return !MI.isDebugInstr() &&
                     llvm::any_of(MI.operands(), [&](const MachineOperand &MO) {
                       return MO.isReg() && MO.getReg() == R;
                     });
            }))
      continue;
    auto MIB = BuildMI(*Load->getParent(), Load, Load->getDebugLoc(),
                       TII.get(Z80::LD8_POST16));
    MIB.add(Load->getOperand(0))
        .addReg(R, RegState::Define)
        .addReg(R)
        .cloneMemRefs(*Load)
        .setMIFlags(Load->getFlags());
    MIB->getOperand(0).setIsEarlyClobber(true);
    MRI.constrainRegClass(R, &Z80::A16RegClass);
    MRI.clearKillFlags(R);
    MRI.markUsesInDebugValueAsUndef(R);
    Load->eraseFromParent();
    Step->eraseFromParent();
    Changed = true;
  }

  // Materialize constants near their first local access. Shorter lifetimes
  // reduce overlapping bytes and avoid preserving coalesced values over calls.
  for (auto &MBB : MF) {
    if (llvm::none_of(MBB, [](const MachineInstr &MI) {
          return MI.getOpcode() == Z80::LD8ri ||
                 MI.getOpcode() == Z80::LD16ri || MI.getOpcode() == Z80::LD24ri;
        }))
      continue;
    SmallVector<MachineInstr *, 64> Instructions;
    SmallVector<unsigned, 4> Calls;
    for (auto &MI : MBB) {
      if (MI.isCall())
        Calls.push_back(Instructions.size());
      Instructions.push_back(&MI);
    }
    // Record each register's next access in one reverse walk. Scanning ahead
    // separately for every constant repeats operand checks in large blocks,
    // especially across inline assembly with many register operands.
    DenseMap<Register, unsigned> NextAccess;
    unsigned NextBarrier = Instructions.size();
    SmallVector<std::tuple<MachineInstr *, MachineInstr *, bool>, 8> Moves;
    for (unsigned I = Instructions.size(); I-- != 0;) {
      auto &MI = *Instructions[I];
      if ((MI.getOpcode() == Z80::LD8ri || MI.getOpcode() == Z80::LD16ri ||
           MI.getOpcode() == Z80::LD24ri) &&
          MI.getNumOperands() == 2 && MI.getOperand(1).isImm() &&
          MI.getOperand(0).getReg().isVirtual() &&
          !MI.getOperand(0).getSubReg() && !MI.isBundled()) {
        Register R = MI.getOperand(0).getReg();
        unsigned Limit = std::min(I + 65, NextBarrier);
        auto Next = NextAccess.find(R);
        if (Next != NextAccess.end() && Next->second < Limit &&
            Next->second > I + 1) {
          Moves.emplace_back(&MI, Instructions[Next->second], false);
        } else {
          if (Next != NextAccess.end())
            Limit = std::min(Limit, Next->second);
          auto Call = llvm::lower_bound(Calls, Limit);
          if (Call != Calls.begin() && *--Call > I)
            Moves.emplace_back(&MI, Instructions[*Call], true);
        }
      }
      if (MI.isTerminator() || MI.isBundled() || MI.isDebugInstr())
        NextBarrier = I;
      for (const auto &MO : MI.operands())
        if (MO.isReg() && MO.getReg().isVirtual() &&
            (MO.isDef() || MO.readsReg()))
          NextAccess[MO.getReg()] = I;
    }
    for (auto [MI, Anchor, After] : llvm::reverse(Moves)) {
      auto At = Anchor->getIterator();
      MBB.splice(After ? std::next(At) : At, &MBB, MI->getIterator());
      Changed = true;
    }
  }

  // Copy propagation can expose A after selection constrained a byte access
  // to HL/IX/IY. The accumulator forms also address BC and DE. Recover that
  // freedom before allocation, rather than copying a live pointer to an index
  // register just to store a result already in A.
  SmallSet<Register, 16> RelaxedPointers;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      unsigned PtrOp;
      if (MI.getOpcode() == Z80::LD8pg &&
          MI.getOperand(1).getReg() == Z80::A) {
        MI.setDesc(TII.get(Z80::LD8pa));
        PtrOp = 0;
      } else if (MI.getOpcode() == Z80::LD8gp &&
                 MI.getOperand(0).getReg() == Z80::A) {
        MI.setDesc(TII.get(Z80::LD8ap));
        PtrOp = 1;
      } else
        continue;
      Register Ptr = MI.getOperand(PtrOp).getReg();
      if (Ptr.isVirtual())
        RelaxedPointers.insert(Ptr);
      Changed = true;
    }
  for (Register Ptr : RelaxedPointers)
    MRI.recomputeRegClass(Ptr);

  for (MachineBasicBlock &MBB : MF) {
    for (auto MII = MBB.begin(), MIE = MBB.end(); MII != MIE;) {
      MachineInstr *MI = &*MII;
      ++MII;

      if (MI->canFoldAsLoad() && MI->mayLoad() &&
          MI->getNumExplicitDefs() == 1) {
        MachineOperand &DefMO = MI->getOperand(0);
        if (DefMO.isReg()) {
          Register DefReg = DefMO.getReg();
          if (DefReg.isVirtual() && !DefMO.getSubReg() &&
              MRI.hasOneNonDBGUser(DefReg)) {
            FoldAsLoadDefCandidates.insert(DefReg);
            continue;
          }
        }
      }

      if (!FoldAsLoadDefCandidates.empty()) {
        for (MachineOperand &MO : MI->operands()) {
          if (!MO.isReg())
            continue;
          Register Reg = MO.getReg();
          if (MO.isDef()) {
            FoldAsLoadDefCandidates.erase(Reg);
            continue;
          }
          if (!FoldAsLoadDefCandidates.count(Reg))
            continue;
          MachineInstr *DefMI = nullptr;
          MachineInstr *CopyMI = nullptr;
          Register FoldAsLoadDefReg = Reg;
          if (MachineInstr *FoldMI = TII.optimizeLoadInstr(
                  *MI, &MRI, FoldAsLoadDefReg, DefMI, CopyMI)) {
            // Update LocalMIs since we replaced MI with FoldMI and deleted
            // DefMI.
            LLVM_DEBUG(dbgs() << "Replacing: " << *MI);
            LLVM_DEBUG(dbgs() << "     With: " << *FoldMI);
                      if (MI->shouldUpdateAdditionalCallInfo())
              MF.moveAdditionalCallInfo(MI, FoldMI);
            MI->eraseFromParent();
            DefMI->eraseFromParent();
            MRI.markUsesInDebugValueAsUndef(Reg);
            FoldAsLoadDefCandidates.erase(Reg);

            // MI is replaced with FoldMI so we can continue trying to fold
            Changed = true;
            MI = FoldMI;
          }
        }
      }

      if (MI->isLoadFoldBarrier()) {
        LLVM_DEBUG(dbgs() << "Encountered load fold barrier on " << *MI);
        FoldAsLoadDefCandidates.clear();
      }
    }
  }

  struct PtrInfo {
    int64_t Imm;
    MachineInstr *CopyMI;
    MachineInstr *ImmMI;
    Register ImmReg;
    unsigned IncOpc;
  };

  DenseMap<Register, PtrInfo> PtrCache;

  auto canReach = [&](MachineBasicBlock *Start,
                      MachineBasicBlock *Target) -> bool {
    if (Start == Target)
      return true;
    SmallVector<MachineBasicBlock *, 4> Worklist;
    SmallPtrSet<MachineBasicBlock *, 8> Visited;
    Worklist.push_back(Start);
    while (!Worklist.empty()) {
      MachineBasicBlock *BB = Worklist.pop_back_val();
      if (!Visited.insert(BB).second)
        continue;
      for (MachineBasicBlock *Succ : BB->successors()) {
        if (Succ == Target)
          return true;
        Worklist.push_back(Succ);
      }
    }
    return false;
  };

  auto getPtrInfo = [&](Register PtrReg) -> std::optional<PtrInfo> {
    auto It = PtrCache.find(PtrReg);
    if (It != PtrCache.end())
      return It->second;
    if (!PtrReg.isVirtual())
      return std::nullopt;
    if (!MRI.hasOneDef(PtrReg))
      return std::nullopt;
    MachineInstr *PtrDef = MRI.getVRegDef(PtrReg);
    if (!PtrDef)
      return std::nullopt;
    MachineInstr *CopyMI = nullptr;
    MachineInstr *ImmMI = PtrDef;
    if (PtrDef->getOpcode() == TargetOpcode::COPY) {
      if (!PtrDef->getOperand(1).isReg())
        return std::nullopt;
      Register SrcReg = PtrDef->getOperand(1).getReg();
      if (!SrcReg.isVirtual())
        return std::nullopt;
      if (!MRI.hasOneDef(SrcReg))
        return std::nullopt;
      CopyMI = PtrDef;
      ImmMI = MRI.getVRegDef(SrcReg);
      if (!ImmMI)
        return std::nullopt;
    }

    unsigned IncOpc = 0;
    switch (ImmMI->getOpcode()) {
    case Z80::LD16ri:
      IncOpc = Z80::INC16r;
      break;
    case Z80::LD24ri:
      IncOpc = Z80::INC24r;
      break;
    default:
      return std::nullopt;
    }

    int64_t ImmVal = 0;
    bool FoundImm = false;
    for (const MachineOperand &Op : ImmMI->operands()) {
      if (Op.isImm()) {
        ImmVal = Op.getImm();
        FoundImm = true;
        break;
      }
      if (Op.isCImm()) {
        ImmVal = Op.getCImm()->getSExtValue();
        FoundImm = true;
        break;
      }
    }
    if (!FoundImm)
      return std::nullopt;

    Register ImmReg = ImmMI->getOperand(0).isReg()
                          ? ImmMI->getOperand(0).getReg()
                          : Register();
    PtrInfo Info{ImmVal, CopyMI, ImmMI, ImmReg, IncOpc};
    PtrCache.insert({PtrReg, Info});
    return Info;
  };

  struct StoreInfo {
    MachineInstr *MI = nullptr;
    unsigned Opcode = 0;
    Register PtrReg;
    std::optional<PtrInfo> PtrDetail;
    int64_t Addr = 0;
    bool UsesPointer = false;
    bool UsesImmValue = false;
    int64_t ImmValue = 0;
    Register ValReg;
    bool ValIsKill = false;
  };

  auto getStoreInfo = [&](MachineInstr &MI) -> std::optional<StoreInfo> {
    StoreInfo Info;
    Info.MI = &MI;
    Info.Opcode = MI.getOpcode();
    switch (Info.Opcode) {
    case Z80::LD8pg: {
      Info.UsesPointer = true;
      Info.PtrReg = MI.getOperand(0).getReg();
      auto Ptr = getPtrInfo(Info.PtrReg);
      if (!Ptr)
        return std::nullopt;
      Info.PtrDetail = Ptr;
      Info.Addr = Ptr->Imm;
      Info.ValReg = MI.getOperand(1).getReg();
      Info.ValIsKill = MI.getOperand(1).isKill();
      return Info;
    }
    case Z80::LD8pi: {
      Info.UsesPointer = true;
      Info.PtrReg = MI.getOperand(0).getReg();
      auto Ptr = getPtrInfo(Info.PtrReg);
      if (!Ptr)
        return std::nullopt;
      Info.PtrDetail = Ptr;
      Info.Addr = Ptr->Imm;
      Info.UsesImmValue = true;
      Info.ImmValue = MI.getOperand(1).getImm();
      return Info;
    }
    case Z80::LD8ma: {
      if (!MI.getOperand(0).isImm())
        return std::nullopt;
      Info.Addr = MI.getOperand(0).getImm();
      return Info;
    }
    default:
      return std::nullopt;
    }
  };

  auto getDecOpcode = [](unsigned IncOpc) {
    switch (IncOpc) {
    case Z80::INC16r:
      return Z80::DEC16r;
    case Z80::INC24r:
      return Z80::DEC24r;
    default:
      llvm_unreachable("unexpected increment opcode");
    }
  };

  for (MachineBasicBlock &MBB : MF) {
    for (auto I = MBB.begin(), E = MBB.end(); I != E;) {
      MachineInstr &SecondStore = *I;
      auto NextI = std::next(I);

      std::optional<StoreInfo> SecondInfoOpt = getStoreInfo(SecondStore);
      if (!SecondInfoOpt) {
        I = NextI;
        continue;
      }
      StoreInfo &SecondInfo = *SecondInfoOpt;

      MachineInstr *CopyToA = nullptr;
      Register ValReg;
      bool ValIsKill = false;
      int64_t ValImm = 0;
      MachineBasicBlock::iterator BaseIt;
      if (SecondInfo.Opcode == Z80::LD8ma) {
        // Expect COPY A, <reg> immediately before the absolute store.
        BaseIt = MachineBasicBlock::iterator(SecondStore);
        if (BaseIt == MBB.begin()) {
          I = NextI;
          continue;
        }
        do {
          --BaseIt;
        } while (BaseIt->isDebugInstr() && BaseIt != MBB.begin());
        CopyToA = &*BaseIt;
        if (CopyToA->isDebugInstr() || CopyToA->getOpcode() != TargetOpcode::COPY ||
            CopyToA->getOperand(0).getReg() != Z80::A ||
            !CopyToA->getOperand(1).isReg()) {
          LLVM_DEBUG(dbgs() << "[z80-prera] missing COPY to A before LD8ma\n");
          I = NextI;
          continue;
        }
        ValReg = CopyToA->getOperand(1).getReg();
        ValIsKill = CopyToA->getOperand(1).isKill();

        if (BaseIt == MBB.begin()) {
          I = NextI;
          continue;
        }
        do {
          --BaseIt;
        } while (BaseIt->isDebugInstr() && BaseIt != MBB.begin());
      } else {
        // Base store should be immediately before the second store.
        BaseIt = MachineBasicBlock::iterator(SecondStore);
        if (BaseIt == MBB.begin()) {
          I = NextI;
          continue;
        }
        do {
          --BaseIt;
        } while (BaseIt->isDebugInstr() && BaseIt != MBB.begin());

        if (SecondInfo.UsesImmValue) {
          ValImm = SecondInfo.ImmValue;
        } else if (SecondInfo.UsesPointer && SecondInfo.Opcode == Z80::LD8pg) {
          ValReg = SecondStore.getOperand(1).getReg();
          ValIsKill = SecondStore.getOperand(1).isKill();
        }
      }

      MachineInstr &BaseStore = *BaseIt;
      std::optional<StoreInfo> BaseInfoOpt = getStoreInfo(BaseStore);
      if (!BaseInfoOpt || !BaseInfoOpt->UsesPointer) {
        I = NextI;
        continue;
      }
      StoreInfo &BaseInfo = *BaseInfoOpt;

      if (!BaseInfo.PtrDetail) {
        I = NextI;
        continue;
      }
      int64_t BaseAddr = BaseInfo.Addr;
      int64_t SecondAddr = SecondInfo.Addr;
      int64_t Delta = SecondAddr - BaseAddr;
      if (Delta != 1 && Delta != -1) {
        I = NextI;
        continue;
      }

      Register PtrBase = BaseInfo.PtrReg;
      std::optional<PtrInfo> SecondPtrInfo = SecondInfo.PtrDetail;

      // A pointer used earlier in this block can be live around a backedge.
      // Preserve that original value as well as later local/successor uses.
      bool PtrUsedLater = LIS.hasInterval(PtrBase) &&
                          LIS.isLiveOutOfMBB(LIS.getInterval(PtrBase), &MBB);
      for (auto ScanI = NextI; ScanI != E && !PtrUsedLater; ++ScanI) {
        if (ScanI->isDebugInstr())
          continue;
        for (const MachineOperand &MO : ScanI->operands())
          if (MO.isReg() && MO.getReg() == PtrBase) {
            PtrUsedLater = true;
            break;
          }
      }
      if (!PtrUsedLater)
        for (MachineInstr &UseMI : MRI.use_instructions(PtrBase)) {
          if (&UseMI == &BaseStore || &UseMI == &SecondStore)
            continue;
          MachineBasicBlock *UseBB = UseMI.getParent();
          if (UseBB != &MBB && canReach(&MBB, UseBB)) {
            PtrUsedLater = true;
            break;
          }
        }

      unsigned IncOpc = BaseInfo.PtrDetail->IncOpc;
      unsigned StepOpc = Delta > 0 ? IncOpc : getDecOpcode(IncOpc);
      unsigned RestoreOpc = Delta > 0 ? getDecOpcode(IncOpc) : IncOpc;

      if (CopyToA) {
        bool AUsedLater = false;
        auto ScanI = std::next(MachineBasicBlock::iterator(SecondStore));
        for (; ScanI != MBB.end(); ++ScanI) {
          if (ScanI->isDebugInstr())
            continue;
          if (ScanI->definesRegister(Z80::A, &TRI))
            break;
          if (ScanI->readsRegister(Z80::A, &TRI)) {
            AUsedLater = true;
            break;
          }
        }

        if (!AUsedLater && ScanI == MBB.end()) {
          LiveRegUnits LiveOutUnits(TRI);
          LiveOutUnits.addLiveOuts(MBB);
          if (!LiveOutUnits.available(Z80::A))
            AUsedLater = true;
        }

        if (AUsedLater) {
          I = NextI;
          continue;
        }
      }

      BaseStore.getOperand(0).setIsKill(false);

      BuildMI(MBB, MachineBasicBlock::iterator(SecondStore),
              SecondStore.getDebugLoc(), TII.get(StepOpc), PtrBase)
          .addReg(PtrBase);

      LLVM_DEBUG(dbgs() << "[z80-prera] Rewriting store pair: base=" << BaseAddr
                        << " second=" << SecondAddr << " delta=" << Delta
                        << "\n");

      MachineInstrBuilder NewStore;
      RegState PtrFlags =
          getKillRegState(PtrBase.isPhysical() && !PtrUsedLater);
      switch (SecondInfo.Opcode) {
      case Z80::LD8ma: {
        NewStore = BuildMI(MBB, MachineBasicBlock::iterator(SecondStore),
                           SecondStore.getDebugLoc(), TII.get(Z80::LD8pg))
                       .addReg(PtrBase, PtrFlags);
        NewStore.addReg(ValReg, ValIsKill ? RegState::Kill : RegState::NoFlags);
        break;
      }
      case Z80::LD8pi: {
        NewStore = BuildMI(MBB, MachineBasicBlock::iterator(SecondStore),
                           SecondStore.getDebugLoc(), TII.get(Z80::LD8pi))
                       .addReg(PtrBase, PtrFlags)
                       .addImm(ValImm);
        break;
      }
      case Z80::LD8pg: {
        Register Src = SecondStore.getOperand(1).getReg();
        bool SrcKill = SecondStore.getOperand(1).isKill();
        NewStore =
            BuildMI(MBB, MachineBasicBlock::iterator(SecondStore),
                    SecondStore.getDebugLoc(), TII.get(Z80::LD8pg))
                .addReg(PtrBase, PtrFlags)
                .addReg(Src, SrcKill ? RegState::Kill : RegState::NoFlags);
        break;
      }
      default:
        llvm_unreachable("Unexpected store opcode");
      }
      NewStore.cloneMemRefs(SecondStore);

      SecondStore.eraseFromParent();
      if (CopyToA)
        CopyToA->eraseFromParent();

      if (SecondInfo.UsesPointer && SecondInfo.PtrReg && SecondInfo.PtrReg != PtrBase &&
          MRI.use_empty(SecondInfo.PtrReg)) {
        if (SecondPtrInfo) {
          if (SecondPtrInfo->CopyMI)
            SecondPtrInfo->CopyMI->eraseFromParent();
          if (SecondPtrInfo->ImmMI && MRI.use_empty(SecondPtrInfo->ImmMI->getOperand(0).getReg()))
            SecondPtrInfo->ImmMI->eraseFromParent();
        }
      }

      if (PtrUsedLater) {
        MachineInstr *StoreMI = NewStore.getInstr();
        BuildMI(MBB, std::next(MachineBasicBlock::iterator(StoreMI)),
                StoreMI->getDebugLoc(), TII.get(RestoreOpc), PtrBase)
            .addReg(PtrBase);
      }

      Changed = true;
      I = NextI;
      continue;
    }
  }

  Changed |= reuseIncomingCursorCopies(MF);
  Changed |= coalesceCursorUpdates(MF);
  Changed |= trimOverwrittenCopyLanes(MF);
  Changed |= separateStableLanes(MF, Z80::sub_high);
  Changed |= separateStableLanes(MF, Z80::sub_low);
  Changed |= completeLowByteCopies(MF);
  Changed |= sinkIncomingCopies(MF);
  Changed |= sinkAccumulatorCaptures(MF);
  Changed |= shareAbsoluteByteAddresses(MF, Dominators);
  Changed |= isolateIndexedOperands(MF);
  Changed |= retainPreservedArguments(MF);
  Changed |= selectBankInstructions(MF);
  Changed |= retainBankConstants(MF);
  identifySingleBankRegion(MF);
  Changed |= delayCopiedPairSteps(MF);
  return Changed;
}

char Z80MachinePreRAOptimization::ID = 0;
INITIALIZE_PASS_BEGIN(Z80MachinePreRAOptimization, DEBUG_TYPE,
                      "Optimize Z80 machine instrs before regalloc", false, false)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_END(Z80MachinePreRAOptimization, DEBUG_TYPE,
                    "Optimize Z80 machine instrs before regalloc", false, false)

FunctionPass *llvm::createZ80MachinePreRAOptimizationPass() {
  return new Z80MachinePreRAOptimization();
}

char Z80PrepareLiveRanges::ID = 0;
INITIALIZE_PASS_BEGIN(Z80PrepareLiveRanges, "z80-prepare-live-ranges",
                      "Prepare Z80 live ranges for allocation", false, false)
INITIALIZE_PASS_DEPENDENCY(SlotIndexesWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LiveIntervalsWrapperPass)
INITIALIZE_PASS_END(Z80PrepareLiveRanges, "z80-prepare-live-ranges",
                    "Prepare Z80 live ranges for allocation", false, false)
FunctionPass *llvm::createZ80PrepareLiveRangesPass() {
  return new Z80PrepareLiveRanges();
}
