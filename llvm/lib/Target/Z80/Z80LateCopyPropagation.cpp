//===-- Z80LateCopyPropagation.cpp - Reuse physical byte values ------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
// Pseudo expansion and bank-region allocation can leave repeated byte moves.
// Track value identity in physical byte registers, including exchanges, to
// reuse copies and cheaper memory addresses. A single predecessor can supply a
// known byte on entry to a block. In loops with balanced exchanges,
// track the two banks separately to keep invariant addresses in primary pairs.
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80RepeatedImmediate.h"
#include "Z80Subtarget.h"
#include "Z80Timing.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterUsageInfo.h"
#include "llvm/Support/MathExtras.h"
#include <array>

using namespace llvm;
#define DEBUG_TYPE "z80-late-copy"
STATISTIC(NumRedundantMoves, "Redundant physical Z80 byte moves removed");
STATISTIC(NumAddressReuses,
          "Z80 memory accesses using an equivalent primary pair");
STATISTIC(NumUnusedMoves, "Unused physical Z80 byte moves removed");

namespace {
/// Track byte identities after pseudo expansion to eliminate redundant
/// copies and reuse equivalent address registers within each block.
class Z80LateCopyPropagation final : public MachineFunctionPass {
public:
  static char ID;
  Z80LateCopyPropagation() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override { return "Z80 late byte copy reuse"; }
  MachineFunctionProperties getRequiredProperties() const override {
    return MachineFunctionProperties().setNoVRegs();
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addUsedIfAvailable<PhysicalRegisterUsageInfoWrapperLegacy>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // namespace

static bool emptyBarrier(const MachineInstr &MI) {
  return MI.getOpcode() == TargetOpcode::INLINEASM &&
         !MI.getOperand(0).getSymbolName()[0] &&
         llvm::all_of(drop_begin(MI.operands(), 2),
                      [](const MachineOperand &MO) { return MO.isMetadata(); });
}

static bool absoluteAccess(const MachineInstr &MI) {
  return (MI.getOpcode() == Z80::LD8ma || MI.getOpcode() == Z80::LD8am) &&
         MI.getOperand(0).isImm() && MI.getNumOperands() == 2 &&
         !MI.isBundled();
}

// A balanced EXX region restores the primary pair even if the instructions
// inside it modify the corresponding alternate pair. Check both register
// names because a bank transfer can access the inactive pair as well.
static bool availableInLoop(MachineLoop &L, MCRegister R,
                            const Z80RegisterInfo &TRI,
                            const MachineInstr *Load,
                            SmallVectorImpl<MachineInstr *> *Accesses) {
  MCRegister Alt = R == Z80::HL   ? Z80::HL_ALT
                   : R == Z80::DE ? Z80::DE_ALT
                                  : Z80::BC_ALT;
  bool Banked = false;
  for (auto *BB : L.blocks()) {
    bool Swapped = false, Defined = false;
    for (auto &MI : *BB) {
      if (MI.isDebugInstr() || emptyBarrier(MI))
        continue;
      if (MI.isBundled() || MI.isCall() || MI.isReturn() || MI.isInlineAsm())
        return false;
      if (MI.getOpcode() == Z80::EXX16) {
        Swapped = !Swapped;
        Banked = true;
        continue;
      }
      if (&MI == Load) {
        if (Swapped)
          return false;
        Defined = true;
        continue;
      }
      if (Swapped) {
        if (MI.isTerminator() || MI.readsRegister(Alt, &TRI) ||
            MI.modifiesRegister(Alt, &TRI))
          return false;
      } else {
        if (MI.modifiesRegister(R, &TRI) ||
            (!Defined && MI.readsRegister(R, &TRI)))
          return false;
        if (Accesses && absoluteAccess(MI))
          Accesses->push_back(&MI);
      }
    }
    if (Swapped)
      return false;
    for (auto *Succ : BB->successors())
      if (!L.contains(Succ))
        for (auto LI : Succ->liveins())
          if (TRI.regsOverlap(LI.PhysReg, R))
            return false;
  }
  return Banked;
}

static void keepLive(MachineLoop &L, MCRegister R, const Z80RegisterInfo &TRI) {
  for (auto *BB : L.blocks()) {
    if (!BB->isLiveIn(R))
      BB->addLiveIn(R);
    for (auto &MI : *BB)
      MI.clearRegisterKills(R, &TRI);
  }
}

static bool followsEnable(const MachineBasicBlock &BB,
                          MachineBasicBlock::const_iterator At) {
  auto Emits = [](const MachineInstr &MI) {
    return !MI.isMetaInstruction() && !emptyBarrier(MI) &&
           MI.getOpcode() != TargetOpcode::CYCLE_LABEL &&
           MI.getOpcode() != TargetOpcode::CYCLE_AT;
  };
  while (At != BB.begin()) {
    const auto &MI = *--At;
    if (Emits(MI))
      return MI.getOpcode() == Z80::EI;
  }
  return llvm::any_of(BB.predecessors(), [&](const MachineBasicBlock *Pred) {
    for (auto &MI : reverse(*Pred))
      if (Emits(MI))
        return MI.getOpcode() == Z80::EI;
    return true;
  });
}

// Two absolute byte accesses save four bytes in exchange for a three-byte
// immediate. Leave the accesses themselves in place, including volatile I/O.
static bool cacheAddress(MachineLoop &L, MachineBasicBlock &Pre,
                         const Z80RegisterInfo &TRI, const Z80InstrInfo &TII,
                         ArrayRef<uint32_t> Mask) {
  auto &F = Pre.getParent()->getFunction();
  if (F.hasFnAttribute("interrupt") || !llvm::any_of(Pre, absoluteAccess))
    return false;
  for (MCRegister R : {Z80::BC, Z80::DE, Z80::HL}) {
    // The caller may already rely on preservation of either byte through IPRA.
    if (!F.doesNotReturn() &&
        (Mask.empty() ||
         !MachineOperand::clobbersPhysReg(Mask.data(),
                                          TRI.getSubReg(R, Z80::sub_low)) ||
         !MachineOperand::clobbersPhysReg(Mask.data(),
                                          TRI.getSubReg(R, Z80::sub_high))))
      continue;
    SmallVector<MachineInstr *> Accesses;
    if (!availableInLoop(L, R, TRI, nullptr, &Accesses) || Accesses.empty())
      continue;
    for (auto &MI : reverse(Pre)) {
      if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
          MI.modifiesRegister(R, &TRI) || MI.readsRegister(R, &TRI))
        break;
      if (!absoluteAccess(MI) || followsEnable(Pre, MI))
        continue;
      int64_t Address = MI.getOperand(0).getImm();
      if (!llvm::any_of(Accesses, [&](auto *Use) {
            return Use->getOperand(0).getImm() == Address;
          }))
        continue;
      BuildMI(Pre, MI, MI.getDebugLoc(), TII.get(Z80::LD16ri), R)
          .addImm(Address);
      Accesses.push_back(&MI);
      for (auto *Use : Accesses) {
        if (Use->getOperand(0).getImm() != Address)
          continue;
        auto &BB = *Use->getParent();
        if (Use->getOpcode() == Z80::LD8am)
          BuildMI(BB, Use, Use->getDebugLoc(), TII.get(Z80::LD8ap), Z80::A)
              .addReg(R)
              .cloneMemRefs(*Use);
        else
          BuildMI(BB, Use, Use->getDebugLoc(), TII.get(Z80::LD8pa))
              .addReg(R)
              .addReg(Z80::A)
              .cloneMemRefs(*Use);
        Use->eraseFromParent();
      }
      keepLive(L, R, TRI);
      return true;
    }
  }
  return false;
}

static bool preservesByte(const MachineInstr &MI, MCRegister R,
                          const Z80RegisterInfo &TRI) {
  if (MI.isDebugInstr())
    return true;
  if (MI.isBundled() || MI.isInlineAsm() || MI.getOpcode() == Z80::EXX16 ||
      MI.getOpcode() == Z80::EXX24)
    return false;
  if (MI.isCall() && !llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
        return MO.isRegMask();
      }))
    return false;
  return !MI.modifiesRegister(R, &TRI);
}

