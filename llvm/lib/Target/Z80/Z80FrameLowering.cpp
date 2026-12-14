//===-- Z80FrameLowering.cpp - Z80 Frame Information ----------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the z80 implementation of TargetFrameLowering class.
//
//===----------------------------------------------------------------------===//

#include "Z80FrameLowering.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/MC/MCDwarf.h"
using namespace llvm;

#define DEBUG_TYPE "z80-frame-lowering"

Z80FrameLowering::Z80FrameLowering(const Z80Subtarget &STI)
    : TargetFrameLowering(StackGrowsDown, Align(), STI.is24Bit() ? -3 : -2),
      STI(STI), TII(*STI.getInstrInfo()), TRI(STI.getRegisterInfo()),
      Is24Bit(STI.is24Bit()), SlotSize(Is24Bit ? 3 : 2) {}

/// Return whether the function needs a dedicated frame pointer. Variable-sized
/// objects and frame-address consumers require one. Verified SP-based argument
/// loads and static-stack functions use their own addressing.
bool Z80FrameLowering::hasFPImpl(const MachineFunction &MF) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  if (MFI.hasVarSizedObjects() || MFI.isFrameAddressTaken())
    return true;
  if (MF.getInfo<Z80MachineFunctionInfo>()->usesSPArgumentLoads() ||
      MF.getInfo<Z80MachineFunctionInfo>()->hasEmptyFrame())
    return false;
  auto& F = MF.getFunction();
  if (F.hasFnAttribute("static_stack_needs_ix"))
      return false;

  // TODO: Until call frames are implemented, this needs to be short-circuited.
  // Spills were affecting SP while storing, causing stack object corruption.
  return true;

  return MF.disableFramePointerElim();
}
bool Z80FrameLowering::isFPSaved(const MachineFunction &MF) const {
  return hasFP(MF) && MF.getInfo<Z80MachineFunctionInfo>()->getUsesAltFP() ==
                          Z80MachineFunctionInfo::AFPM_None;
}
static bool hasEmptyFrame(MachineFunction &MF, ArrayRef<CalleeSavedInfo> CSI);

void Z80FrameLowering::determineCalleeSaves(MachineFunction &MF,
                                          BitVector &SavedRegs,
                                          RegScavenger *RS) const {
  TargetFrameLowering::determineCalleeSaves(MF, SavedRegs, RS);
  if (!MF.getFunction().hasFnAttribute("interrupt") ||
      MF.getFunction().hasFnAttribute(Attribute::Naked))
    return;
  // Frame setup and late scratch expansion run after allocation. Preserve
  // their possible clobbers as well as the explicitly allocated registers.
  // The dedicated IX save remains the responsibility of frame lowering.
  SavedRegs.set(Z80::AF);
  if (hasEmptyFrame(MF, {}))
    MF.getInfo<Z80MachineFunctionInfo>()->setHasEmptyFrame();
  else {
    SavedRegs.set(Is24Bit ? Z80::UHL : Z80::HL);
    SavedRegs.set(Is24Bit ? Z80::UIY : Z80::IY);
  }
  for (MCPhysReg R : TRI->getIntraCallClobberedRegs(&MF))
    if (R == Z80::AF_ALT && STI.useAlternateRegs())
      SavedRegs.set(R);
}

void Z80FrameLowering::getCalleeSaves(const MachineFunction &MF,
                                    BitVector &SavedRegs) const {
  TargetFrameLowering::getCalleeSaves(MF, SavedRegs);
  // The dedicated frame-pointer save is emitted outside the generic CSR list.
  // Report it to IPRA, otherwise callers see the prologue's IX definition as a
  // clobber and save IX again (including when IX addresses their own frame).
  if (!MF.getFunction().hasFnAttribute(Attribute::Naked)) {
    if (isFPSaved(MF))
      SavedRegs.set(TRI->getFrameRegister(MF));
    if (MF.getFunction().hasFnAttribute("static_stack_needs_ix"))
      SavedRegs.set(Z80::IX);
  }
}
bool Z80FrameLowering::hasReservedCallFrame(const MachineFunction &MF) const {
  return false; // call frames are not implemented yet
}
bool Z80FrameLowering::needsFrameIndexResolution(
    const MachineFunction &MF) const {
  return TargetFrameLowering::needsFrameIndexResolution(MF) ||
         !hasReservedCallFrame(MF);
}

Z80FrameLowering::StackAdjustmentMethod
Z80FrameLowering::getOptimalStackAdjustmentMethod(MachineFunction &MF,
                                                  int Offset, int FPOffset,
                                                  bool ScratchIsIndex,
                                                  bool UnknownOffset) const {
  if (!Offset)
    return SAM_None;

  if (MF.getFunction().hasOptNone())
    return SAM_Large;

  bool OptSize = MF.getFunction().hasOptSize();
  bool HasEZ80Ops = STI.hasEZ80Ops();

  // Optimal for small offsets
  //   POP/PUSH <scratch> for every SlotSize bytes
  unsigned PopPushCount = std::abs(Offset) / SlotSize;
  unsigned PopPushCost = OptSize ? 1 : HasEZ80Ops ? 4 : Offset > 0 ? 10 : 11;
  if (ScratchIsIndex)
    PopPushCost += OptSize || HasEZ80Ops ? 1 : 4;
  //   INC/DEC SP for remaining bytes
  unsigned IncDecCount = std::abs(Offset) % SlotSize;
  unsigned IncDecCost = OptSize || HasEZ80Ops ? 1 : 6;

  StackAdjustmentMethod BestMethod = PopPushCount ? SAM_Small : SAM_Tiny;
  unsigned BestCost = PopPushCount * PopPushCost + IncDecCount * IncDecCost;

  if (isFPSaved(MF)) {
    if (UnknownOffset || (FPOffset >= 0 && FPOffset == Offset)) {
      // Optimal if we are trying to set SP = FP, except for tiny Offset
      unsigned AllCost = 0;
      //   LD SP, FP
      AllCost += OptSize || HasEZ80Ops ? 2 : 10;

      return AllCost <= BestCost ? SAM_All : BestMethod;
    }

    if (HasEZ80Ops && FPOffset >= 0 && isInt<8>(Offset - FPOffset)) {
      // Optimal for medium offsets
      unsigned MediumCost = 0;
      //   LEA <scratch>, FP - Offset - FPOffset
      MediumCost += 3;
      //   LD SP, <scratch>
      MediumCost += ScratchIsIndex ? 2 : 1;

      if (MediumCost < BestCost) {
        BestMethod = SAM_Medium;
        BestCost = MediumCost;
      }
    }
  }

  // Optimal for large offsets
  unsigned LargeCost = 0;
  //   LD <scratch>, Offset
  LargeCost += OptSize || HasEZ80Ops ? 1 + SlotSize : 10;
  //   ADD <scratch>, SP
  LargeCost += OptSize || HasEZ80Ops ? 1 : 11;
  //   LD SP, <scratch>
  LargeCost += OptSize || HasEZ80Ops ? 1 : 6;
  if (ScratchIsIndex)
    LargeCost += OptSize || HasEZ80Ops ? 3 : 12;

  return LargeCost < BestCost ? SAM_Large : BestMethod;
}

