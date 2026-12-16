//===-- Z80RegisterInfo.cpp - Z80 Register Information --------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the Z80 implementation of the TargetRegisterInfo class.
//
//===----------------------------------------------------------------------===//

#include "Z80RegisterInfo.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80CallingConv.h"
#include "Z80FrameLowering.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetFrameLowering.h"
#include "llvm/Support/Debug.h"
using namespace llvm;

#define DEBUG_TYPE "z80reginfo"

#define GET_REGINFO_TARGET_DESC
#include "Z80GenRegisterInfo.inc"

MCRegister Z80RegisterInfo::getExchangedByte(MCRegister R) {
  switch (R) {
  case Z80::B:
    return Z80::B_ALT;
  case Z80::C:
    return Z80::C_ALT;
  case Z80::D:
    return Z80::D_ALT;
  case Z80::E:
    return Z80::E_ALT;
  case Z80::H:
    return Z80::H_ALT;
  case Z80::L:
    return Z80::L_ALT;
  default:
    return MCRegister();
  }
}

bool Z80RegisterInfo::addExchangeUse(MachineInstr &MI, MCRegister R) const {
  assert(MI.getOpcode() == Z80::EXX16);
  // The implicit pair operands can be undef when only one byte is live.
  for (const auto &MO : MI.all_uses())
    if (MO.readsReg() && regsOverlap(MO.getReg(), R))
      return false;
  MachineInstrBuilder(*MI.getMF(), &MI).addReg(R, RegState::Implicit);
  return true;
}

Z80RegisterInfo::Z80RegisterInfo(const Triple &TT, const Z80Subtarget &ST)
    : Z80GenRegisterInfo(Z80::PC, 0, 0, Z80::PC), ST(ST) {
  // Cache some information.
  Is24Bit = !TT.isArch16Bit() && TT.getEnvironment() != Triple::CODE16;
  StackPtr = Is24Bit ? Z80::SPL : Z80::SPS;
}

float Z80RegisterInfo::getSpillWeightScaleFactor(
    const TargetRegisterClass *RC, const MachineFunction &MF) const {
  if (ST.hasEZ80Ops())
    return 1.0F;
  // Indexed byte accesses cost 19 T-states. A primary pair needs two such
  // accesses. An index pair also needs a saved HL scratch, EX (SP),HL and an
  // index PUSH/POP, costing 82 T-states in either direction. The index-pair
  // sequence occupies ten bytes, compared with three for a byte spill.
  if (Z80::I16RegClass.hasSubClassEq(RC))
    return MF.getFunction().hasOptSize() ? 10.0F / 3.0F : 82.0F / 19.0F;
  return getRegSizeInBits(*RC) / 8.0F;
}

ArrayRef<MCPhysReg> Z80RegisterInfo::getIntraCallClobberedRegs(
    const MachineFunction *MF) const {
  // Bank regions may introduce accumulator scratch and AF' saves after IPRA
  // collects register usage. Other pair transfers preserve their scratch
  // registers and describe lasting definitions through explicit operands.
  // Stack streaming may also overwrite L while installing its cursor. Its IY
  // save register is already defined by the indexed load it replaces.
  static const MCPhysReg AllClobbers[] = {Z80::AF, Z80::AF_ALT, Z80::L};
  static const MCPhysReg PrimaryClobbers[] = {Z80::AF, Z80::L};
  if (!MF)
    return AllClobbers;
  const auto &ST = MF->getSubtarget<Z80Subtarget>();
  bool Stream = ST.is16Bit() && !ST.hasEZ80Ops() &&
                (ST.expectNoInterrupts() ||
                 MF->getFunction().hasFnAttribute("z80-expnoints"));
  bool AlternateAF = MF->getRegInfo().isPhysRegUsed(Z80::AF_ALT, true);
  if (ST.useAlternateRegs() && !AlternateAF)
    for (const auto &MBB : *MF) {
      for (const auto &MI : MBB)
        if (MI.getOpcode() == Z80::ALT_LOAD16 ||
            MI.getOpcode() == Z80::ALT_LOAD24) {
          AlternateAF = true;
          break;
        }
      if (AlternateAF)
        break;
    }
  // Only word-load regions can introduce an AF' save. Word stores and direct
  // bank operations preserve AF' without needing a scratch accumulator.
  if (AlternateAF)
    return ArrayRef<MCPhysReg>(AllClobbers).take_front(Stream ? 3 : 2);
  return ArrayRef<MCPhysReg>(PrimaryClobbers).take_front(Stream ? 2 : 1);
}