static bool reuseLoopByte(MachineLoop &L, MachineBasicBlock &Pre,
                          const Z80RegisterInfo &TRI) {
  auto &Header = *L.getHeader();
  bool Changed = false;
  for (auto &Load : make_early_inc_range(Header)) {
    if (Load.getOpcode() != Z80::LD8ri || Load.getNumOperands() != 2 ||
        !Load.getOperand(1).isImm() || Load.isBundled() ||
        Load.getPreInstrSymbol() || Load.getPostInstrSymbol() ||
        Load.getFlag(MachineInstr::FrameSetup) ||
        Load.getFlag(MachineInstr::FrameDestroy) || followsEnable(Header, Load))
      continue;
    MCRegister R = Load.getOperand(0).getReg();
    if (!Z80::G8RegClass.contains(R))
      continue;
    auto Def = llvm::find_if(reverse(Pre), [&](const MachineInstr &MI) {
      return !preservesByte(MI, R, TRI);
    });
    bool Reuse = Def != Pre.rend() && !Def->isBundled() &&
                 Def->getOpcode() == Z80::LD8ri &&
                 Def->getOperand(0).getReg() == R &&
                 Def->getOperand(1).isIdenticalTo(Load.getOperand(1));
    auto At = Pre.getFirstTerminator();
    if (!Reuse) {
      // The first iteration may read the incoming byte before the load.
      auto Prefix =
          make_range(Header.begin(), MachineBasicBlock::iterator(Load));
      if ((At != Pre.end() &&
           (At->getOpcode() != Z80::JQ || At->getNumOperands() != 1)) ||
          followsEnable(Pre, At) ||
          llvm::any_of(Prefix, [&](const MachineInstr &MI) {
            return MI.isTerminator() || MI.readsRegister(R, &TRI);
          }))
        continue;
    }

    // A byte of an address can survive a call even when the other byte
    // advances. Every backedge must carry the preheader's value.
    if (!llvm::all_of(L.blocks(), [&](MachineBasicBlock *BB) {
          return !BB->hasAddressTaken() && !BB->isEHPad() &&
                 !BB->isInlineAsmBrIndirectTarget() &&
                 llvm::all_of(*BB, [&](const MachineInstr &MI) {
                   return &MI == &Load || preservesByte(MI, R, TRI);
                 });
        }))
      continue;
    if (Reuse) {
      Def->getOperand(0).setIsDead(false);
      for (auto I = Pre.rbegin(); I != Def; ++I)
        I->clearRegisterKills(R, &TRI);
      Load.eraseFromParent();
    } else {
      Pre.splice(At, &Header, Load);
      Load.getOperand(0).setIsDead(false);
    }
    keepLive(L, R, TRI);
    Changed = true;
  }
  return Changed;
}

static bool cacheLoopImmediate(MachineLoop &L, MachineBasicBlock &Pre,
                               const Z80RegisterInfo &TRI,
                               const Z80InstrInfo &TII,
                               ArrayRef<uint32_t> Mask) {
  auto &MF = *Pre.getParent();
  auto &F = MF.getFunction();
  if (F.hasFnAttribute("interrupt") || (!F.doesNotReturn() && Mask.empty()) ||
      MF.getSubtarget<Z80Subtarget>().getTuneCPU() != "z80")
    return false;

  auto Uses = Z80::repeatedImmediate(*L.getHeader());
  if (Uses.empty())
    return false;

  for (MCRegister R : {Z80::B, Z80::C, Z80::D, Z80::E, Z80::H, Z80::L}) {
    if (MF.getRegInfo().isReserved(R) ||
        (!F.doesNotReturn() &&
         !MachineOperand::clobbersPhysReg(Mask.data(), R)))
      continue;
    if (!llvm::all_of(L.blocks(), [&](MachineBasicBlock *BB) {
          if (BB->hasAddressTaken() || BB->isEHPad() ||
              BB->isInlineAsmBrIndirectTarget())
            return false;
          for (auto *Succ : BB->successors())
            if (!L.contains(Succ))
              for (auto LI : Succ->liveins())
                if (TRI.regsOverlap(LI.PhysReg, R))
                  return false;
          return llvm::all_of(*BB, [&](const MachineInstr &MI) {
            return preservesByte(MI, R, TRI) && !MI.readsRegister(R, &TRI);
          });
        }))
      continue;
    BuildMI(Pre, Pre.getFirstTerminator(), DebugLoc(), TII.get(Z80::LD8ri), R)
        .add(Uses.front()->getOperand(0));
    Z80::useRegisterOperand(Uses, R, TII);
    keepLive(L, R, TRI);
    return true;
  }
  return false;
}

static bool hasTimedWork(const MachineBasicBlock &BB,
                         const MachineModuleInfo &MMI) {
  for (auto &MI : BB) {
    if (MI.getOpcode() == TargetOpcode::CYCLE_AT)
      return true;
    if (MI.getOpcode() != Z80::CALL16 || !MI.getOperand(0).isGlobal())
      continue;
    auto *F = dyn_cast<Function>(MI.getOperand(0).getGlobal());
    auto *Body = F ? MMI.getMachineFunction(*F) : nullptr;
    if (Body && Body->size() == 1 &&
        llvm::any_of(Body->front(), [](const MachineInstr &I) {
          return I.getOpcode() == TargetOpcode::CYCLE_AT;
        }))
      return true;
  }
  return false;
}