void Z80FrameLowering::BuildStackAdjustment(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator MBBI, const DebugLoc &DL, Register ScratchReg,
    int Offset, int FPOffset, MachineInstr::MIFlag Flag,
    bool UnknownOffset) const {
  Register FrameReg = TRI->getFrameRegister(MF), ResultReg;
  bool ScratchIsIndex = Z80::I24RegClass.contains(ScratchReg) ||
                        Z80::I16RegClass.contains(ScratchReg);
  switch (getOptimalStackAdjustmentMethod(MF, Offset, FPOffset, ScratchIsIndex,
                                          UnknownOffset)) {
  case SAM_None:
    return;
  case SAM_Small:
    for (unsigned PopPushCount = std::abs(Offset) / SlotSize; PopPushCount;
         --PopPushCount)
      TII.applySPAdjust(
          *BuildMI(MBB, MBBI, DL,
                   TII.get(Offset >= 0
                               ? (Is24Bit ? Z80::POP24r : Z80::POP16r)
                               : (Is24Bit ? Z80::PUSH24r : Z80::PUSH16r)))
               .addReg(ScratchReg, getDefRegState(Offset >= 0) |
                                       getDeadRegState(Offset >= 0) |
                                       getUndefRegState(Offset < 0))
               .setMIFlag(Flag));
    LLVM_FALLTHROUGH;
  case SAM_Tiny:
    for (unsigned IncDecCount = std::abs(Offset) % SlotSize; IncDecCount;
         --IncDecCount)
      TII.applySPAdjust(
          *BuildMI(MBB, MBBI, DL,
                   TII.get(Offset >= 0 ? (Is24Bit ? Z80::INC24s : Z80::INC16s)
                                       : (Is24Bit ? Z80::DEC24s : Z80::DEC16s)))
               .setMIFlag(Flag));
    return;
  case SAM_All:
    ResultReg = FrameReg;
    break;
  case SAM_Medium:
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro),
            ScratchReg)
        .addReg(FrameReg)
        .addImm(Offset - FPOffset)
        .setMIFlag(Flag);
    ResultReg = ScratchReg;
    break;
  case SAM_Large:
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24ri : Z80::LD16ri),
            ScratchReg)
        .addImm(Offset)
        .setMIFlag(Flag);
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::ADD24as : Z80::ADD16as),
            ScratchReg)
        .addReg(ScratchReg)
        .setMIFlag(Flag)
        ->addRegisterDead(Z80::F, TRI);
    ResultReg = ScratchReg;
    break;
  }

  BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24sa : Z80::LD16sa))
      .addReg(ResultReg, RegState::Kill)
      .setMIFlag(Flag);
  if (MF.needsFrameMoves() && !hasFP(MF))
    BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createAdjustCfaOffset(nullptr, Offset)));
}