const TargetRegisterClass *
Z80RegisterInfo::getLargestLegalSuperClass(const TargetRegisterClass *RC,
                                           const MachineFunction &) const {
  auto IsLegalSizeClass = [](const TargetRegisterClass *Cls) {
    switch (Cls->getID()) {
    case Z80::R8RegClassID:
    case Z80::R16RegClassID:
    case Z80::R24RegClassID:
      return true;
    default:
      return false;
    }
  };

  if (RC == &Z80::B16RegClass)
    return RC;

  if (IsLegalSizeClass(RC))
    return RC;

  for (unsigned SuperID : RC->superclasses()) {
    const TargetRegisterClass *Super = getRegClass(SuperID);
    if (IsLegalSizeClass(Super))
      return Super;
  }

  return RC;
}

unsigned Z80RegisterInfo::getRegPressureLimit(const TargetRegisterClass *RC,
                                              MachineFunction &MF) const {
  return getAllocatableSet(MF, RC).count();
}

static constexpr struct {
  const MCPhysReg *Saved;
  const uint32_t *Mask;
} BankPreservation[] = {{CSR_Z80_C_SaveList, CSR_Z80_C_RegMask},
                        {CSR_Z80_Address_SaveList, CSR_Z80_Address_RegMask},
                        {CSR_Z80_Region_SaveList, CSR_Z80_Region_RegMask},
                        {CSR_Z80_Addresses_SaveList, CSR_Z80_Addresses_RegMask},
                        {CSR_Z80_BCAlt_SaveList, CSR_Z80_BCAlt_RegMask},
                        {CSR_Z80_HLBCAlt_SaveList, CSR_Z80_HLBCAlt_RegMask},
                        {CSR_Z80_DEBCAlt_SaveList, CSR_Z80_DEBCAlt_RegMask},
                        {CSR_Z80_PairsAlt_SaveList, CSR_Z80_PairsAlt_RegMask}};

static unsigned savedBankPairs(const Function &F) {
  auto Bit = [](MCPhysReg R) {
    return R == Z80::HL_ALT ? 1u : R == Z80::DE_ALT ? 2u : 4u;
  };
  if (F.hasFnAttribute("z80-save-region-bank")) {
    StringRef Name =
        F.getFnAttribute("z80-save-region-bank").getValueAsString();
    MCPhysReg R = Name.empty() ? MCPhysReg(Z80::DE_ALT) : getZ80BankPair(Name);
    if (!R)
      report_fatal_error("invalid Z80 regional save register");
    return Bit(R);
  }
  unsigned Mask = 0;
  if (F.hasFnAttribute("z80-address-arguments"))
    for (MCPhysReg R : getZ80BankLayout(F))
      Mask |= Bit(R);
  return Mask;
}

const uint32_t *
Z80RegisterInfo::getCalleePreservedMask(const MachineFunction &MF,
                                        CallingConv::ID CC,
                                        const Function *Callee) const {
  if (!Is24Bit && Callee && Callee->getCallingConv() == CC)
    if (unsigned Saved = savedBankPairs(*Callee))
      return BankPreservation[Saved].Mask;
  return getCallPreservedMask(MF, CC);
}