// LDI advances both pointers and decrements BC. Counting bytes across the
// loop lets the header test BC even when work before the test clobbers F.
static bool countCopyBytes(MachineLoop &L, MachineBasicBlock &Pre,
                           const MachineModuleInfo &MMI,
                           const Z80RegisterInfo &TRI,
                           const Z80InstrInfo &TII) {
  auto *Header = L.getHeader();
  auto *Latch = L.getLoopLatch();
  if (L.getNumBlocks() != 2 || !Latch || Latch->size() != 4 ||
      Header->succ_size() != 2 || !Header->isLayoutSuccessor(Latch) ||
      Latch->pred_size() != 1 || Latch->succ_size() != 1 ||
      Header->size() < 3 || Latch->hasAddressTaken() ||
      Header->hasAddressTaken())
    return false;

  auto Unsafe = [](const MachineInstr &MI) {
    return MI.isBundled() || MI.getPreInstrSymbol() ||
           MI.getPostInstrSymbol() || MI.getFlag(MachineInstr::FrameSetup) ||
           MI.getFlag(MachineInstr::FrameDestroy);
  };
  if (llvm::any_of(*Latch, Unsafe) || llvm::any_of(*Header, Unsafe))
    return false;

  auto I = Latch->begin();
  auto &Load = *I++, &Copy = *I++, &Dec = *I++;
  if (Load.getOpcode() != Z80::LD16ri ||
      Load.getOperand(0).getReg() != Z80::BC || !Load.getOperand(1).isImm() ||
      Copy.getOpcode() != Z80::LDIR16 || Dec.getOpcode() != Z80::DEC8r ||
      I->getOpcode() != Z80::JQ || Copy.hasOrderedMemoryRef() ||
      Load.getNumOperands() != 2 || Copy.getNumOperands() != 7 ||
      Dec.getNumOperands() != 3)
    return false;
  MCRegister Counter = Dec.getOperand(0).getReg();
  if (Copy.modifiesRegister(Counter, &TRI) || Counter == Z80::A ||
      !Header->isLiveIn(Counter) || !Latch->isLiveIn(Counter))
    return false;
  auto J = Header->end();
  auto &Branch = *--J, &Test = *--J, &Move = *--J;
  if (Branch.getOpcode() != Z80::JQCC ||
      Branch.getOperand(1).getImm() != Z80::COND_Z ||
      Branch.getOperand(0).getMBB() == Latch ||
      Test.getOpcode() != Z80::OR8aa || Test.getNumOperands() != 2 ||
      (Move.getOpcode() != Z80::LD8gg && Move.getOpcode() != Z80::LD8yy) ||
      Move.getNumOperands() != 2 || Move.getOperand(0).getReg() != Z80::A ||
      Move.getOperand(1).getReg() != Counter)
    return false;

  auto *Exit = Branch.getOperand(0).getMBB();
  // The new zero test produces the same branch decision, but the other
  // flags and the byte in A can differ on both paths.
  for (auto *BB : {Header, Exit})
    for (auto LI : BB->liveins())
      if (TRI.regsOverlap(LI.PhysReg, Z80::F) ||
          TRI.regsOverlap(LI.PhysReg, Z80::A) ||
          TRI.regsOverlap(LI.PhysReg, Z80::BC) ||
          (BB == Exit && TRI.regsOverlap(LI.PhysReg, Counter)))
        return false;
  for (auto &MI : make_range(Header->begin(), J))
    if (MI.isTerminator() || MI.isInlineAsm() || MI.getOpcode() == Z80::EXX16 ||
        (MI.isCall() &&
         !llvm::any_of(MI.operands(),
                       [](auto &MO) { return MO.isRegMask(); })) ||
        MI.readsRegister(Counter, &TRI) || MI.modifiesRegister(Counter, &TRI) ||
        MI.readsRegister(Z80::BC, &TRI) || MI.modifiesRegister(Z80::BC, &TRI))
      return false;

  MachineInstr *Init = nullptr;
  for (auto &MI : reverse(Pre)) {
    if (MI.getOpcode() == Z80::LD8ri && MI.getOperand(0).getReg() == Counter &&
        MI.getOperand(1).isImm() && MI.getNumOperands() == 2 && !Unsafe(MI)) {
      Init = &MI;
      break;
    }
    if (Unsafe(MI) || MI.isInlineAsm() || MI.isCall() ||
        MI.getOpcode() == Z80::EI || MI.getOpcode() == Z80::DI ||
        MI.getOpcode() == TargetOpcode::CYCLE_AT ||
        MI.getOpcode() == TargetOpcode::CYCLE_LABEL ||
        MI.readsRegister(Counter, &TRI) || MI.modifiesRegister(Counter, &TRI))
      return false;
  }
  if (!Init || followsEnable(Pre, MachineBasicBlock::iterator(Init)))
    return false;

  auto &MF = *Header->getParent();
  unsigned Trips = uint8_t(Init->getOperand(1).getImm());
  uint64_t Bytes = Load.getOperand(1).getImm();
  if (Trips < 2 || !Bytes || Bytes > 16 || MF.getFunction().hasOptNone())
    return false;
  // The LD BC moves out of the loop. Each LDI occupies two bytes, and
  // the test becomes LD A,B followed by OR C.
  unsigned OldSize =
      TII.getInstSizeInBytes(*Init) + TII.getInstSizeInBytes(Dec) +
      TII.getInstSizeInBytes(Move) + TII.getInstSizeInBytes(Test) +
      TII.getInstSizeInBytes(Copy);
  unsigned NewSize = 2 * Bytes + 2;
  if (NewSize > OldSize && MF.getFunction().hasOptSize() &&
      !hasTimedWork(*Header, MMI))
    return false;
  Z80::Timing Time(MF.getSubtarget<Z80Subtarget>());
  if (!Time.available() || Time.repeat(Bytes) + Time.loadPairImmediate() <=
                               Bytes * Time.cycles(Z80::LDI16))
    return false;

  BuildMI(Pre, Pre.getFirstTerminator(), Init->getDebugLoc(),
          TII.get(Z80::LD16ri), Z80::BC)
      .addImm(Trips * Bytes);
  BuildMI(*Header, J, Move.getDebugLoc(), TII.get(Z80::LD8gg), Z80::A)
      .addReg(Z80::B);
  BuildMI(*Header, J, Test.getDebugLoc(), TII.get(Z80::OR8ar)).addReg(Z80::C);
  for (unsigned N = 0; N < Bytes; ++N)
    BuildMI(*Latch, Copy, Copy.getDebugLoc(), TII.get(Z80::LDI16))
        .cloneMemRefs(Copy);
  for (auto *MI : {Init, &Move, &Test, &Load, &Copy, &Dec})
    MI->eraseFromParent();
  for (auto *BB : {Header, Latch}) {
    BB->removeLiveIn(Counter);
    BB->addLiveIn(Z80::BC);
  }
  return true;
}