/// Save callee-saved registers and allocate space for local variables.
void Z80FrameLowering::emitPrologue(MachineFunction &MF,
                                    MachineBasicBlock &MBB) const {
  MachineBasicBlock::iterator MBBI = MBB.begin();

  // Debug location must be unknown since the first debug location is used
  // to determine the end of the prologue.
  DebugLoc DL;

  MachineFrameInfo &MFI = MF.getFrameInfo();
  int StackSize = -int(MFI.getStackSize());
  MCRegister ScratchReg = Is24Bit ? Z80::UHL : Z80::IY;
  auto LiveAtEntry = [&](MCRegister Reg) {
    return llvm::any_of(MBB.liveins(), [&](const auto &LiveIn) {
      return TRI->regsOverlap(Reg, LiveIn.PhysReg);
    });
  };
  bool PreserveIndexArgument = !Is24Bit &&
                               !MF.getFunction().hasFnAttribute("interrupt") &&
                               LiveAtEntry(ScratchReg);
  if (PreserveIndexArgument)
    ScratchReg = Z80::HL;

  while (MBBI != MBB.end() && MBBI->getFlag(MachineInstr::FrameSetup))
    ++MBBI;

  auto& F = MF.getFunction();
  if (F.hasFnAttribute("static_stack_needs_ix")) {
    assert(!hasFP(MF));
    assert(StackSize == 0);
    LLVM_DEBUG(dbgs() << "Z80FrameLowering::emitPrologue: setting up IX for static stack\n");
    std::string GlobalName = F.getName().str() + "__variables";
    Module &M = *F.getParent();
    GlobalVariable *GV = M.getGlobalVariable(GlobalName);
    assert(GV != nullptr);
    BuildMI(MBB, MBBI, DL, TII.get(Z80::PUSH16r))
        .addReg(Z80::IX)
        .setMIFlag(MachineInstr::FrameSetup);
    BuildMI(MBB, MBBI, DL, TII.get(Z80::LD16ri), Z80::IX)
        .addGlobalAddress(GV)
        .setMIFlag(MachineInstr::FrameSetup);
    return;
  }

  int FPOffset = -1;
  if (hasFP(MF)) {
    Register FrameReg = TRI->getFrameRegister(MF);
    if (Is24Bit && MF.getFunction().hasOptSize()) {
      if (StackSize) {
        BuildMI(MBB, MBBI, DL, TII.get(Z80::LD24ri), ScratchReg)
            .addImm(StackSize)
            .setMIFlag(MachineInstr::FrameSetup);
        BuildMI(MBB, MBBI, DL, TII.get(Z80::CALL24))
            .addExternalSymbol("_frameset")
            .addReg(ScratchReg, RegState::ImplicitKill)
            .addReg(Z80::AF, RegState::ImplicitDefine)
            .setMIFlag(MachineInstr::FrameSetup);
      } else {
        BuildMI(MBB, MBBI, DL, TII.get(Z80::CALL24))
            .addExternalSymbol("_frameset0")
            .addRegMask(TRI->getNoPreservedMask())
            .setMIFlag(MachineInstr::FrameSetup);
      }
      if (MF.needsFrameMoves()) {
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
                nullptr, TRI->getDwarfRegNum(FrameReg, true), 2 * SlotSize)));
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createOffset(
                nullptr, TRI->getDwarfRegNum(FrameReg, true),
                -2 * int64_t(SlotSize))));
      }
      return;
    }

    if (isFPSaved(MF)) {
      BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
          .addReg(FrameReg)
          .setMIFlag(MachineInstr::FrameSetup);
      if (MF.needsFrameMoves()) {
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(
                MCCFIInstruction::cfiDefCfaOffset(nullptr, 2 * SlotSize)));
        BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
            .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createOffset(
                nullptr, TRI->getDwarfRegNum(FrameReg, true),
                -2 * int64_t(SlotSize))));
      }
    }

    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::LD24ri : Z80::LD16ri),
            FrameReg)
        .addImm(0)
        .setMIFlag(MachineInstr::FrameSetup);
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::ADD24as : Z80::ADD16as),
            FrameReg)
        .addReg(FrameReg)
        .setMIFlag(MachineInstr::FrameSetup)
        ->addRegisterDead(Z80::F, TRI);
    FPOffset = 0;
    if (MF.needsFrameMoves())
      BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
          .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createDefCfaRegister(
              nullptr, TRI->getDwarfRegNum(FrameReg, true))));
  }

  // A push used only to reserve space preserves the incoming value of HL.
  // An index register would need an extra prefix on every push.
  if (!Is24Bit && !MF.getFunction().hasOptNone() &&
      getOptimalStackAdjustmentMethod(MF, StackSize, FPOffset, false, false) ==
          SAM_Small)
    ScratchReg = Z80::HL;
  auto Method = getOptimalStackAdjustmentMethod(
      MF, StackSize, FPOffset, Z80::I16RegClass.contains(ScratchReg), false);
  bool SaveScratch = PreserveIndexArgument && LiveAtEntry(ScratchReg) &&
                     (Method == SAM_Large || Method == SAM_Medium);
  if (SaveScratch) {
    // A live input pair can temporarily occupy the first two frame bytes.
    // Restore it before local instructions initialize or spill into them.
    assert(hasFP(MF) && StackSize <= -2);
    BuildMI(MBB, MBBI, DL, TII.get(Z80::PUSH16r))
        .addReg(ScratchReg)
        .setMIFlag(MachineInstr::FrameSetup);
  }
  BuildStackAdjustment(MF, MBB, MBBI, DL, ScratchReg,
                       StackSize + (SaveScratch ? 2 : 0), FPOffset,
                       MachineInstr::FrameSetup);
  if (SaveScratch)
    for (auto [Reg, Offset] : {std::pair{Z80::L, -2},
                              std::pair{Z80::H, -1}})
      BuildMI(MBB, MBBI, DL, TII.get(Z80::LD8ro), Reg)
          .addReg(TRI->getFrameRegister(MF))
          .addImm(Offset)
          .setMIFlag(MachineInstr::FrameSetup);
}

void Z80FrameLowering::emitEpilogue(MachineFunction &MF,
                                    MachineBasicBlock &MBB) const {
  MachineBasicBlock::iterator MBBI = MBB.getFirstTerminator();

  DebugLoc DL = MBB.findDebugLoc(MBBI);

  MachineFrameInfo &MFI = MF.getFrameInfo();
  int StackSize = int(MFI.getStackSize());

  const TargetRegisterClass *ScratchRC =
      Is24Bit ? &Z80::A24RegClass : &Z80::A16RegClass;
  TargetRegisterClass::iterator ScratchReg = ScratchRC->begin();
  for (; MBBI->readsRegister(TRI->getSubReg(*ScratchReg, Z80::sub_low), TRI);
       ++ScratchReg)
    assert(ScratchReg != ScratchRC->end() &&
           "Could not allocate a scratch register!");
  bool HasFP = hasFP(MF);
  assert((HasFP || *ScratchReg != TRI->getFrameRegister(MF)) &&
         "Cannot allocate csr as scratch register!");

  while (MBBI != MBB.begin())
    if (!(--MBBI)->getFlag(MachineInstr::FrameDestroy)) {
      ++MBBI;
      break;
    }

  while (MBBI != MBB.begin()) {
    MachineBasicBlock::iterator PI = std::prev(MBBI);
    unsigned Opc = PI->getOpcode();
    if ((Opc == Z80::POP24r || Opc == Z80::POP16r) &&
        PI->getOperand(0).isDead()) {
      StackSize += SlotSize;
    } else if (Opc == Z80::LD24sa || Opc == Z80::LD16sa) {
      bool Is24Bit = Opc == Z80::LD24sa;
      unsigned Reg = PI->getOperand(0).getReg();
      if (PI == MBB.begin())
        break;
      MachineBasicBlock::iterator AI = std::prev(PI);
      Opc = AI->getOpcode();
      if (AI == MBB.begin() || Opc != (Is24Bit ? Z80::ADD24as : Z80::ADD16as) ||
          AI->getOperand(0).getReg() != Reg ||
          AI->getOperand(1).getReg() != Reg)
        break;
      MachineBasicBlock::iterator LI = std::prev(AI);
      Opc = LI->getOpcode();
      if (Opc != (Is24Bit ? Z80::LD24ri : Z80::LD16ri) ||
          LI->getOperand(0).getReg() != Reg)
        break;
      StackSize += LI->getOperand(1).getImm();
      LI->removeFromParent();
      AI->removeFromParent();
    } else
      break;
    PI->removeFromParent();
  }

  auto& F = MF.getFunction();
  if (F.hasFnAttribute("static_stack_needs_ix")) {
    assert(!hasFP(MF));
    assert(StackSize == 0);
    LLVM_DEBUG(dbgs() << "Z80FrameLowering::emitEpilogue: popping IX for static stack\n");
    std::string GlobalName = F.getName().str() + "__variables";
    Module &M = *F.getParent();
    GlobalVariable *GV = M.getGlobalVariable(GlobalName);
    assert(GV != nullptr);
    BuildMI(MBB, MBBI, DL, TII.get(Z80::POP16r), Z80::IX)
        .setMIFlag(MachineInstr::FrameDestroy);
    return;
  }

  BuildStackAdjustment(MF, MBB, MBBI, DL, *ScratchReg, StackSize,
                       HasFP ? StackSize : -1, MachineInstr::FrameDestroy,
                       MFI.hasVarSizedObjects());

  if (isFPSaved(MF)) {
    Register FrameReg = TRI->getFrameRegister(MF);
    BuildMI(MBB, MBBI, DL, TII.get(Is24Bit ? Z80::POP24r : Z80::POP16r),
            FrameReg)
        .setMIFlags(MachineInstr::FrameDestroy);
    if (MF.needsFrameMoves()) {
      BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
          .addCFIIndex(MF.addFrameInst(MCCFIInstruction::cfiDefCfa(
              nullptr, TRI->getDwarfRegNum(TRI->getStackRegister(), true),
              SlotSize)));
      BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
          .addCFIIndex(MF.addFrameInst(MCCFIInstruction::createRestore(
              nullptr, TRI->getDwarfRegNum(FrameReg, true))));
    }
  }
}