const MCPhysReg *
Z80RegisterInfo::getCalleeSavedRegs(const MachineFunction *MF) const {
  if (MF->getFunction().hasFnAttribute("interrupt")) {
    if (MF->getSubtarget<Z80Subtarget>().useAlternateRegs())
      return Is24Bit ? CSR_EZ80_Interrupt_SaveList : CSR_Z80_Interrupt_SaveList;
    return Is24Bit ? CSR_EZ80_AllRegsAndFlags_SaveList
                   : CSR_Z80_AllRegsAndFlags_SaveList;
  }
  if (!Is24Bit)
    if (unsigned Saved = savedBankPairs(MF->getFunction()))
      return BankPreservation[Saved].Saved;
  switch (MF->getFunction().getCallingConv()) {
  default:
    llvm_unreachable("Unsupported calling convention");
  case CallingConv::C:
  case CallingConv::Fast:
  case CallingConv::Z80_BankState:
    return Is24Bit ? CSR_EZ80_C_SaveList : CSR_Z80_C_SaveList;
  case CallingConv::Z80_LibCall:
  case CallingConv::Z80_LibCall_AB:
  case CallingConv::Z80_LibCall_AC:
  case CallingConv::Z80_LibCall_BC:
  case CallingConv::Z80_LibCall_L:
  case CallingConv::Z80_LibCall_F:
  case CallingConv::Z80_LibCall_BC_A_ret_BC:
  case CallingConv::Z80_LibCall_HL_A_ret_HL:
    return Is24Bit ? CSR_EZ80_AllRegs_SaveList : CSR_Z80_AllRegs_SaveList;
  case CallingConv::Z80_LibCall_16:
    return Is24Bit ? CSR_EZ80_AllRegs16_SaveList : CSR_Z80_AllRegs_SaveList;
  case CallingConv::PreserveAll:
    return Is24Bit ? CSR_EZ80_AllRegsAndFlags_SaveList
                   : CSR_Z80_AllRegsAndFlags_SaveList;
  case CallingConv::Z80_TIFlags:
    return Is24Bit ? CSR_EZ80_TIFlags_SaveList : CSR_Z80_TIFlags_SaveList;
  }
}

const uint32_t *
Z80RegisterInfo::getCallPreservedMask(const MachineFunction &MF,
                                      CallingConv::ID CC) const {
  switch (CC) {
  default: llvm_unreachable("Unsupported calling convention");
  case CallingConv::C:
  case CallingConv::Fast:
  case CallingConv::Z80_BankState:
    return Is24Bit ? CSR_EZ80_C_RegMask : CSR_Z80_C_RegMask;
  case CallingConv::PreserveAll:
  case CallingConv::Z80_LibCall:
  case CallingConv::Z80_LibCall_AB:
  case CallingConv::Z80_LibCall_AC:
  case CallingConv::Z80_LibCall_BC:
  case CallingConv::Z80_LibCall_L:
  case CallingConv::Z80_LibCall_F:
  case CallingConv::Z80_LibCall_BC_A_ret_BC:
  case CallingConv::Z80_LibCall_HL_A_ret_HL:
    return Is24Bit ? CSR_EZ80_AllRegs_RegMask : CSR_Z80_AllRegs_RegMask;
  case CallingConv::Z80_LibCall_16:
    return Is24Bit ? CSR_EZ80_AllRegs16_RegMask : CSR_Z80_AllRegs_RegMask;
  case CallingConv::Z80_TIFlags:
    return Is24Bit ? CSR_EZ80_TIFlags_RegMask : CSR_Z80_TIFlags_RegMask;
  }
}
const uint32_t *Z80RegisterInfo::getNoPreservedMask() const {
  return CSR_NoRegs_RegMask;
}

BitVector Z80RegisterInfo::getReservedRegs(const MachineFunction &MF) const {
  BitVector Reserved(getNumRegs());
  if (MF.getFunction().hasFnAttribute("z80-preserve-state-bank"))
    for (MCRegister Pair : getZ80BankLayout(MF.getFunction())) {
      MCRegister R =
          getMatchingSuperReg(Pair, Z80::sub_short, &Z80::ALT24RegClass);
      for (MCRegAliasIterator A(R, this, true); A.isValid(); ++A)
        Reserved.set(*A);
    }

  // Only bank-aware whole-pair instructions admit alternate operands.
  // All banks remain reserved unless the compilation explicitly permits them.
  bool BankPairs =
      MF.getSubtarget<Z80Subtarget>().useAlternateRegs() && !Is24Bit;
  for (MCRegister R : {Z80::AF_ALT, Z80::UBC_ALT, Z80::UDE_ALT, Z80::UHL_ALT})
    if (!BankPairs || R == Z80::AF_ALT)
      for (MCRegAliasIterator A(R, this, true); A.isValid(); ++A)
        Reserved.set(*A);
  const Z80FrameLowering *TFI = getFrameLowering(MF);
  // Set the stack-pointer registers as reserved.
  Reserved.set(Z80::SPS);
  Reserved.set(Z80::SPL);

  // Set the program-counter register as reserved.
  Reserved.set(getProgramCounter());

  // Set the frame-pointer register and its aliases as reserved if needed.
  Register FrameReg = getFrameRegister(MF);
  if (TFI->hasFP(MF) ||
      MF.getFunction().hasFnAttribute("static_stack_needs_ix"))
    for (MCRegAliasIterator I(Is24Bit ? Z80::UIX : Z80::IX, this,
                              /*IncludeSelf=*/true);
         I.isValid(); ++I)
      Reserved.set(*I);

  for (MCRegAliasIterator I(FrameReg, this, /*IncludeSelf=*/true); I.isValid();
       ++I)
    Reserved.set(*I);

  return Reserved;
}