// A loop can retain a byte in the register that uses it when the latch
// copies it back and no exit needs the original register. An immediate
// can stay in its register if the loop preserves it across every exchange.
static bool carryLoopByte(MachineLoop &L, MachineBasicBlock &Pre,
                          const Z80RegisterInfo &TRI) {
  if (L.getNumBlocks() != 1)
    return false;
  auto &BB = *L.getHeader();
  if (BB.hasAddressTaken() || BB.isEHPad() || BB.isInlineAsmBrIndirectTarget())
    return false;
  const auto &MRI = BB.getParent()->getRegInfo();
  if (llvm::none_of(BB, [](const MachineInstr &MI) {
        return MI.getOpcode() == Z80::EXX16;
      }))
    return false;
  auto Alternate = Z80RegisterInfo::getExchangedByte;
  bool Changed = false;
  SmallSet<MCRegister, 6> Seen;
  for (auto &Load : make_early_inc_range(BB)) {
    bool Copy = Load.getOpcode() == Z80::LD8gg;
    if ((!Copy && Load.getOpcode() != Z80::LD8ri) || Load.isBundled() ||
        Load.getNumOperands() != 2 || Load.getFlag(MachineInstr::FrameSetup) ||
        Load.getFlag(MachineInstr::FrameDestroy))
      continue;
    MCRegister Dst = Load.getOperand(0).getReg();
    if ((!Copy && !Load.getOperand(1).isImm()) || MRI.isReserved(Dst) ||
        !Alternate(Dst) || !Seen.insert(Dst).second || followsEnable(BB, Load))
      continue;
    MCRegister Src;
    if (Copy) {
      Src = Load.getOperand(1).getReg();
      if (MRI.isReserved(Src) || !Alternate(Src) || Src == Dst ||
          Load.getOperand(1).isUndef())
        continue;
    }
    bool Swapped = false, Found = false;
    MachineInstr *Save = nullptr;
    SmallVector<MachineInstr *, 4> Exchanges;
    auto Legal = [&](MachineInstr &MI) {
      if (MI.isDebugInstr() || emptyBarrier(MI))
        return true;
      if (MI.isCall() || MI.isReturn() || MI.isInlineAsm() || MI.isBundled())
        return false;
      if (MI.getOpcode() == Z80::EXX16) {
        if (Copy) {
          MCRegister S = Swapped ? Alternate(Src) : Src;
          for (const auto &MO : MI.all_uses())
            if (MO.readsReg() && MO.getReg() != S &&
                TRI.regsOverlap(MO.getReg(), S))
              return false;
        }
        Exchanges.push_back(&MI);
        Swapped = !Swapped;
        return true;
      }
      if (&MI == &Load) {
        Found = true;
        return !Swapped;
      }
      if (Copy && Found && !Swapped && !Save && MI.getOpcode() == Z80::LD8gg &&
          MI.getNumOperands() == 2 && MI.getOperand(0).getReg() == Src &&
          MI.getOperand(1).getReg() == Dst && !MI.getOperand(1).isUndef()) {
        Save = &MI;
        return Load.getNextNode() != &MI && !followsEnable(BB, MI) &&
               !MI.getFlag(MachineInstr::FrameSetup) &&
               !MI.getFlag(MachineInstr::FrameDestroy);
      }
      if (MI.isTerminator() && (Swapped || !Found || (Copy && !Save)))
        return false;
      MCRegister D = Swapped ? Alternate(Dst) : Dst;
      if ((!Found && MI.readsRegister(D, &TRI)) ||
          ((!Found || !Copy || Save) && MI.modifiesRegister(D, &TRI)))
        return false;
      if (!Copy)
        return true;
      MCRegister S = Swapped ? Alternate(Src) : Src;
      return !MI.readsRegister(S, &TRI) && !MI.modifiesRegister(S, &TRI);
    };
    if (!llvm::all_of(BB, Legal) || Swapped || (Copy && !Save))
      continue;
    if (Copy && llvm::any_of(BB.successors(), [&](MachineBasicBlock *Succ) {
          return Succ != &BB && llvm::any_of(Succ->liveins(), [&](auto LI) {
                   return TRI.regsOverlap(LI.PhysReg, Src);
                 });
        }))
      continue;
    if (Save) {
      if (llvm::any_of(BB.liveins(), [&](auto LI) {
            return LI.PhysReg != Src && TRI.regsOverlap(LI.PhysReg, Src);
          }))
        continue;
      Save->eraseFromParent();
      BB.removeLiveIn(Src);
    }
    Pre.splice(Pre.getFirstTerminator(), &BB, Load);
    Load.getOperand(0).setIsDead(false);
    keepLive(L, Dst, TRI);
    for (auto *MI : Exchanges) {
      MCRegister R = Swapped ? Alternate(Dst) : Dst;
      if (Copy) {
        MCRegister S = Swapped ? Alternate(Src) : Src;
        for (auto &MO : MI->all_uses())
          if (MO.getReg() == S)
            MO.setIsUndef(true);
      }
      TRI.addExchangeUse(*MI, R);
      Swapped = !Swapped;
    }
    Changed = true;
  }
  return Changed;
}