static Z80MachineFunctionInfo::AltFPMode
shouldUseAltFP(MachineFunction &MF, MCRegister AltFPReg,
               const TargetRegisterInfo *TRI) {
  MachineFrameInfo& MFI = MF.getFrameInfo();
  if (MF.getFunction().hasFnAttribute("interrupt") ||
      MF.getFunction().hasOptSize() || MFI.hasVarSizedObjects() ||
      MF.disableFramePointerElim())
    return Z80MachineFunctionInfo::AFPM_None;
  // The prologue writes the frame pointer before any argument copies.
  // Even a partial frame would destroy an incoming index register or lane.
  if (llvm::any_of(MF.front().liveins(), [&](const auto &LiveIn) {
        return TRI->regsOverlap(AltFPReg, LiveIn.PhysReg);
      }))
    return Z80MachineFunctionInfo::AFPM_None;
  if (!MF.getRegInfo().isPhysRegUsed(AltFPReg))
    return Z80MachineFunctionInfo::AFPM_Full;
  MachineBasicBlock::iterator LastFrameIdx;
  bool AltFPModified = false;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      if (AltFPModified) {
        for (const MachineOperand &MO : MI.operands())
          if (MO.isFI() || (MO.isRegMask() && MO.clobbersPhysReg(AltFPReg)))
            return Z80MachineFunctionInfo::AFPM_None;
      } else if (MI.modifiesRegister(AltFPReg, TRI))
        AltFPModified = true;
    }
    AltFPModified = true;
  }
  return Z80MachineFunctionInfo::AFPM_Partial;
}

/// Read a leaf function's first stack word without a dedicated frame pointer.
/// The load stays at its original position and preserves the return address,
/// argument bytes and SP. AF must be dead there. Other stack objects, stack
/// adjustments, unwind information and explicit frame-pointer requests retain
/// their normal frame representation.
static bool useStackArgumentPops(MachineFunction &MF,
                                ArrayRef<CalleeSavedInfo> CSI) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  const auto &TII = *ST.getInstrInfo();
  const auto &TRI = *ST.getRegisterInfo();
  auto &MFI = MF.getFrameInfo();
  const auto &F = MF.getFunction();
  if (!ST.is16Bit() || ST.hasEZ80Ops() || !CSI.empty() ||
      MFI.getObjectIndexBegin() == 0 ||
      (F.getCallingConv() != CallingConv::C &&
       F.getCallingConv() != CallingConv::Fast &&
       F.getCallingConv() != CallingConv::Z80_BankState) ||
      F.isVarArg() || F.hasOptNone() || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute("interrupt") ||
      F.hasFnAttribute("static_stack_needs_ix") || MF.needsFrameMoves() ||
      MFI.hasVarSizedObjects() || MFI.isFrameAddressTaken() ||
      MFI.isReturnAddressTaken() || MFI.hasStackMap() || MFI.hasPatchPoint() ||
      MF.disableFramePointerElim())
    return false;
  for (int I = 0; I != MFI.getObjectIndexEnd(); ++I)
    if (!MFI.isDeadObjectIndex(I))
      return false;

  MachineInstr *Load = nullptr;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      if (MI.isCall() || MI.isInlineAsm() || MI.isCFIInstruction() ||
          (MI.getOpcode() != Z80::RET16 &&
           (MI.readsRegister(Z80::SPS, &TRI) ||
            MI.modifiesRegister(Z80::SPS, &TRI))))
        return false;
      for (const auto &MO : MI.operands()) {
        if (!MO.isFI())
          continue;
        int FI = MO.getIndex();
        if (Load || &MBB != &MF.front() || MI.isBundled() ||
            MI.getOpcode() != Z80::LD88ro || &MO != &MI.getOperand(1) ||
            !MFI.isFixedObjectIndex(FI) || MFI.getObjectOffset(FI) != 0 ||
            MFI.getObjectSize(FI) != 2 || MI.getOperand(2).getImm() != 0 ||
            !Z80::R16RegClass.contains(MI.getOperand(0).getReg()) ||
            MI.hasOrderedMemoryRef())
          return false;
        Load = &MI;
      }
    }
  if (!Load)
    return false;
  auto &MBB = *Load->getParent();
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(MBB);
  for (auto I = MBB.rbegin(); &*I != Load; ++I)
    Live.stepBackward(*I);
  if (!Live.available(Z80::AF))
    return false;

  // POP AF holds the return address while the next POP reads the argument.
  // Both pushes restore the original stack bytes before ordinary code resumes.
  // The intervening pair transfers preserve every bit of AF.
  auto DL = Load->getDebugLoc();
  Register Dst = Load->getOperand(0).getReg();
  BuildMI(MBB, *Load, DL, TII.get(Z80::POP16AF));
  BuildMI(MBB, *Load, DL, TII.get(Z80::POP16r), Dst)
      .cloneMemRefs(*Load);
  BuildMI(MBB, *Load, DL, TII.get(Z80::PUSH16r)).addReg(Dst);
  BuildMI(MBB, *Load, DL, TII.get(Z80::PUSH16AF));
  Load->eraseFromParent();
  MF.getInfo<Z80MachineFunctionInfo>()->setUsesSPArgumentLoads();
  return true;
}

