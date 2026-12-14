//===- Z80InterruptState.cpp - Share state with interrupts ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;

namespace {

enum class Mode { Startup, SwappedStartup, Enabled, Masked };

static bool starting(Mode M) {
  return M == Mode::Startup || M == Mode::SwappedStartup;
}

struct Foreground {
  DenseMap<MachineBasicBlock *, Mode> Blocks;
  SmallVector<MachineInstr *> Publish;
  SmallPtrSet<MachineFunction *, 8> Active;
};

static bool opaque(const MachineInstr &MI) {
  if (MI.isBundled())
    return true;
  if (!MI.isInlineAsm())
    return false;
  return MI.getOpcode() != TargetOpcode::INLINEASM ||
         MI.getOperand(0).getSymbolName()[0] ||
         !llvm::all_of(
             drop_begin(MI.operands(), 2),
             [](const MachineOperand &MO) { return MO.isMetadata(); });
}

static bool isTailJump(const MachineInstr &MI) {
  return MI.getOpcode() == Z80::JP16 && MI.getOperand(0).isGlobal();
}

static MachineFunction *callee(MachineInstr &MI, MachineModuleInfo &MMI) {
  if ((MI.getOpcode() != Z80::CALL16 && MI.getOpcode() != Z80::CALL16CC &&
       !isTailJump(MI)) ||
      !MI.getOperand(0).isGlobal() || MI.getOperand(0).getOffset())
    return nullptr;
  auto *F = dyn_cast<Function>(MI.getOperand(0).getGlobal());
  return F && F->hasLocalLinkage() ? MMI.getMachineFunction(*F) : nullptr;
}

// The reset path owns memory until the first EI. Require one interrupt mode
// at each join and a balanced mode across every internal call, including
// conditional calls whose untaken edge bypasses the callee.
static bool traceForeground(MachineFunction &Root, MachineModuleInfo &MMI,
                            Foreground &FG) {
  SmallVector<std::pair<MachineBasicBlock *, Mode>> Work;
  Work.emplace_back(&Root.front(), Mode::Startup);
  while (!Work.empty()) {
    auto [BB, State] = Work.pop_back_val();
    auto [It, New] = FG.Blocks.try_emplace(BB, State);
    if (!New) {
      if (It->second != State)
        return false;
      continue;
    }
    auto &MF = *BB->getParent();
    for (auto &MI : *BB) {
      if (MI.isDebugInstr())
        continue;
      if (opaque(MI) || MI.isIndirectBranch())
        return false;
      if (State == Mode::SwappedStartup &&
          (MI.isCall() || MI.isReturn() || MI.getOpcode() == Z80::EI))
        return false;
      if (starting(State) && MI.getOpcode() == Z80::EXX16)
        State = State == Mode::Startup ? Mode::SwappedStartup : Mode::Startup;
      if (MI.getOpcode() == Z80::EI) {
        if (State == Mode::Startup) {
          if (&MF != &Root)
            return false;
          FG.Publish.push_back(&MI);
        }
        State = Mode::Enabled;
      } else if (MI.getOpcode() == Z80::DI && !starting(State))
        State = Mode::Masked;
      if (MI.isCall()) {
        auto *C = callee(MI, MMI);
        if (!C)
          return false;
        Work.emplace_back(&C->front(), State);
      } else if (MI.isReturn()) {
        if (&MF == &Root || MI.getOpcode() != Z80::RET16 ||
            FG.Blocks.lookup(&MF.front()) != State)
          return false;
      } else if (MI.isBranch() && !MI.getOperand(0).isMBB())
        return false;
    }
    if (!starting(State))
      FG.Active.insert(&MF);
    for (auto *Succ : BB->successors())
      Work.emplace_back(Succ, State);
  }
  return !FG.Publish.empty();
}

static bool isPrivateWord(const GlobalVariable &G) {
  if (!G.hasLocalLinkage() || G.isConstant() || G.isThreadLocal() ||
      G.getAddressSpace() || !G.getValueType()->isIntegerTy(16))
    return false;
  for (const User *U : G.users()) {
    if (auto *L = dyn_cast<LoadInst>(U)) {
      if (!L->isSimple() || L->getType() != G.getValueType())
        return false;
    } else if (auto *S = dyn_cast<StoreInst>(U)) {
      if (!S->isSimple() || S->getPointerOperand() != &G ||
          (!S->getValueOperand()->getType()->isIntegerTy(8) &&
           S->getValueOperand()->getType() != G.getValueType()))
        return false;
    } else
      return false;
  }
  return true;
}

static bool references(const MachineInstr &MI, const GlobalVariable &G) {
  return llvm::any_of(MI.operands(), [&](const MachineOperand &MO) {
    return MO.isGlobal() && MO.getGlobal() == &G;
  });
}

static bool wordAccess(const MachineInstr &MI, bool Load, MCRegister Pair,
                       const GlobalVariable &G) {
  unsigned Opc = Load ? (Pair == Z80::HL ? Z80::LD16am : Z80::LD16gm)
                      : (Pair == Z80::HL ? Z80::LD16ma : Z80::LD16mg);
  if (MI.getOpcode() != Opc || MI.getOperand(Load ? 0 : 1).getReg() != Pair)
    return false;
  const auto &Address = MI.getOperand(Load ? 1 : 0);
  return Address.isGlobal() && Address.getGlobal() == &G &&
         !Address.getOffset();
}

struct Poll;
struct Plan {
  const GlobalVariable &Word;
  MCRegister Pair, Alt, Low;
  const Z80RegisterInfo &TRI;
  SmallVector<MachineInstr *> Erase;
  SmallVector<MachineInstr *> Consumers;
  unsigned Updates = 0;