// Bias the initial count by one step so that updating the counter also
// tests for the last iteration. Only the zero flag may escape the test.
static bool foldLoopCounter(MachineLoop &L, MachineBasicBlock &Pre,
                            const Z80RegisterInfo &TRI) {
  auto *Head = L.getHeader();
  auto *Latch = L.getLoopLatch();
  if (L.getNumBlocks() != 2 || !Latch || Latch->succ_size() != 1 ||
      Latch->pred_size() != 1 || Head->succ_size() != 2 || Head->size() < 3 ||
      Latch->size() < 2 || !Head->isLayoutSuccessor(Latch) ||
      Head->isInlineAsmBrIndirectTarget() ||
      Latch->isInlineAsmBrIndirectTarget() || Head->hasAddressTaken() ||
      Latch->hasAddressTaken() || Head->isEHPad() || Latch->isEHPad())
    return false;
  auto I = Head->end();
  auto &Branch = *--I, &Test = *--I, &Copy = *--I;
  if (Branch.getOpcode() != Z80::JQCC || Branch.getNumOperands() != 3 ||
      Branch.getOperand(1).getImm() != Z80::COND_Z ||
      Branch.getOperand(0).getMBB() == Latch ||
      Test.getOpcode() != Z80::OR8aa || Test.getNumOperands() != 2 ||
      Copy.getOpcode() != Z80::LD8gg || Copy.getNumOperands() != 2 ||
      Copy.getOperand(0).getReg() != Z80::A || Copy.getOperand(1).isUndef() ||
      followsEnable(*Head, I))
    return false;
  MCRegister R = Copy.getOperand(1).getReg();
  auto Step = std::prev(Latch->end(), 2);
  bool Inc = Step->getOpcode() == Z80::INC8r;
  if ((!Inc && Step->getOpcode() != Z80::DEC8r) ||
      Step->getNumOperands() != 3 || Step->getOperand(0).getReg() != R ||
      Step->getOperand(1).isUndef() || Latch->back().getOpcode() != Z80::JQ ||
      Latch->back().getNumOperands() != 1 || !Z80::G8RegClass.contains(R) ||
      R == Z80::A || followsEnable(*Latch, Step))
    return false;
  auto *Exit = Branch.getOperand(0).getMBB();
  for (auto *BB : {Head, Latch, Exit})
    for (auto LI : BB->liveins())
      if (TRI.regsOverlap(LI.PhysReg, Z80::AF) ||
          (BB == Exit && TRI.regsOverlap(LI.PhysReg, R)))
        return false;
  for (auto *BB : {Head, Latch})
    for (auto &MI : *BB) {
      if (MI.isBundled() || MI.getPreInstrSymbol() || MI.getPostInstrSymbol() ||
          MI.getFlag(MachineInstr::FrameSetup) ||
          MI.getFlag(MachineInstr::FrameDestroy))
        return false;
      if (MI.isTerminator() && &MI != &BB->back())
        return false;
      if (&MI != &Copy && &MI != &*Step && !MI.isDebugInstr() &&
          (!preservesByte(MI, R, TRI) || MI.readsRegister(R, &TRI)))
        return false;
    }
  for (auto &MI : reverse(Pre)) {
    if (MI.isDebugInstr())
      continue;
    if (MI.getOpcode() == Z80::LD8ri && MI.getOperand(0).getReg() == R &&
        MI.getOperand(1).isImm() && MI.getNumOperands() == 2 &&
        !MI.isBundled()) {
      auto &Count = MI.getOperand(1);
      Count.setImm(SignExtend64<8>(uint64_t(Count.getImm()) + (Inc ? -1 : 1)));
      Step->clearFlag(MachineInstr::NoSWrap);
      Step->clearFlag(MachineInstr::NoUWrap);
      Step->getOperand(0).setIsDead(false);
      Step->getOperand(2).setIsDead(false);
      Head->splice(I, Latch, Step);
      Copy.eraseFromParent();
      Test.eraseFromParent();
      return true;
    }
    if (!preservesByte(MI, R, TRI) || MI.readsRegister(R, &TRI))
      break;
  }
  return false;
}

// A busy wait can absorb the cost of setting up the next loop. Only move
// register assignments that leave the call's inputs and results intact.
static bool prepareBeforePoll(MachineBasicBlock &Pre,
                              const MachineModuleInfo &MMI,
                              const Z80RegisterInfo &TRI) {
  auto End = Pre.getFirstTerminator();
  auto It = End;
  while (It != Pre.begin()) {
    auto &MI = *std::prev(It);
    if (MI.getOpcode() != Z80::LD8ri && MI.getOpcode() != Z80::LD8gg &&
        MI.getOpcode() != Z80::ALT_LOAD8)
      break;
    if (MI.isBundled() || MI.getNumOperands() != 2 || MI.getPreInstrSymbol() ||
        MI.getPostInstrSymbol() || MI.getFlag(MachineInstr::FrameSetup) ||
        MI.getFlag(MachineInstr::FrameDestroy))
      break;
    --It;
  }
  if (It == End || It == Pre.begin())
    return false;
  auto Call = std::prev(It);
  if (Call->getOpcode() != Z80::CALL16 || !Call->getOperand(0).isGlobal() ||
      Call->isBundled() || Call->getPreInstrSymbol() ||
      Call->getPostInstrSymbol() || Call->getOperand(0).getOffset() ||
      followsEnable(Pre, Call))
    return false;
  auto *F = dyn_cast<Function>(Call->getOperand(0).getGlobal());
  auto *Body = F ? MMI.getMachineFunction(*F) : nullptr;
  if (!Body || Body->empty() || Body->front().succ_size() != 1)
    return false;
  auto *Poll = *Body->front().succ_begin();
  if (!Poll->isSuccessor(Poll) || Poll->succ_size() != 2 ||
      llvm::any_of(*Poll,
                   [](const MachineInstr &MI) {
                     return MI.mayStore() || MI.isCall() ||
                            MI.hasUnmodeledSideEffects();
                   }) ||
      !llvm::any_of(*Poll, [](const MachineInstr &MI) {
        return MI.mayLoad() && MI.hasOneMemOperand() &&
               (*MI.memoperands_begin())->isVolatile();
      }))
    return false;
  for (auto &MI : make_range(It, End)) {
    MCRegister D = MI.getOperand(0).getReg();
    if (Pre.getParent()->getRegInfo().isReserved(D) ||
        !preservesByte(*Call, D, TRI) || Call->readsRegister(D, &TRI))
      return false;
    auto &Src = MI.getOperand(1);
    // Other alternate transfers may use the stack to save a scratch pair.
    if (MI.getOpcode() == Z80::ALT_LOAD8 &&
        (Src.getReg() != Z80::A_ALT || D == Z80::A))
      return false;
    if (Src.isReg() &&
        (Src.isUndef() || !preservesByte(*Call, Src.getReg(), TRI)))
      return false;
  }
  for (auto &MI : make_range(It, End)) {
    auto &Src = MI.getOperand(1);
    if (Src.isReg() && Call->readsRegister(Src.getReg(), &TRI))
      Src.setIsKill(false);
  }
  Pre.splice(Call, &Pre, It, End);
  return true;
}