/// Recognize a fully allocated function that needs no frame storage or base.
/// Explicit frame requests, frame observations and unwind metadata retain their
/// normal frame. Calls with register arguments can use the ordinary stack.
static bool hasEmptyFrame(MachineFunction &MF, ArrayRef<CalleeSavedInfo> CSI) {
  const auto &MFI = MF.getFrameInfo();
  const auto &F = MF.getFunction();
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  // Bank-state and interrupt callee saves use balanced stack operations
  // without an address base. They need no frame pointer when no frame objects
  // remain.
  if ((!F.hasFnAttribute("interrupt") &&
       llvm::any_of(CSI,
                    [](const CalleeSavedInfo &C) {
                      return !Z80::ALT16RegClass.contains(C.getReg());
                    })) ||
      MFI.hasVarSizedObjects() || MFI.hasOpaqueSPAdjustment() ||
      MFI.isFrameAddressTaken() || MFI.isReturnAddressTaken() ||
      MFI.hasStackMap() || MFI.hasPatchPoint() || F.isVarArg() ||
      F.hasOptNone() || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute("static_stack_needs_ix") || MF.needsFrameMoves() ||
      MF.disableFramePointerElim())
    return false;
  // Bank allocation can remove every spill while leaving dead frame-object
  // entries behind. Only surviving objects require stack storage.
  for (int I = MFI.getObjectIndexBegin(), E = MFI.getObjectIndexEnd(); I != E;
       ++I)
    if (!MFI.isDeadObjectIndex(I))
      return false;
  MCRegister FrameReg = ST.is24Bit() ? Z80::UIX : Z80::IX;
  for (const auto &MBB : MF)
    for (const auto &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      // Inline assembly exposes register dependencies through its operands and
      // clobbers. Only explicit stack accesses require the normal frame
      // representation.
      if (MI.isCFIInstruction() ||
          (MI.isInlineAsm() &&
           (MI.readsRegister(ST.getRegisterInfo()->getStackRegister(), &TRI) ||
            MI.modifiesRegister(ST.getRegisterInfo()->getStackRegister(),
                                &TRI))) ||
          MI.readsRegister(FrameReg, &TRI) ||
          MI.modifiesRegister(FrameReg, &TRI) ||
          (TII.isFrameInstr(MI) && TII.getFrameAdjustment(MI)))
        return false;
      for (const auto &MO : MI.operands())
        if (MO.isFI())
          return false;
    }
  return true;
}

static bool isWordSpillSlot(const MachineFrameInfo &MFI, int FI) {
  return FI >= 0 && MFI.isSpillSlotObjectIndex(FI) &&
         MFI.getStackID(FI) == TargetStackID::Default &&
         MFI.getObjectSize(FI) == 2;
}

static int wordSpill(const MachineInstr &MI, const MachineFrameInfo &MFI) {
  if ((MI.getOpcode() != Z80::LD88ro && MI.getOpcode() != Z80::LD88or) ||
      MI.isBundled() || MI.getNumOperands() != 3 || !MI.hasOneMemOperand() ||
      MI.hasOrderedMemoryRef())
    return -1;
  unsigned Op = MI.getOpcode() == Z80::LD88ro ? 1 : 0;
  if (!MI.getOperand(Op).isFI() || !MI.getOperand(Op + 1).isImm() ||
      MI.getOperand(Op + 1).getImm())
    return -1;
  int FI = MI.getOperand(Op).getIndex();
  return isWordSpillSlot(MFI, FI) ? FI : -1;
}