  bool checkHandler(MachineFunction &IRQ, MachineModuleInfo &MMI);
  bool checkBlock(MachineBasicBlock &BB, Mode State, const Poll *Wait);
  void removePrivateTransfers(const SmallPtrSetImpl<MachineFunction *> &Handler,
                              MachineModuleInfo &MMI);
  void apply(const Foreground &FG, const Z80InstrInfo &TII);
};

// The interrupt's first load and last store must already use the same
// alternate pair. The body can then keep its original calling convention,
// including any synchronization around calls inside the handler.
bool Plan::checkHandler(MachineFunction &IRQ, MachineModuleInfo &MMI) {
  auto Boundary = [&](MachineBasicBlock &BB, bool Entry) {
    bool Swapped = false;
    MachineInstr *Save = nullptr;
    auto First = BB.begin(), Last = BB.end();
    while (First != Last) {
      auto &MI = Entry ? *First++ : *--Last;
      if (MI.isDebugInstr() || (!Entry && (MI.getOpcode() == Z80::RETI16 ||
                                           MI.getOpcode() == Z80::EI)))
        continue;
      if (MI.getOpcode() == Z80::EXX16) {
        Swapped = !Swapped;
        continue;
      }
      if (!Swapped &&
          MI.getOpcode() == (Entry ? Z80::BANK_PUSH16 : Z80::BANK_POP16) &&
          MI.getOperand(0).getReg() == Alt && !Save &&
          MI.getFlag(Entry ? MachineInstr::FrameSetup
                           : MachineInstr::FrameDestroy)) {
        Save = &MI;
        continue;
      }
      if (Swapped && Save && wordAccess(MI, Entry, Pair, Word)) {
        Erase.push_back(Save);
        Erase.push_back(&MI);
        return true;
      }
      if (MI.isCall() || MI.isTerminator() || references(MI, Word) ||
          MI.modifiesRegister(Swapped ? Pair : Alt, &TRI) ||
          MI.readsRegister(Swapped ? Pair : Alt, &TRI))
        return false;
    }
    return false;
  };
  if (!IRQ.front().pred_empty() || !Boundary(IRQ.front(), true))
    return false;
  bool Returned = false;
  for (auto &BB : IRQ)
    if (!BB.empty() && BB.back().isReturn()) {
      if (BB.back().getOpcode() != Z80::RETI16 || !Boundary(BB, false))
        return false;
      Returned = true;
    }
  if (!Returned)
    return false;

  // Memory can be stale on interrupt entry. Follow calls until a retained
  // full store initializes both bytes on the path to each memory read.
  SmallVector<MachineBasicBlock *> Work{&IRQ.front()};
  SmallPtrSet<MachineBasicBlock *, 32> Seen;
  while (!Work.empty()) {
    auto *BB = Work.pop_back_val();
    if (!Seen.insert(BB).second)
      continue;
    bool Stored = false;
    for (auto &MI : *BB) {
      if (MI.isDebugInstr())
        continue;
      if (MI.isCall() || isTailJump(MI))
        if (auto *C = callee(MI, MMI))
          Work.push_back(&C->front());
      if (!references(MI, Word) || llvm::is_contained(Erase, &MI))
        continue;
      if (!wordAccess(MI, false, Pair, Word))
        return false;
      Stored = true;
      break;
    }
    if (!Stored)
      llvm::append_range(Work, BB->successors());
  }
  return true;
}

// An empty compiler barrier orders memory accesses but cannot inspect a
// private word held in a register. Once the foreground and handler agree on
// the register, memory is redundant if every remaining access in the handler
// is part of a balanced save and reload and the register survives each call.
void Plan::removePrivateTransfers(
    const SmallPtrSetImpl<MachineFunction *> &Handler, MachineModuleInfo &MMI) {
  SmallVector<MachineInstr *, 8> Transfers;
  SmallPtrSet<MachineFunction *, 4> Callees;
  for (auto *MF : Handler)
    for (auto &BB : *MF) {
      MachineInstr *Store = nullptr;
      bool Swapped = false;
      for (auto &MI : BB) {
        if (MI.isDebugInstr() || llvm::is_contained(Erase, &MI))
          continue;
        if (references(MI, Word)) {
          if (Swapped || !wordAccess(MI, Store != nullptr, Pair, Word))
            return;
          if (Store) {
            Transfers.push_back(Store);
            Transfers.push_back(&MI);
            Store = nullptr;
          } else
            Store = &MI;
          continue;
        }
        if (!Store)
          continue;
        if (MI.getOpcode() == Z80::EXX16) {
          Swapped = !Swapped;
          continue;
        }
        if (MI.isTerminator() ||
            MI.modifiesRegister(Swapped ? Alt : Pair, &TRI))
          return;
        if (MI.isCall()) {
          auto *C = callee(MI, MMI);
          if (!C)
            return;
          Callees.insert(C);
        }
      }
      if (Store)
        return;
    }
  // A nested save could replace the caller's memory value even when both
  // calls preserve the register.
  for (auto *C : Callees)
    for (auto &BB : *C)
      for (auto &MI : BB)
        if (MI.isCall() || references(MI, Word) ||
            (MI.isBranch() && !MI.getOperand(0).isMBB()))
          return;
  llvm::append_range(Erase, Transfers);
}

static bool deadAfter(MachineInstr &MI, MCRegister Reg,
                      const Z80RegisterInfo &TRI) {
  auto &BB = *MI.getParent();
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(BB);
  for (auto &I :
       reverse(make_range(std::next(MI.getIterator()), BB.instr_end())))
    Live.stepBackward(I);
  return Live.available(Reg);
}

static MachineInstr *nextCode(MachineInstr &MI) {
  for (auto I = std::next(MI.getIterator()); I != MI.getParent()->instr_end();
       ++I)
    if (!I->isDebugInstr() && !I->isInlineAsm())
      return &*I;
  return nullptr;
}

// A polling loop can precede the critical section in a banked leaf. Keep
// interrupts enabled during the wait by testing the constant address through
// A and exchanging banks only after DI. Only the branch may consume the flags.
struct Poll {
  MachineInstr *Enter, *Test, *Branch, *Mask;
  uint16_t Address;