bool Z80RegisterInfo::saveScavengerRegister(MachineBasicBlock &MBB,
                                            MachineBasicBlock::iterator MI,
                                            MachineBasicBlock::iterator &UseMI,
                                            const TargetRegisterClass *RC,
                                            Register Reg) const {
  const Z80Subtarget &STI = MBB.getParent()->getSubtarget<Z80Subtarget>();
  const TargetInstrInfo &TII = *STI.getInstrInfo();
  DebugLoc DL;

  const TargetRegisterClass *UseRC = RC;
  if (!UseRC) {
    if (!Reg.isPhysical())
      return false;
    UseRC = getMinimalPhysRegClass(Reg);
  }
  if (!UseRC)
    return false;

  unsigned RegSize = getRegSizeInBits(*UseRC);
  if ((RegSize == 16 && Is24Bit) || (RegSize == 24 && !Is24Bit) ||
      (RegSize != 16 && RegSize != 24))
    return false;

  if (Reg == Z80::AF)
    BuildMI(MBB, MI, DL, TII.get(RegSize == 24 ? Z80::PUSH24AF : Z80::PUSH16AF));
  else
    BuildMI(MBB, MI, DL, TII.get(RegSize == 24 ? Z80::PUSH24r : Z80::PUSH16r))
        .addReg(Reg);
  int StackDepth = 0;
  for (MachineBasicBlock::iterator II = MI; II != UseMI; ++II) {
    if (II->isDebugValue())
      continue;
    // Several scavenged pairs may surround one frame-index expansion. Their
    // saves nest, so this restore must precede a pop of an enclosing save.
    // Balanced transfers inside the interval keep their original order.
    StackDepth -= TII.getSPAdjust(*II);
    if (II->modifiesRegister(Reg, this) || StackDepth < 0) {
      UseMI = II;
      break;
    }
  }
  if (Reg == Z80::AF)
    BuildMI(MBB, UseMI, DL, TII.get(RegSize == 24 ? Z80::POP24AF : Z80::POP16AF));
  else
    BuildMI(MBB, UseMI, DL, TII.get(RegSize == 24 ? Z80::POP24r : Z80::POP16r),
            Reg);
  return true;
}

bool Z80RegisterInfo::eliminateFrameIndex(MachineBasicBlock::iterator II,
                                          int SPAdj, unsigned FIOperandNum,
                                          RegScavenger *RS) const {
  MachineInstr &MI = *II;
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  const Z80Subtarget &STI = MF.getSubtarget<Z80Subtarget>();
  const Z80InstrInfo &TII = *STI.getInstrInfo();
  const Z80FrameLowering *TFI = getFrameLowering(MF);
  int FrameIndex = MI.getOperand(FIOperandNum).getIndex();
  Register BaseReg = getFrameRegister(MF);
  auto Offset = MF.getFrameInfo().getObjectOffset(FrameIndex) -
                TFI->getOffsetOfLocalArea();
  if (FrameIndex < 0)
    // For fixed indices, skip over callee save slots.
    Offset += MF.getInfo<Z80MachineFunctionInfo>()->getCalleeSavedFrameSize();
  TII.rewriteFrameIndex(MI, FIOperandNum, BaseReg, Offset, RS, SPAdj);
  return false;
}