// Every incoming edge must agree on the stack depth. A byte spill can
// occupy the high byte of AF if the reload can also replace the flags.
static void foldSingleSpill(MachineFunction &MF) {
  auto &MFI = MF.getFrameInfo();
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops() || !MF.getRegInfo().tracksLiveness() ||
      MFI.getNumFixedObjects() || !MFI.getObjectIndexEnd() ||
      MFI.hasVarSizedObjects() || MFI.hasOpaqueSPAdjustment() ||
      MFI.isFrameAddressTaken() || MFI.isReturnAddressTaken() ||
      MFI.hasStackMap() || MFI.hasPatchPoint() || MF.needsFrameMoves() ||
      MF.getFunction().hasOptNone() || MF.getFunction().isVarArg() ||
      MF.getFunction().hasFnAttribute(Attribute::Naked) ||
      ST.getRegisterInfo()->hasStackRealignment(MF))
    return;
  int Slot = -1;
  for (int I = 0; I < MFI.getObjectIndexEnd(); ++I) {
    if (MFI.isDeadObjectIndex(I))
      continue;
    if (Slot != -1 || !MFI.isSpillSlotObjectIndex(I) ||
        (MFI.getObjectSize(I) != 1 && MFI.getObjectSize(I) != 2) ||
        MFI.getStackID(I) != TargetStackID::Default)
      return;
    Slot = I;
  }
  if (Slot == -1)
    return;

  const auto &TII = *ST.getInstrInfo();
  const auto &TRI = *ST.getRegisterInfo();
  DenseMap<MachineBasicBlock *, bool> Depth;
  SmallVector<MachineBasicBlock *, 8> Work{&MF.front()};
  Depth[&MF.front()] = false;
  const bool Word = MFI.getObjectSize(Slot) == 2;
  SmallVector<std::pair<MachineInstr *, bool>, 4> Accesses;
  while (!Work.empty()) {
    auto *BB = Work.pop_back_val();
    if (BB->hasAddressTaken() || BB->isEHPad() ||
        BB->isInlineAsmBrIndirectTarget())
      return;
    bool Saved = Depth.lookup(BB);
    bool Reload = false;
    for (auto &MI : *BB) {
      if (MI.isInlineAsm() || MI.isCFIInstruction() || MI.isBundled() ||
          (MI.isReturn() && Saved))
        return;
      if (TII.isFrameInstr(MI)) {
        if (TII.getFrameTotalSize(MI) || TII.getFrameAdjustment(MI))
          return;
        continue;
      }
      if (!MI.isCall() && !MI.isReturn() &&
          (MI.readsRegister(Z80::SPS, &TRI) ||
           MI.modifiesRegister(Z80::SPS, &TRI)))
        return;
      if (llvm::none_of(MI.operands(), [](auto &MO) { return MO.isFI(); }))
        continue;
      bool Load = MI.mayLoad();
      if (Word) {
        if (wordSpill(MI, MFI) != Slot || (Load && !Saved))
          return;
      } else {
        int FI;
        if (MI.getOpcode() != (Saved ? Z80::LD8ro : Z80::LD8or) ||
            MI.getNumOperands() != 3 || !MI.hasOneMemOperand() ||
            MI.hasOrderedMemoryRef() ||
            (Saved ? TII.isLoadFromStackSlot(MI, FI)
                   : TII.isStoreToStackSlot(MI, FI)) != Z80::A ||
            FI != Slot)
          return;
      }
      if (!Load && MI.getOperand(2).isUndef())
        return;
      Reload |= Load;
      Accesses.emplace_back(&MI, !Load && Saved);
      Saved = !Load;
    }
    if (Reload && !Word) {
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(*BB);
      for (auto &MI : reverse(*BB)) {
        int FI;
        if (TII.isLoadFromStackSlot(MI, FI) && !Live.available(Z80::F))
          return;
        Live.stepBackward(MI);
      }
    }
    if (BB->succ_empty() && Saved)
      return;
    for (auto *Succ : BB->successors()) {
      auto [It, Inserted] = Depth.try_emplace(Succ, Saved);
      if (Inserted)
        Work.push_back(Succ);
      else if (It->second != Saved)
        return;
    }
  }
  if (Depth.size() != MF.size() || Accesses.empty())
    return;
  for (auto [MI, Overwrite] : Accesses) {
    bool Load = MI->mayLoad();
    auto &BB = *MI->getParent();
    DebugLoc DL = MI->getDebugLoc();
    if (Word) {
      // A second store replaces the entire saved word, so an interrupt
      // may reuse its space while SP advances to the original depth.
      if (Overwrite) {
        BuildMI(BB, MI, DL, TII.get(Z80::INC16s));
        BuildMI(BB, MI, DL, TII.get(Z80::INC16s));
      }
      BuildMI(BB, MI, DL, TII.get(Load ? Z80::POP16r : Z80::PUSH16r))
          .add(MI->getOperand(Load ? 0 : 2));
    } else {
      auto Op =
          BuildMI(BB, MI, DL, TII.get(Load ? Z80::POP16AF : Z80::PUSH16AF));
      if (!Load) {
        Op->findRegisterUseOperand(Z80::AF, nullptr)->setIsUndef();
        Op.addReg(Z80::A, RegState::Implicit);
      }
    }
    MI->eraseFromParent();
  }
  MFI.RemoveStackObject(Slot);
}

bool Z80FrameLowering::assignCalleeSavedSpillSlots(
    MachineFunction &MF, const TargetRegisterInfo *TRI,
    std::vector<CalleeSavedInfo> &CSI) const {
  auto &FuncInfo = *MF.getInfo<Z80MachineFunctionInfo>();
  useStackArgumentPops(MF, CSI);
  foldSingleSpill(MF);
  // Decide after allocation so an unexpected spill cannot invalidate the
  // reserved-register set used by the allocator.
  if (hasEmptyFrame(MF, CSI))
    FuncInfo.setHasEmptyFrame();
  if (hasFP(MF))
    FuncInfo.setUsesAltFP(shouldUseAltFP(MF, Is24Bit ? Z80::UIY : Z80::IY, TRI));
  MF.getRegInfo().freezeReservedRegs();

  unsigned CalleeSavedFrameSize =
      (isFPSaved(MF) ? SlotSize : 0) + CSI.size() * SlotSize;
  FuncInfo.setCalleeSavedFrameSize(CalleeSavedFrameSize);

  // PUSH allocates its own storage below the return address. Describe each
  // save in push order so frame consumers can identify the saved register
  // without reserving the same bytes again in the local frame.
  auto &MFI = MF.getFrameInfo();
  int64_t Offset = getOffsetOfLocalArea();
  for (auto &Save : reverse(CSI)) {
    int FI =
        MFI.CreateSpillStackObject(SlotSize, Align(1), TargetStackID::NoAlloc);
    Offset -= SlotSize;
    MFI.setObjectOffset(FI, Offset);
    Save.setFrameIdx(FI);
  }

  return true;
}

bool Z80FrameLowering::spillCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  const MachineFunction &MF = *MBB.getParent();
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  DebugLoc DL = MBB.findDebugLoc(MI);
  for (unsigned i = CSI.size(); i != 0; --i) {
    unsigned Reg = CSI[i - 1].getReg();

    bool isLiveIn = MRI.isLiveIn(Reg);
    if (!isLiveIn)
      MBB.addLiveIn(Reg);

    // Decide whether we can add a kill flag to the use.
    bool CanKill = !isLiveIn;
    if (CanKill) {
      for (MCRegAliasIterator AReg(Reg, TRI, false); AReg.isValid(); ++AReg) {
        if (MRI.isLiveIn(*AReg)) {
          CanKill = false;
          break;
        }
      }
    }

    // Do not set a kill flag on values that are also marked as live-in. This
    // happens with the @llvm.returnaddress intrinsic and with arguments
    // passed in callee saved registers.
    // Omitting the kill flags is conservatively correct even if the live-in
    // is not used after all.
    if (Reg == Z80::AF_ALT)
      BuildMI(MBB, MI, DL,
              TII.get(Is24Bit ? Z80::BANK_PUSH24AF : Z80::BANK_PUSH16AF))
          .setMIFlag(MachineInstr::FrameSetup);
    else if (Z80::ALT16RegClass.contains(Reg) ||
             Z80::ALT24RegClass.contains(Reg))
      BuildMI(MBB, MI, DL,
              TII.get(Is24Bit ? Z80::BANK_PUSH24 : Z80::BANK_PUSH16))
          .addReg(Reg, getKillRegState(CanKill))
          .setMIFlag(MachineInstr::FrameSetup);
    else if (Reg == Z80::AF)
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF))
          .setMIFlag(MachineInstr::FrameSetup);
    else
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
          .addReg(Reg, getKillRegState(CanKill))
          .setMIFlag(MachineInstr::FrameSetup);
  }
  return true;
}
bool Z80FrameLowering::restoreCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    MutableArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  const MachineFunction &MF = *MBB.getParent();
  DebugLoc DL = MBB.findDebugLoc(MI);
  for (unsigned i = 0, e = CSI.size(); i != e; ++i) {
    unsigned Reg = CSI[i].getReg();

    if (Reg == Z80::AF_ALT)
      BuildMI(MBB, MI, DL,
              TII.get(Is24Bit ? Z80::BANK_POP24AF : Z80::BANK_POP16AF))
          .setMIFlag(MachineInstr::FrameDestroy);
    else if (Z80::ALT16RegClass.contains(Reg) ||
             Z80::ALT24RegClass.contains(Reg))
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::BANK_POP24 : Z80::BANK_POP16),
              Reg)
          .setMIFlag(MachineInstr::FrameDestroy);
    else if (Reg == Z80::AF)
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::POP24AF : Z80::POP16AF))
          .setMIFlag(MachineInstr::FrameDestroy);
    else
      BuildMI(MBB, MI, DL, TII.get(Is24Bit ? Z80::POP24r : Z80::POP16r), Reg)
          .setMIFlag(MachineInstr::FrameDestroy);
  }
  return true;
}