  static std::optional<Poll> match(MachineFunction &MF) {
    auto &Entry = MF.front();
    if (!MF.getFunction().hasFnAttribute("z80-address-arguments") ||
        Entry.size() != 1 || Entry.front().getOpcode() != Z80::EXX16 ||
        Entry.succ_size() != 1 || !Entry.pred_empty())
      return std::nullopt;
    auto *Loop = *Entry.succ_begin();
    if (Loop->pred_size() != 2 || Loop->succ_size() != 2 ||
        !Loop->isSuccessor(Loop) || Loop->size() != 2)
      return std::nullopt;
    auto &Test = Loop->front();
    auto &Br = Loop->back();
    if (Test.getOpcode() != Z80::BIT8pb || !Test.hasOneMemOperand() ||
        (Test.getOperand(1).getImm() != 0 &&
         Test.getOperand(1).getImm() != 7) ||
        Br.getOpcode() != Z80::JQCC ||
        (Br.getOperand(1).getImm() != Z80::COND_Z &&
         Br.getOperand(1).getImm() != Z80::COND_NZ))
      return std::nullopt;
    auto ExitIt =
        llvm::find_if(Loop->successors(), [&](auto *B) { return B != Loop; });
    if (ExitIt == Loop->succ_end())
      return std::nullopt;
    auto *Exit = *ExitIt;
    if (Exit->pred_size() != 1 || Exit->empty() ||
        Exit->front().getOpcode() != Z80::DI)
      return std::nullopt;
    auto &TRI = *MF.getSubtarget<Z80Subtarget>().getRegisterInfo();
    // IPRA may have promised callers that this function preserves A.
    if (!llvm::any_of(*Exit,
                      [&](const MachineInstr &MI) {
                        return MI.definesRegister(Z80::A, &TRI);
                      }) ||
        !deadAfter(Br, Z80::A, TRI) || !deadAfter(Br, Z80::F, TRI))
      return std::nullopt;
    const auto &MMO = **Test.memoperands_begin();
    auto *Ptr = dyn_cast_if_present<IntToPtrInst>(MMO.getValue());
    auto *Arg = Ptr ? dyn_cast<Argument>(Ptr->getOperand(0)) : nullptr;
    auto &F = MF.getFunction();
    if (!Arg || Arg->getParent() != &F || !Arg->getType()->isIntegerTy(16) ||
        !F.hasLocalLinkage() || MMO.getOffset() || MMO.getSize() != 1)
      return std::nullopt;
    const ConstantInt *Address = nullptr;
    for (const User *U : F.users()) {
      auto *C = dyn_cast<CallBase>(U);
      if (!C || C->getCalledFunction() != &F)
        return std::nullopt;
      auto *V = dyn_cast<ConstantInt>(C->getArgOperand(Arg->getArgNo()));
      if (!V || (Address && V != Address))
        return std::nullopt;
      Address = V;
    }
    if (!Address)
      return std::nullopt;
    return Poll{&Entry.front(), &Test, &Br, &Exit->front(),
                uint16_t(Address->getZExtValue())};
  }