static bool hoistLoopConstants(MachineFunction &MF, const Z80RegisterInfo &TRI,
                               const MachineModuleInfo &MMI,
                               const Z80InstrInfo &TII,
                               PhysicalRegisterUsageInfoWrapperLegacy *Usage) {
  if (!MF.getRegInfo().tracksLiveness() || MF.size() < 3 ||
      !llvm::any_of(MF, [](const MachineBasicBlock &BB) {
        return llvm::any_of(BB, [&](const MachineInstr &MI) {
          return MI.getOpcode() == Z80::EXX16 ||
                 MI.getOpcode() == Z80::LDIR16 ||
                 (MI.getOpcode() == Z80::CALL16 && BB.succ_size() == 1 &&
                  (*BB.succ_begin())->pred_size() > 1) ||
                 (BB.pred_size() > 1 && (MI.getOpcode() == Z80::LD8ri ||
                                         MI.getOpcode() == Z80::OR8aa ||
                                         Z80::registerALU(MI.getOpcode())));
        });
      }))
    return false;
  MachineDominatorTree DT(MF);
  MachineLoopInfo Loops(DT);
  bool Changed = false;
  ArrayRef<uint32_t> Mask;
  if (Usage)
    Mask = Usage->getPRUI().getRegUsageInfo(MF.getFunction());
  for (auto *L : Loops.getLoopsInPreorder()) {
    auto *Pre = L->getLoopPreheader();
    if (!Pre || Pre->empty())
      continue;
    Changed |= reuseLoopByte(*L, *Pre, TRI);
    auto At = Pre->getFirstTerminator();
    if ((At != Pre->end() && At->getOpcode() != Z80::JQ) ||
        followsEnable(*Pre, At))
      continue;
    Changed |= foldLoopCounter(*L, *Pre, TRI);
    Changed |= prepareBeforePoll(*Pre, MMI, TRI);
    if (countCopyBytes(*L, *Pre, MMI, TRI, TII)) {
      Changed = true;
      continue;
    }
    if (MF.getSubtarget<Z80Subtarget>().useAlternateRegs())
      Changed |= carryLoopByte(*L, *Pre, TRI);
    Changed |= cacheLoopImmediate(*L, *Pre, TRI, TII, Mask);
    if (!MF.getSubtarget<Z80Subtarget>().useAlternateRegs())
      continue;
    SmallVector<MCRegister, 3> Tried;
    for (auto *Latch : L->getHeader()->predecessors()) {
      if (!L->contains(Latch))
        continue;
      for (auto &Load : make_early_inc_range(*Latch)) {
        if (Load.getOpcode() != Z80::LD16ri || !Load.getOperand(1).isImm() ||
            Load.getFlag(MachineInstr::FrameSetup) ||
            Load.getFlag(MachineInstr::FrameDestroy) || Load.isBundled() ||
            followsEnable(*Latch, Load))
          continue;
        MCRegister R = Load.getOperand(0).getReg();
        if (R != Z80::HL && R != Z80::BC && R != Z80::DE)
          continue;
        if (llvm::is_contained(Tried, R))
          continue;
        Tried.push_back(R);
        if (!availableInLoop(*L, R, TRI, &Load, nullptr))
          continue;
        Pre->splice(At, Latch, Load);
        Load.getOperand(0).setIsDead(false);
        keepLive(*L, R, TRI);
        Changed = true;
      }
    }
    Changed |= cacheAddress(*L, *Pre, TRI, TII, Mask);
  }
  return Changed;
}

// CP and BIT leave A intact. A chain of tests can therefore keep the
// original byte in A across branches with a single incoming edge.
static bool reuseIncomingByte(MachineBasicBlock &MBB,
                              const TargetRegisterInfo &TRI) {
  if (MBB.empty() || MBB.pred_size() != 1)
    return false;
  auto &Copy = MBB.front();
  auto IsMove = [](const MachineInstr &MI) {
    return (MI.getOpcode() == Z80::LD8gg || MI.getOpcode() == Z80::LD8xx ||
            MI.getOpcode() == Z80::LD8yy) &&
           MI.getNumOperands() == 2 && !MI.getOperand(1).isUndef() &&
           !MI.isBundled() && !MI.getFlag(MachineInstr::FrameSetup) &&
           !MI.getFlag(MachineInstr::FrameDestroy);
  };
  if (!IsMove(Copy) || followsEnable(MBB, MBB.begin()))
    return false;
  Register Dst = Copy.getOperand(0).getReg();
  Register Src = Copy.getOperand(1).getReg();
  SmallVector<MachineInstr *, 16> Path;
  unsigned Budget = 16;
  for (auto *BB = &MBB; BB->pred_size() == 1 && !BB->isEntryBlock() &&
                        !BB->hasAddressTaken() && !BB->isEHPad() &&
                        !BB->isInlineAsmBrIndirectTarget() && Budget--;) {
    BB = *BB->pred_begin();
    if (BB == &MBB)
      return false;
    for (auto &MI : reverse(*BB)) {
      if (!Budget-- || MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
          MI.isPosition() || MI.hasUnmodeledSideEffects() ||
          (MI.isTerminator() && MI.getOpcode() != Z80::JQCC &&
           MI.getOpcode() != Z80::JQ))
        return false;
      Path.push_back(&MI);
      if (IsMove(MI)) {
        Register Def = MI.getOperand(0).getReg();
        Register Use = MI.getOperand(1).getReg();
        if ((Def == Dst && Use == Src) || (Def == Src && Use == Dst)) {
          for (auto *B = &MBB; B != BB; B = *B->pred_begin()) {
            if (!B->isLiveIn(Dst)) {
              B->addLiveIn(Dst);
              B->sortUniqueLiveIns();
            }
          }
          if (Def == Dst)
            MI.getOperand(0).setIsDead(false);
          for (auto *Step : Path)
            Step->clearRegisterKills(Dst, &TRI);
          Copy.eraseFromParent();
          ++NumRedundantMoves;
          return true;
        }
      }
      if (MI.modifiesRegister(Src, &TRI) || MI.modifiesRegister(Dst, &TRI))
        return false;
    }
  }
  return false;
}