static bool canUseStackTop(const MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  const auto &MFI = MF.getFrameInfo();
  return ST.is16Bit() && !ST.hasEZ80Ops() && !MF.getFunction().hasOptNone() &&
         !MF.getFunction().hasFnAttribute(Attribute::Naked) &&
         !ST.getRegisterInfo()->hasStackRealignment(MF) &&
         !MFI.hasVarSizedObjects() && !MFI.hasOpaqueSPAdjustment() &&
         MFI.getSavePoints().empty() && MFI.getRestorePoints().empty();
}

void Z80FrameLowering::orderFrameObjects(const MachineFunction &MF,
                                         SmallVectorImpl<int> &Objects) const {
  if (Objects.size() < 2 || !canUseStackTop(MF))
    return;
  const auto &MFI = MF.getFrameInfo();
  if (llvm::none_of(Objects, [&](int FI) { return isWordSpillSlot(MFI, FI); }))
    return;

  // The last object in a downward-growing frame can be accessed through SP.
  // Two indexed byte transfers take six bytes. A POP and PUSH take two
  // bytes for a normal pair, and advancing SP twice before a PUSH takes three.
  SmallVector<unsigned, 16> Savings(MFI.getObjectIndexEnd());
  for (const auto &MBB : MF)
    for (const auto &MI : MBB)
      if (int FI = wordSpill(MI, MFI); FI >= 0)
        Savings[FI] += MI.getOpcode() == Z80::LD88ro ? 4 : 3;
  auto Best = llvm::max_element(
      Objects, [&](int A, int B) { return Savings[A] < Savings[B]; });
  if (Savings[*Best] > Savings[Objects.back()])
    std::rotate(Best, std::next(Best), Objects.end());
}

// An allocation PUSH can initialize a spill slot when its value is available
// at entry. Count back from the final SP through the allocation instructions
// so callee saves and padding cannot be mistaken for the slot.
static void foldInitialSpill(MachineFunction &MF, int LocalArea) {
  auto &Entry = MF.front();
  const auto &MFI = MF.getFrameInfo();
  auto Store = llvm::find_if_not(Entry, [](const MachineInstr &MI) {
    return MI.getFlag(MachineInstr::FrameSetup);
  });
  if (Store == Entry.end() || Store->getOpcode() != Z80::LD88or)
    return;
  int FI = wordSpill(*Store, MFI);
  if (FI < 0 || Store->getOperand(2).isUndef() ||
      Store->getOperand(2).getSubReg())
    return;
  int64_t Offset = MFI.getObjectOffset(FI) - LocalArea + MFI.getStackSize();
  auto I = Store;
  while (I != Entry.begin() && Offset >= 0) {
    --I;
    if (I->isBundled())
      return;
    if (I->getOpcode() == Z80::DEC16s) {
      --Offset;
      continue;
    }
    if (I->getOpcode() != Z80::PUSH16r || !I->getOperand(0).isUndef() ||
        !I->memoperands_empty())
      return;
    if (!Offset) {
      I->getOperand(0).setReg(Store->getOperand(2).getReg());
      I->getOperand(0).setIsUndef(false);
      I->getOperand(0).setIsKill(Store->getOperand(2).isKill());
      I->cloneMemRefs(MF, *Store);
      Store->eraseFromParent();
      return;
    }
    Offset -= 2;
  }
}

// SET and RES can update a byte of a private spill in place. They leave
// the flags unchanged and do not produce the register copies of the result.
static void foldSpillBits(MachineFunction &MF, const Z80InstrInfo &TII,
                          const TargetRegisterInfo &TRI) {
  const auto &MFI = MF.getFrameInfo();
  for (auto &MBB : MF) {
    if (llvm::none_of(MBB,
                      [](auto &MI) { return MI.getOpcode() == Z80::LD88or; }))
      continue;
    LiveRegUnits Live(TRI);
    Live.addLiveOuts(MBB);
    for (auto I = MBB.end(); I != MBB.begin();) {
      auto Store = --I;
      if (Store->getOpcode() != Z80::LD88or || Store->isBundled() ||
          !Live.available(Z80::AF) ||
          !Live.available(Store->getOperand(2).getReg())) {
        Live.stepBackward(*Store);
        continue;
      }
      Live.stepBackward(*Store);
      int FI = wordSpill(*Store, MFI);
      if (FI < 0 || Store->getOperand(2).isUndef())
        continue;
      auto First = Store;
      unsigned Distance = 0;
      while (Distance < 4 && First != MBB.begin()) {
        --First;
        ++Distance;
      }
      Register Pair = Store->getOperand(2).getReg();
      if (Distance != 4 || First->getOpcode() != Z80::LD88ro ||
          wordSpill(*First, MFI) != FI || First->getOperand(0).getReg() != Pair)
        continue;
      auto Copy = std::next(First);
      auto Op = std::next(Copy);
      auto Result = std::next(Op);
      auto PlainCopy = [](const MachineInstr &MI) {
        return MI.isFullCopy() && !MI.isBundled() && MI.getNumOperands() == 2 &&
               !MI.getOperand(1).isUndef();
      };
      if (!PlainCopy(*Copy) || !PlainCopy(*Result) ||
          Copy->getOperand(0).getReg() != Z80::A ||
          Result->getOperand(1).getReg() != Z80::A ||
          (Op->getOpcode() != Z80::OR8ai && Op->getOpcode() != Z80::AND8ai) ||
          Op->isBundled() || Op->getNumOperands() != 4 ||
          !Op->getOperand(0).isImm())
        continue;
      bool Set = Op->getOpcode() == Z80::OR8ai;
      uint8_t Mask = Op->getOperand(0).getImm();
      if (!Set)
        Mask = ~Mask;
      Register Byte = Copy->getOperand(1).getReg();
      bool High = Byte == TRI.getSubReg(Pair, Z80::sub_high);
      if (!isPowerOf2_32(Mask) || Result->getOperand(0).getReg() != Byte ||
          (!High && Byte != TRI.getSubReg(Pair, Z80::sub_low)))
        continue;
      auto *MMO = MF.getMachineMemOperand(
          MachinePointerInfo::getFixedStack(MF, FI, High),
          MachineMemOperand::MOLoad | MachineMemOperand::MOStore, 1, Align(1));
      auto Update = BuildMI(MBB, First, Op->getDebugLoc(),
                            TII.get(Set ? Z80::SET8ob : Z80::RES8ob))
                        .addFrameIndex(FI)
                        .addImm(High)
                        .addImm(Log2_32(Mask))
                        .addMemOperand(MMO);
      MBB.erase(First, std::next(Store));
      I = Update->getIterator();
      Live.removeReg(Pair);
    }
  }
}