  void apply(const Z80InstrInfo &TII) {
    auto &BB = *Test->getParent();
    BuildMI(BB, Test, Test->getDebugLoc(), TII.get(Z80::LD8am))
        .addImm(Address)
        .cloneMemRefs(*Test);
    BuildMI(BB, Test, Test->getDebugLoc(),
            TII.get(Test->getOperand(1).getImm() ? Z80::RLCA : Z80::RRCA));
    auto &CC = Branch->getOperand(1);
    CC.setImm(CC.getImm() == Z80::COND_Z ? Z80::COND_NC : Z80::COND_C);
    Test->eraseFromParent();
    Mask->getParent()->splice(std::next(Mask->getIterator()),
                              Enter->getParent(), Enter);
  }
};

static bool isByteALU(unsigned Opc) {
  switch (Opc) {
  case Z80::ADD8ar:
  case Z80::ADC8ar:
  case Z80::SUB8ar:
  case Z80::SBC8ar:
  case Z80::AND8ar:
  case Z80::OR8ar:
  case Z80::XOR8ar:
  case Z80::CP8ar:
    return true;
  default:
    return false;
  }
}

// Pseudos lowered by the assembly printer may exchange all pairs even
// when only one alternate register appears in their operands.
static bool usesAlternatePair(const MachineInstr &MI,
                              const TargetRegisterInfo &TRI) {
  return llvm::any_of(MI.operands(), [&](const MachineOperand &MO) {
    return MO.isReg() && MO.getReg() &&
           (TRI.regsOverlap(MO.getReg(), Z80::BC_ALT) ||
            TRI.regsOverlap(MO.getReg(), Z80::DE_ALT) ||
            TRI.regsOverlap(MO.getReg(), Z80::HL_ALT));
  });
}

bool Plan::checkBlock(MachineBasicBlock &BB, Mode State, const Poll *Wait) {
  bool Swapped = false, Loaded = false, Dirty = false, HighChanged = false;
  MachineInstr *Copy = nullptr;
  MachineInstr *Skip = nullptr;
  for (auto &MI : BB) {
    if (MI.isDebugInstr() || MI.isInlineAsm() || &MI == Skip ||
        (Wait && (&MI == Wait->Enter || &MI == Wait->Test)))
      continue;
    unsigned Opc = MI.getOpcode();
    if (Copy && Opc != Z80::EXX16 && Opc != Z80::LD8ma)
      Copy = nullptr;
    if (Opc == Z80::EI) {
      if (Dirty)
        return false;
      // EI delays acceptance for exactly one instruction.
      if (Swapped && (!nextCode(MI) || nextCode(MI)->getOpcode() != Z80::EXX16))
        return false;
      State = Mode::Enabled;
      Loaded = false;
      continue;
    }
    if (starting(State))
      continue;
    if (Opc == Z80::DI) {
      State = Mode::Masked;
      if (Wait && &MI == Wait->Mask)
        Swapped = true;
      continue;
    }
    if (Opc == Z80::EXX16) {
      if (!Swapped && State != Mode::Masked)
        return false;
      Swapped = !Swapped;
      continue;
    }
    if (MI.isReturn() && !Swapped &&
        BB.getParent()->getFunction().getCallingConv() !=
            CallingConv::Z80_BankState)
      continue;
    if (MI.isCall()) {
      if (Dirty || Swapped || MI.readsRegister(Alt, &TRI))
        return false;
      Loaded = false;
      continue;
    }
    if (State == Mode::Enabled && usesAlternatePair(MI, TRI))
      return false;
    // Each masked update must both start and end with the memory value in
    // the pair. A byte store is sufficient only if the high lane is unchanged.
    if (references(MI, Word)) {
      if (State != Mode::Masked)
        return false;
      if (Swapped && !Dirty && wordAccess(MI, true, Pair, Word)) {
        HighChanged = false;
        Loaded = true;
        Erase.push_back(&MI);
        continue;
      }
      if (Loaded && Swapped && wordAccess(MI, false, Pair, Word)) {
        HighChanged = false;
        Erase.push_back(&MI);
        Dirty = false;
        ++Updates;
        continue;
      }
      if (!HighChanged && Loaded && Copy && Opc == Z80::LD8ma &&
          !MI.getOperand(0).getOffset()) {
        if (deadAfter(MI, Z80::A, TRI))
          Erase.push_back(Copy);
        Erase.push_back(&MI);
        Copy = nullptr;
        Dirty = false;
        ++Updates;
        continue;
      }
      // A single byte ALU use can read the resident pair directly. Finish
      // the exchange in EI's delay slot before the handler can run.
      if (!Swapped && !Dirty && (Opc == Z80::LD16am || Opc == Z80::LD16gm) &&
          !MI.getOperand(1).getOffset()) {
        auto *Enable = nextCode(MI);
        auto *Use = Enable ? nextCode(*Enable) : nullptr;
        auto Dst = MI.getOperand(0).getReg();
        if (!Use || Enable->getOpcode() != Z80::EI ||
            !isByteALU(Use->getOpcode()) ||
            Use->getOperand(0).getReg() != TRI.getSubReg(Dst, Z80::sub_low) ||
            !deadAfter(*Use, Dst, TRI))
          return false;
        Consumers.push_back(&MI);
        Skip = Use;
        continue;
      }
      return false;
    }
    auto R = Swapped ? Pair : Alt;
    if (MI.modifiesRegister(R, &TRI)) {
      if (!Swapped || !Loaded)
        return false;
      if ((Opc == Z80::INC16r || Opc == Z80::DEC16r) &&
          MI.getOperand(0).getReg() == Pair)
        HighChanged = true;
      else if ((Opc != Z80::INC8r && Opc != Z80::DEC8r) ||
               MI.getOperand(0).getReg() != Low)
        return false;
      Dirty = true;
    } else if (MI.readsRegister(R, &TRI)) {
      if (!Loaded || !Swapped)
        return false;
      if (Opc == Z80::LD8gg && MI.getOperand(0).getReg() == Z80::A &&
          MI.getOperand(1).getReg() == Low)
        Copy = &MI;
    }
    if (Opc == Z80::LD8ma)
      Copy = nullptr;
  }
  return !Dirty && !Swapped;
}

static void exchange(MachineInstr &Before, const Z80InstrInfo &TII) {
  auto X = BuildMI(*Before.getParent(), Before, Before.getDebugLoc(),
                   TII.get(Z80::EXX16));
  for (auto &MO : X->operands())
    if (MO.isUse())
      MO.setIsUndef(true);
}

static void eraseTransfers(ArrayRef<MachineInstr *> Erase) {
  for (auto *MI : Erase) {
    auto &BB = *MI->getParent();
    auto I = MI->eraseFromParent();
    if (I != BB.end() && I != BB.begin() && I->getOpcode() == Z80::EXX16 &&
        std::prev(I)->getOpcode() == Z80::EXX16) {
      std::prev(I)->eraseFromParent();
      I->eraseFromParent();
    }
  }
}

void Plan::apply(const Foreground &FG, const Z80InstrInfo &TII) {
  for (auto *MI : FG.Publish) {
    auto &BB = *MI->getParent();
    auto I = MI->getIterator();
    if (I != BB.instr_begin() && std::prev(I)->getOpcode() == Z80::EXX16)
      std::prev(I)->eraseFromParent();
    else
      exchange(*MI, TII);
    BuildMI(*MI->getParent(), MI, MI->getDebugLoc(),
            TII.get(Pair == Z80::HL ? Z80::LD16am : Z80::LD16gm), Pair)
        .addGlobalAddress(&Word);
    exchange(*MI, TII);
  }
  for (auto *Load : Consumers) {
    auto *Enable = nextCode(*Load);
    auto *Use = nextCode(*Enable);
    exchange(*Load, TII);
    BuildMI(*Load->getParent(), Load, Use->getDebugLoc(),
            TII.get(Use->getOpcode()))
        .addReg(Low);
    exchange(*Use, TII);
    Load->eraseFromParent();
    Use->eraseFromParent();
  }
  eraseTransfers(Erase);
}

// Track the physical location of an invariant across EXX. At a join only
// locations agreed on by every predecessor remain available. A call's mask
// describes the result at its return, while its body can itself be interrupted.
static bool holdsConstant(MachineFunction &Root, const Foreground *FG,
                          MachineModuleInfo &MMI, MCRegister Pair,
                          MCRegister Alt, int64_t Value,
                          ArrayRef<MachineInstr *> Erase) {
  const auto &TRI = *Root.getSubtarget().getRegisterInfo();
  struct Locations {
    bool Primary, Alternate;
  };
  DenseMap<MachineBasicBlock *, Locations> Incoming;
  SmallVector<MachineBasicBlock *, 16> Work;
  auto Visit = [&](MachineBasicBlock *BB, Locations L) {
    auto [It, New] = Incoming.try_emplace(BB, L);
    auto &Old = It->second;
    if (!New && (!Old.Primary || L.Primary) && (!Old.Alternate || L.Alternate))
      return;
    Old.Primary &= L.Primary;
    Old.Alternate &= L.Alternate;
    Work.push_back(BB);
  };
  Visit(&Root.front(), {false, !FG});
  while (!Work.empty()) {
    auto *BB = Work.pop_back_val();
    auto Known = Incoming.lookup(BB);
    bool Enabled = FG && FG->Blocks.lookup(BB) == Mode::Enabled;
    MachineInstr *Delay = nullptr;
    for (auto &MI : *BB) {
      if (MI.isDebugInstr() || MI.isInlineAsm())
        continue;
      if (llvm::is_contained(Erase, &MI)) {
        if (MI.getOpcode() == Z80::LD16ri ? !Known.Primary : !Known.Alternate)
          return false;
        continue;
      }
      if (Enabled && !Known.Alternate && Delay != &MI)
        return false;
      if (MI.getOpcode() == Z80::EXX16) {
        std::swap(Known.Primary, Known.Alternate);
        continue;
      }
      if (MI.getOpcode() == Z80::EI && FG) {
        // An EXX in the delay slot restores the alternate bank before the
        // first possible interrupt.
        Enabled = true;
        if (auto *Next = nextCode(MI);
            Next && Next->getOpcode() == Z80::EXX16) {
          Delay = Next;
          if (!Known.Primary)
            return false;
          continue;
        }
        if (!Known.Alternate)
          return false;
      }
      if (MI.getOpcode() == Z80::DI)
        Enabled = false;
      if (MI.isCall()) {
        if (FG) {
          auto *C = callee(MI, MMI);
          if (!C)
            return false;
          if (!starting(FG->Blocks.lookup(&C->front())))
            Visit(&C->front(), Known);
        }
        if (llvm::none_of(MI.operands(), [](const MachineOperand &MO) {
              return MO.isRegMask();
            }))
          return false;
      }
      if (Enabled && !MI.isCall() && !MI.isReturn() &&
          usesAlternatePair(MI, TRI))
        return false;
      if (MI.modifiesRegister(Pair, &TRI))
        Known.Primary = MI.getOpcode() == Z80::LD16ri &&
                        MI.getOperand(0).getReg() == Pair &&
                        MI.getOperand(1).isImm() &&
                        MI.getOperand(1).getImm() == Value;
      if (MI.modifiesRegister(Alt, &TRI))
        Known.Alternate = false;
      if (!FG && MI.isReturn() && !Known.Alternate)
        return false;
    }
    for (auto *Succ : BB->successors())
      Visit(Succ, Known);
  }
  return true;
}

static bool shareConstant(MachineFunction &Root, MachineFunction &IRQ,
                          const Foreground &FG, MachineModuleInfo &MMI,
                          MCRegister Pair, MCRegister Alt) {
  MachineInstr *Save = nullptr, *Init = nullptr;
  bool Swapped = false;
  for (auto &MI : IRQ.front()) {
    if (MI.isCall() || MI.isTerminator())
      break;
    if (!Swapped && MI.getOpcode() == Z80::BANK_PUSH16 &&
        MI.getOperand(0).getReg() == Alt &&
        MI.getFlag(MachineInstr::FrameSetup))
      Save = &MI;
    if (MI.getOpcode() == Z80::EXX16)
      Swapped = !Swapped;
    if (Swapped && MI.getOpcode() == Z80::LD16ri &&
        MI.getOperand(0).getReg() == Pair && MI.getOperand(1).isImm()) {
      Init = &MI;
      break;
    }
  }
  if (!Save || !Init || !IRQ.front().pred_empty())
    return false;
  SmallVector<MachineInstr *, 4> Erase{Save, Init};
  for (auto &BB : IRQ) {
    if (BB.empty() || !BB.back().isReturn()) {
      if (BB.succ_empty())
        return false;
      continue;
    }
    auto Restore = llvm::find_if(BB, [&](MachineInstr &MI) {
      return MI.getOpcode() == Z80::BANK_POP16 &&
             MI.getOperand(0).getReg() == Alt &&
             MI.getFlag(MachineInstr::FrameDestroy);
    });
    if (Restore == BB.end() || BB.back().getOpcode() != Z80::RETI16)
      return false;
    Erase.push_back(&*Restore);
  }
  int64_t Value = Init->getOperand(1).getImm();
  if (Erase.size() == 2 ||
      !holdsConstant(Root, &FG, MMI, Pair, Alt, Value, {}) ||
      !holdsConstant(IRQ, nullptr, MMI, Pair, Alt, Value, Erase))
    return false;
  eraseTransfers(Erase);
  return true;
}

/// Keep private words in the pairs selected by the interrupt handler when
/// all enabled foreground paths preserve the same physical bank. The image
/// ABI guarantees masked entry and exclusive ownership of the interrupt vector.
class Z80InterruptState final : public ModulePass {
public:
  static char ID;
  Z80InterruptState() : ModulePass(ID) {}
  StringRef getPassName() const override {
    return "Z80 interrupt register state";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<MachineModuleInfoWrapperPass>();
    AU.setPreservesAll();
  }
  bool runOnModule(Module &M) override;
};
char Z80InterruptState::ID = 0;

bool Z80InterruptState::runOnModule(Module &M) {
  MachineModuleInfo &MMI = getAnalysis<MachineModuleInfoWrapperPass>().getMMI();
  MachineFunction *Root = nullptr, *IRQ = nullptr;
  if (!M.getModuleInlineAsm().empty())
    return false;
  for (auto &F : M) {
    if (F.isDeclaration())
      continue;
    auto *MF = MMI.getMachineFunction(F);
    if (!MF && F.hasLocalLinkage())
      continue;
    if (!MF || MF->empty() || F.hasOptNone() ||
        !MF->getRegInfo().tracksLiveness() ||
        F.hasAddressTaken(nullptr, false, true, /*IgnoreLLVMUsed=*/true) ||
        F.hasFnAttribute(Attribute::Naked))
      return false;
    const auto &ST = MF->getSubtarget<Z80Subtarget>();
    if (!ST.is16Bit() || ST.hasEZ80Ops() || !ST.useAlternateRegs())
      return false;
    if (F.hasFnAttribute("interrupt")) {
      if (IRQ ||
          F.getFnAttribute("interrupt").getValueAsString() != "Generic" ||
          llvm::any_of(F.users(), [](auto *U) { return isa<CallBase>(U); }))
        return false;
      IRQ = MF;
    } else if (!F.hasLocalLinkage()) {
      if (Root || !F.doesNotReturn() || !F.use_empty())
        return false;
      Root = MF;
    }
  }
  if (!IRQ || !Root ||
      !IRQ->getTarget().getMCSubtargetInfo().hasFeature(
          Z80::FeatureWholeProgramInterruptABI))
    return false;
  auto &Frame = IRQ->getFrameInfo();
  // Removing a matched push and pop may move the saved return PC. No fixed
  // stack reference or unwind record may depend on its original offset.
  if (Frame.getNumFixedObjects() || Frame.isFrameAddressTaken() ||
      Frame.isReturnAddressTaken() || Frame.hasOpaqueSPAdjustment() ||
      !Frame.getSavePoints().empty() || !Frame.getRestorePoints().empty())
    return false;
  Foreground FG;
  if (!traceForeground(*Root, MMI, FG))
    return false;
  DenseMap<MachineFunction *, Poll> Polls;
  for (auto *MF : FG.Active)
    if (auto P = Poll::match(*MF))
      Polls.try_emplace(MF, *P);

  SmallPtrSet<MachineFunction *, 16> Seen;
  SmallVector<MachineFunction *> Work{IRQ};
  while (!Work.empty()) {
    auto *MF = Work.pop_back_val();
    if (!Seen.insert(MF).second)
      continue;
    for (auto &BB : *MF)
      for (auto &MI : BB) {
        if (opaque(MI) ||
            (MF == IRQ &&
             (MI.isCFIInstruction() || (MI.isReturn() && &MI != &BB.back()))) ||
            (MI.getOpcode() == Z80::EI &&
             (!nextCode(MI) || nextCode(MI)->getOpcode() != Z80::RETI16)))
          return false;
        if (MI.isCall() || isTailJump(MI)) {
          if (auto *C = callee(MI, MMI))
            Work.push_back(C);
          else if (!MI.getOperand(0).isSymbol() ||
                   StringRef(MI.getOperand(0).getSymbolName())
                       .starts_with("_indcall"))
            return false;
        }
      }
  }

  const auto &ST = IRQ->getSubtarget<Z80Subtarget>();
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  // Register allocation has already priced the live ranges. Only join
  // assignments that agree at both ends without displacing another value.
  SmallVector<Plan, 3> Plans;
  for (auto &MI : IRQ->front()) {
    if (MI.isCall() || MI.isTerminator())
      break;
    if ((MI.getOpcode() != Z80::LD16am && MI.getOpcode() != Z80::LD16gm) ||
        !MI.getOperand(1).isGlobal())
      continue;
    auto *G = dyn_cast<GlobalVariable>(MI.getOperand(1).getGlobal());
    auto Pair = MI.getOperand(0).getReg();
    MCRegister Alt = Pair == Z80::HL   ? Z80::HL_ALT
                     : Pair == Z80::DE ? Z80::DE_ALT
                     : Pair == Z80::BC ? Z80::BC_ALT
                                       : 0;
    if (!G || !Alt || !isPrivateWord(*G) ||
        llvm::any_of(
            Plans, [&](const Plan &P) { return P.Alt == Alt || &P.Word == G; }))
      continue;
    Plan P{*G, Pair, Alt, TRI.getSubReg(Pair, Z80::sub_low), TRI, {}, {}};
    if (!P.checkHandler(*IRQ, MMI))
      continue;
    bool Valid = true;
    for (auto [BB, State] : FG.Blocks) {
      auto It = Polls.find(BB->getParent());
      if (!P.checkBlock(*BB, State,
                        It == Polls.end() ? nullptr : &It->second) ||
          (Seen.contains(BB->getParent()) &&
           llvm::any_of(*BB, [&](auto &I) { return references(I, *G); }))) {
        Valid = false;
        break;
      }
    }
    if (Valid && P.Updates) {
      P.removePrivateTransfers(Seen, MMI);
      Plans.push_back(std::move(P));
    }
  }
  SmallVector<MCRegister, 3> Shared;
  if (!Plans.empty())
    for (auto &[MF, P] : Polls)
      P.apply(TII);
  for (auto &P : Plans) {
    for (auto *MI : P.Erase)
      FG.Active.insert(MI->getMF());
    P.apply(FG, TII);
    Shared.push_back(P.Alt);
  }
  for (auto [Pair, Alt] :
       {std::pair{Z80::HL, Z80::HL_ALT}, std::pair{Z80::DE, Z80::DE_ALT},
        std::pair{Z80::BC, Z80::BC_ALT}})
    if (shareConstant(*Root, *IRQ, FG, MMI, Pair, Alt))
      Shared.push_back(Alt);
  if (Shared.empty())
    return false;
  // Removing a push also moves each later save nearer the return address.
  auto &Saves = Frame.getCalleeSavedInfo();
  unsigned Removed = 0;
  for (auto &Save : reverse(Saves)) {
    int FI = Save.getFrameIdx();
    if (Save.isSpilledToReg() || Frame.getStackID(FI) != TargetStackID::NoAlloc)
      continue;
    if (llvm::is_contained(Shared, Save.getReg())) {
      Removed += Frame.getObjectSize(FI);
      Frame.RemoveStackObject(FI);
    } else if (Removed)
      Frame.setObjectOffset(FI, Frame.getObjectOffset(FI) + Removed);
  }
  if (Removed) {
    llvm::erase_if(Saves, [&](const CalleeSavedInfo &Save) {
      return !Save.isSpilledToReg() &&
             Frame.isDeadObjectIndex(Save.getFrameIdx());
    });
    auto &Info = *IRQ->getInfo<Z80MachineFunctionInfo>();
    Info.setCalleeSavedFrameSize(Info.getCalleeSavedFrameSize() - Removed);
  }
  FG.Active.insert(IRQ);
  for (auto *MF : FG.Active) {
    SmallVector<MachineBasicBlock *> Blocks;
    for (auto &BB : *MF)
      Blocks.push_back(&BB);
    fullyRecomputeLiveIns(Blocks);
  }
  return true;
}
} // namespace

INITIALIZE_PASS(Z80InterruptState, "z80-interrupt-state",
                "Z80 interrupt register state", false, false)

ModulePass *llvm::createZ80InterruptState() { return new Z80InterruptState(); }