Register Z80RegisterInfo::getFrameRegister(const MachineFunction &MF) const {
  return getFrameLowering(MF)->hasFP(MF)
             ? MF.getInfo<Z80MachineFunctionInfo>()->getUsesAltFP()
                   ? Is24Bit ? Z80::UIY : Z80::IY
                   : Is24Bit ? Z80::UIX : Z80::IX
             : Is24Bit ? Z80::SPL : Z80::SPS;
}

bool Z80RegisterInfo::
shouldCoalesce(MachineInstr *MI,
               const TargetRegisterClass *SrcRC, unsigned SrcSubReg,
               const TargetRegisterClass *DstRC, unsigned DstSubReg,
               const TargetRegisterClass *NewRC, LiveIntervals &LIS) const {
  LLVM_DEBUG(
      dbgs() << getRegClassName(SrcRC) << '[' << SrcRC->getNumRegs()
             << "]:" << (SrcSubReg ? getSubRegIndexName(SrcSubReg) : "")
             << " -> " << getRegClassName(DstRC) << '[' << DstRC->getNumRegs()
             << "]:" << (DstSubReg ? getSubRegIndexName(DstSubReg) : "") << ' '
             << getRegClassName(NewRC) << '[' << NewRC->getNumRegs() << "]\n");
  // Don't coalesce if SrcRC and DstRC have a small intersection.
  return std::min(SrcRC->getNumRegs(), DstRC->getNumRegs()) <=
         NewRC->getNumRegs();
}

bool Z80RegisterInfo::requiresVirtualBaseRegisters(
    const MachineFunction &MF) const {
  return true;
}
int64_t Z80RegisterInfo::getFrameIndexInstrOffset(const MachineInstr *MI,
                                                  int FIOperandNum) const {
  return MI->getOperand(FIOperandNum + 1).getImm();
}
bool Z80RegisterInfo::needsFrameBaseReg(MachineInstr *MI,
                                        int64_t Offset) const {
  return !isFrameOffsetLegal(MI, getFrameRegister(*MI->getMF()), Offset);
}
Register Z80RegisterInfo::materializeFrameBaseRegister(MachineBasicBlock *MBB,
                                                       int FrameIdx,
                                                       int64_t Offset) const {
  MachineFunction &MF = *MBB->getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const Z80Subtarget &STI = MF.getSubtarget<Z80Subtarget>();
  const Z80InstrInfo &TII = *STI.getInstrInfo();
  MachineBasicBlock::iterator II = MBB->begin();
  DebugLoc DL = MBB->findDebugLoc(II);
  const MCInstrDesc &MCID = TII.get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro);
  Register BaseReg = MRI.createVirtualRegister(TII.getRegClass(MCID, 0));
  BuildMI(*MBB, II, DL, MCID, BaseReg).addFrameIndex(FrameIdx).addImm(Offset);
  return BaseReg;
}

static bool isSplitLoadStoreOpc(unsigned Opc) {
  switch (Opc) {
  default:
    return false;
  case Z80::LD88rp:
  case Z80::LD88ro:
  case Z80::LD88pr:
  case Z80::LD88or:
    return true;
  }
}
static unsigned getFIOperandNum(const MachineInstr &MI) {
  for (const auto &MO : MI.explicit_uses())
    if (MO.isFI())
      return MI.getOperandNo(&MO);
  llvm_unreachable("Instr doesn't have a FrameIndex operand!");
}

void Z80RegisterInfo::resolveFrameIndex(MachineInstr &MI, Register BaseReg,
                                        int64_t Offset) const {
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const Z80Subtarget &STI = MF.getSubtarget<Z80Subtarget>();
  const Z80InstrInfo &TII = *STI.getInstrInfo();

  MRI.constrainRegClass(BaseReg,
                        Is24Bit ? &Z80::I24RegClass : &Z80::I16RegClass);
  TII.rewriteFrameIndex(MI, getFIOperandNum(MI), BaseReg, Offset);
}
bool Z80RegisterInfo::isFrameOffsetLegal(const MachineInstr *MI,
                                         Register BaseReg,
                                         int64_t Offset) const {
  Offset += getFrameIndexInstrOffset(MI, getFIOperandNum(*MI));
  return isInt<8>(Offset) &&
         (!isSplitLoadStoreOpc(MI->getOpcode()) || isInt<8>(Offset + 1));
}