void Z80FrameLowering::processFunctionBeforeFrameIndicesReplaced(
    MachineFunction &MF, RegScavenger *RS) const {
  const auto &MFI = MF.getFrameInfo();
  if (!canUseStackTop(MF) || MFI.getStackSize() < 2 || !hasFP(MF))
    return;
  foldSpillBits(MF, TII, *TRI);
  if (!isFPSaved(MF))
    return;
  foldInitialSpill(MF, getOffsetOfLocalArea());
  int Top = -1;
  for (int FI = 0; FI < MFI.getObjectIndexEnd(); ++FI)
    if (!MFI.isDeadObjectIndex(FI) && isWordSpillSlot(MFI, FI) &&
        MFI.getObjectOffset(FI) - getOffsetOfLocalArea() ==
            -int64_t(MFI.getStackSize())) {
      Top = FI;
      break;
    }
  if (Top < 0)
    return;

  // Every block must restore the frame depth at its outgoing edges. A
  // temporary push moves the slot away from SP until the matching pop.
  SmallVector<MachineInstr *, 8> Accesses;
  for (auto &MBB : MF) {
    int Delta = 0;
    for (auto &MI : MBB) {
      if (TII.isFrameInstr(MI)) {
        if (TII.getFrameAdjustment(MI))
          return;
        continue;
      }
      if (MI.getFlag(MachineInstr::FrameDestroy))
        break;
      if (MI.getFlag(MachineInstr::FrameSetup) || MI.isReturn() || MI.isCall())
        continue;
      if (MI.modifiesRegister(Z80::SPS, TRI)) {
        int Adjust = TII.getSPAdjust(MI);
        if (!Adjust)
          return;
        Delta += Adjust;
        if (Delta > 0)
          return;
      }
      if (!Delta && wordSpill(MI, MFI) == Top)
        Accesses.push_back(&MI);
    }
    if (Delta)
      return;
  }

  // An interrupt can overwrite bytes below SP. Only expose a private word
  // whose complete value is in a register until the PUSH restores the slot.
  for (MachineInstr *MI : Accesses) {
    MachineBasicBlock &MBB = *MI->getParent();
    DebugLoc DL = MI->getDebugLoc();
    if (MI->getOpcode() == Z80::LD88ro) {
      Register Reg = MI->getOperand(0).getReg();
      BuildMI(MBB, MI, DL, TII.get(Z80::POP16r), Reg).cloneMemRefs(*MI);
      BuildMI(MBB, MI, DL, TII.get(Z80::PUSH16r)).addReg(Reg);
    } else {
      BuildMI(MBB, MI, DL, TII.get(Z80::INC16s));
      BuildMI(MBB, MI, DL, TII.get(Z80::INC16s));
      BuildMI(MBB, MI, DL, TII.get(Z80::PUSH16r))
          .add(MI->getOperand(2))
          .cloneMemRefs(*MI);
    }
    MI->eraseFromParent();
  }
}

void Z80FrameLowering::processFunctionBeforeFrameFinalized(
    MachineFunction &MF, RegScavenger *RS) const {
  MachineFrameInfo &MFI = MF.getFrameInfo();
  MFI.setMaxCallFrameSize(0); // call frames are not implemented yet
  if (MF.getInfo<Z80MachineFunctionInfo>()->getHasIllegalLEA() ||
      MFI.estimateStackSize(MF) > 0x80 - 2) {
    int64_t MinFixedObjOffset = -int64_t(SlotSize);
    for (int I = MFI.getObjectIndexBegin(); I < 0; ++I)
      MinFixedObjOffset = std::min(MinFixedObjOffset, MFI.getObjectOffset(I));
    int FI = MFI.CreateFixedSpillStackObject(
        SlotSize, MinFixedObjOffset - SlotSize * (1 + isFPSaved(MF)));
    RS->addScavengingFrameIndex(FI);
  }

  // Emit extra CFI_INSTRUCTION as necessary.
  if (!MF.needsFrameMoves() || hasFP(MF))
    return;
  for (auto &MBB : MF)
    for (auto &MI : MBB)
      TII.applySPAdjust(MI);
}

MachineBasicBlock::iterator Z80FrameLowering::eliminateCallFramePseudoInstr(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator I) const {
  if (!hasReservedCallFrame(MF)) {
    if (int Amount = TII.getFrameAdjustment(*I)) {
      Register ScratchReg = I->getOperand(I->getNumOperands() - 1).getReg();
      assert(ScratchReg.isPhysical() &&
             "Reg alloc should have already happened.");
      BuildStackAdjustment(MF, MBB, I, I->getDebugLoc(), ScratchReg, Amount);
    }
  }

  return MBB.erase(I);
}