// HL can store a general byte directly. A pointer update may separate
// the copy into A from the store, provided it preserves the source byte.
static bool forwardStore(MachineInstr &Copy, const Z80RegisterInfo &TRI,
                         const Z80InstrInfo &TII) {
  if (Copy.getNumOperands() != 2 || Copy.getOperand(0).getReg() != Z80::A ||
      Copy.getOperand(1).isUndef() || Copy.getFlag(MachineInstr::FrameSetup) ||
      Copy.getFlag(MachineInstr::FrameDestroy) || Copy.getPreInstrSymbol() ||
      Copy.getPostInstrSymbol())
    return false;
  auto *Store = Copy.getNextNode();
  Register Src = Copy.getOperand(1).getReg();
  if (Store &&
      (Store->getOpcode() == Z80::INC8r || Store->getOpcode() == Z80::DEC8r ||
       Store->getOpcode() == Z80::INC16r ||
       Store->getOpcode() == Z80::DEC16r)) {
    if (Store->isBundled() || Store->modifiesRegister(Src, &TRI) ||
        Store->readsRegister(Z80::A, &TRI) ||
        Store->modifiesRegister(Z80::A, &TRI))
      return false;
    Store = Store->getNextNode();
  }
  if (!Store || Store->isBundled() || Store->getOpcode() != Z80::LD8pa ||
      Store->getOperand(0).getReg() != Z80::HL ||
      Store->getNumOperands() != 2 || Store->getOperand(1).isUndef())
    return false;
  auto &BB = *Copy.getParent();
  if (!BB.getParent()->getRegInfo().tracksLiveness() ||
      followsEnable(BB, MachineBasicBlock::iterator(&Copy)) ||
      BB.computeRegisterLiveness(
          &TRI, Z80::A, std::next(MachineBasicBlock::iterator(Store))) !=
          MachineBasicBlock::LQR_Dead)
    return false;
  Store->setDesc(TII.get(Z80::LD8pg));
  Store->getOperand(1).setReg(Src);
  return true;
}

static bool isXorMask(const MachineInstr &MI) {
  return (MI.getOpcode() == Z80::XOR8ai ||
          (MI.getOpcode() == Z80::OR8ai &&
           MI.getFlag(MachineInstr::Disjoint))) &&
         MI.getOperand(0).isImm() && !MI.isBundled();
}

// For disjoint ORs the source bits under each mask are zero. Toggling
// the differing bits gives the second result and the same logical flags.
static bool reuseMaskedByte(MachineInstr &Copy, const Z80RegisterInfo &TRI,
                            const Z80InstrInfo &TII) {
  auto *Next = Copy.getNextNode();
  if (Copy.getOperand(0).getReg() != Z80::A || !Next || !isXorMask(*Next) ||
      Copy.getNumOperands() != 2 || Copy.getPreInstrSymbol() ||
      Copy.getPostInstrSymbol() || Copy.getFlag(MachineInstr::FrameSetup) ||
      Copy.getFlag(MachineInstr::FrameDestroy))
    return false;
  Register Src = Copy.getOperand(1).getReg();
  if (Src == Z80::A)
    return false;
  unsigned Limit = 16;
  for (auto *I = Copy.getPrevNode(); I && Limit--; I = I->getPrevNode()) {
    if (I->isBundled() || I->isCall() || I->isInlineAsm() ||
        I->getOpcode() == Z80::EXX16 || I->getOpcode() == Z80::EXAF ||
        I->modifiesRegister(Src, &TRI))
      return false;
    if (!I->modifiesRegister(Z80::A, &TRI))
      continue;
    auto *Save = I->getPrevNode();
    if (!isXorMask(*I) || !Save || Save->isBundled() ||
        Save->getOpcode() != Z80::LD8gg || Save->getNumOperands() != 2 ||
        Save->getOperand(0).getReg() != Src ||
        Save->getOperand(1).getReg() != Z80::A ||
        Save->getOperand(1).isUndef() ||
        followsEnable(*Copy.getParent(), MachineBasicBlock::iterator(&Copy)))
      return false;
    Next->setDesc(TII.get(Z80::XOR8ai));
    Next->clearFlag(MachineInstr::Disjoint);
    Next->getOperand(0).setImm(
        int8_t(I->getOperand(0).getImm() ^ Next->getOperand(0).getImm()));
    return true;
  }
  return false;
}

bool Z80LateCopyPropagation::runOnMachineFunction(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  // Alternate pair bytes have no independently allocatable register names.
  // Keep their identities separately, so two EXX instructions restore the
  // primary values even if the intervening region changes the active bank.
  static constexpr MCPhysReg Regs[] = {Z80::B,   Z80::C,   Z80::D,  Z80::E,
                                       Z80::H,   Z80::L,   Z80::A,  Z80::IXH,
                                       Z80::IXL, Z80::IYH, Z80::IYL};
  static constexpr MCPhysReg AltPairs[] = {Z80::UBC_ALT, Z80::UDE_ALT,
                                           Z80::UHL_ALT};
  // Physical aliases do not depend on function attributes or word mode.
  // Cache their byte masks once instead of querying every byte at every MI.
  static const auto ClobberMasks = [&] {
    std::array<unsigned, Z80::NUM_TARGET_REGS> Masks{};
    for (unsigned R = 1; R != Masks.size(); ++R) {
      for (unsigned B = 0; B != std::size(Regs); ++B)
        if (TRI.regsOverlap(R, Regs[B]))
          Masks[R] |= 1u << B;
      for (unsigned P = 0; P != std::size(AltPairs); ++P)
        if (TRI.regsOverlap(R, AltPairs[P]))
          Masks[R] |= 3u << (11 + 2 * P);
      if (TRI.regsOverlap(R, Z80::AF_ALT))
        Masks[R] |= 1u << 17;
    }
    return Masks;
  }();
  auto Index = [](Register R) {
    for (unsigned I = 0; I != std::size(Regs); ++I)
      if (R == Regs[I])
        return I;
    return unsigned(std::size(Regs));
  };
  bool Changed = false;
  for (auto &MBB : MF) {
    bool BlockChanged = reuseIncomingByte(MBB, TRI);
    // Removing an address copy can preserve an index value across the next
    // access. One bounded revisit folds those newly redundant byte moves.
    for (unsigned Pass = 0; Pass != 2; ++Pass) {
      std::array<uint64_t, 18> Values;
      uint64_t Next = 0;
      auto Reset = [&] {
        for (auto &V : Values)
          V = Next++;
      };
      Reset();
      bool AddressChanged = false;
      for (auto I = MBB.begin(); I != MBB.end();) {
        auto &MI = *I++;
        if (MI.isDebugInstr())
          continue;
        if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
            MI.isTerminator() || MI.isCFIInstruction()) {
          Reset();
          continue;
        }
        unsigned Opc = MI.getOpcode();
        if (Opc == Z80::EXX16 || Opc == Z80::EXX24) {
          for (unsigned R = 0; R != 6; ++R)
            std::swap(Values[R], Values[11 + R]);
          continue;
        }
        if (Opc == Z80::EXAF) {
          std::swap(Values[6], Values[17]);
          continue;
        }
        if (Opc == Z80::EX16DE || Opc == Z80::EX24DE) {
          std::swap(Values[2], Values[4]);
          std::swap(Values[3], Values[5]);
          continue;
        }
        if (Opc == Z80::LD8gg || Opc == Z80::LD8xx || Opc == Z80::LD8yy) {
          unsigned Dst = Index(MI.getOperand(0).getReg());
          unsigned Src = Index(MI.getOperand(1).getReg());
          if (Dst != std::size(Regs) && Src != std::size(Regs) &&
              !MI.getOperand(1).isUndef()) {
            if (Opc == Z80::LD8gg && ST.is16Bit() &&
                (forwardStore(MI, TRI, TII) || reuseMaskedByte(MI, TRI, TII))) {
              MI.eraseFromParent();
              BlockChanged = true;
              ++NumRedundantMoves;
            } else if (Values[Dst] == Values[Src] &&
                       !MI.getFlag(MachineInstr::FrameSetup) &&
                       !MI.getFlag(MachineInstr::FrameDestroy)) {
              MI.eraseFromParent();
              BlockChanged = true;
              ++NumRedundantMoves;
            } else {
              Values[Dst] = Values[Src];
            }
            // A word COPY's final byte move may carry an implicit full-pair
            // definition. That is a liveness marker, not another hardware
            // write.
            continue;
          }
        }
        if (MI.hasUnmodeledSideEffects()) {
          Reset();
          continue;
        }
        // An indexed byte access can use an identical primary pair directly.
        // BC and DE address only accumulator accesses, while HL addresses
        // every general byte register. Preserve memory-operation order. The
        // byte identities prove only 16-bit addresses, so ADL mode retains its
        // original address register.
        if (ST.is16Bit()) {
          bool Load =
              Opc == Z80::LD8ap || Opc == Z80::LD8gp || Opc == Z80::LD8go;
          bool Store =
              Opc == Z80::LD8pa || Opc == Z80::LD8pg || Opc == Z80::LD8og;
          bool Offset = Opc == Z80::LD8go || Opc == Z80::LD8og;
          unsigned AddrOp = Load ? 1 : 0;
          if ((Load || Store) &&
              (!Offset || (MI.getOperand(AddrOp + 1).isImm() &&
                           MI.getOperand(AddrOp + 1).getImm() == 0))) {
            auto &Addr = MI.getOperand(AddrOp);
            unsigned High = Addr.getReg() == Z80::IX ? 7 : 9;
            if ((Addr.getReg() == Z80::IX || Addr.getReg() == Z80::IY) &&
                !Addr.isUndef()) {
              Register Byte = MI.getOperand(Load ? 0 : Offset ? 2 : 1).getReg();
              static constexpr MCPhysReg Pairs[] = {Z80::BC, Z80::DE, Z80::HL};
              for (unsigned P : {2u, 1u, 0u}) {
                if ((P != 2 && Byte != Z80::A) ||
                    Values[High] != Values[2 * P] ||
                    Values[High + 1] != Values[2 * P + 1])
                  continue;
                Addr.setReg(Pairs[P]);
                Addr.setIsKill(false);
                if (Offset)
                  MI.removeOperand(AddrOp + 1);
                MI.setDesc(
                    TII.get(Load ? (Byte == Z80::A ? Z80::LD8ap : Z80::LD8gp)
                                 : (Byte == Z80::A ? Z80::LD8pa : Z80::LD8pg)));
                AddressChanged = BlockChanged = true;
                ++NumAddressReuses;
                break;
              }
            }
          }
        }
        unsigned Clobbered = 0;
        for (const auto &MO : MI.operands()) {
          if (MO.isRegMask())
            Clobbered = (1u << Values.size()) - 1;
          else if (MO.isReg() && MO.isDef())
            Clobbered |= ClobberMasks[MO.getReg()];
        }
        while (Clobbered) {
          Values[llvm::countr_zero(Clobbered)] = Next++;
          Clobbered &= Clobbered - 1;
        }
      }
      if (AddressChanged) {
        // A reused address can leave index-byte copies unused. Treat every
        // byte as live at block exit to preserve successor and ABI state. Only
        // explicit definitions kill liveness because implicit full-pair
        // definitions on expanded copies do not write additional bytes.
        unsigned Live = (1u << Values.size()) - 1;
        for (auto I = MBB.end(); I != MBB.begin();) {
          auto &MI = *--I;
          if (MI.isDebugInstr())
            continue;
          if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
              MI.isCFIInstruction() || MI.hasUnmodeledSideEffects()) {
            Live = (1u << Values.size()) - 1;
            continue;
          }
          unsigned Opc = MI.getOpcode();
          bool Copy =
              Opc == Z80::LD8gg || Opc == Z80::LD8xx || Opc == Z80::LD8yy;
          if (Copy) {
            unsigned Dst = ClobberMasks[MI.getOperand(0).getReg()];
            if (!(Live & Dst) && !MI.getFlag(MachineInstr::FrameSetup) &&
                !MI.getFlag(MachineInstr::FrameDestroy)) {
              ++I;
              MI.eraseFromParent();
              ++NumUnusedMoves;
              continue;
            }
            Live = (Live & ~Dst) | ClobberMasks[MI.getOperand(1).getReg()];
            continue;
          }
          for (const auto &MO : MI.operands())
            if (MO.isReg() && MO.isDef() && !MO.isImplicit())
              Live &= ~ClobberMasks[MO.getReg()];
          for (const auto &MO : MI.operands()) {
            if (MO.isRegMask())
              Live = (1u << Values.size()) - 1;
            else if (MO.isReg() && MO.isUse())
              Live |= ClobberMasks[MO.getReg()];
          }
        }
      }
      if (!AddressChanged)
        break;
    }
    if (BlockChanged) {
      // The retained physical value now survives an earlier last-use hint.
      for (auto &MI : MBB)
        for (auto &MO : MI.operands())
          if (MO.isReg()) {
            if (MO.isDef())
              MO.setIsDead(false);
            else
              MO.setIsKill(false);
          }
      Changed = true;
    }
  }
  if (ST.is16Bit() && !ST.hasEZ80Ops())
    Changed |= hoistLoopConstants(
        MF, TRI, getAnalysis<MachineModuleInfoWrapperPass>().getMMI(), TII,
        getAnalysisIfAvailable<PhysicalRegisterUsageInfoWrapperLegacy>());
  return Changed;
}

char Z80LateCopyPropagation::ID = 0;
INITIALIZE_PASS(Z80LateCopyPropagation, DEBUG_TYPE, "Z80 late byte copy reuse",
                false, false)
FunctionPass *llvm::createZ80LateCopyPropagation() {
  return new Z80LateCopyPropagation();
}
