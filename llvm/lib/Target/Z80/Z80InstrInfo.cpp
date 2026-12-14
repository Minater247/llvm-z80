//===-- Z80InstrInfo.cpp - Z80 Instruction Information --------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the Z80 implementation of the TargetInstrInfo class.
//
//===----------------------------------------------------------------------===//

#include "Z80InstrInfo.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/SCCIterator.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineInstrBundle.h"
#include "llvm/CodeGen/MachineOutliner.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/MC/MCDwarf.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/Support/Debug.h"
#include <iterator>
using namespace llvm;

// The instruction following EI executes before interrupts are accepted.
bool Z80::followsEI(const MachineInstr &MI) {
  auto *Prev = MI.getPrevNode();
  while (Prev && Prev->isMetaInstruction())
    Prev = Prev->getPrevNode();
  return Prev && Prev->getOpcode() == Z80::EI;
}

#define DEBUG_TYPE "z80-instr-info"

#define GET_INSTRINFO_CTOR_DTOR
#include "Z80GenInstrInfo.inc"

// Pin the vtable to this file.
void Z80InstrInfo::anchor() {}

Z80InstrInfo::Z80InstrInfo(Z80Subtarget &STI)
    : Z80GenInstrInfo(STI, RI, (STI.is24Bit() ? Z80::ADJCALLSTACKDOWN24
                                     : Z80::ADJCALLSTACKDOWN16),
                      (STI.is24Bit() ? Z80::ADJCALLSTACKUP24
                                     : Z80::ADJCALLSTACKUP16)),
      Subtarget(STI), RI(STI.getTargetTriple(), STI) {
}

unsigned Z80InstrInfo::getTailMergeSize(const MachineFunction &MF) const {
  if (!Subtarget.is16Bit() || Subtarget.hasEZ80Ops() || !MF.getJumpTableInfo())
    return TargetInstrInfo::getTailMergeSize(MF);

  // Sharing short tails in a dispatch loop can add a jump on every trip.
  // A JP costs three bytes and ten cycles. Require four single-byte
  // instructions to cover it, plus the branch counted by BranchFolding.
  for (auto I = scc_begin(&MF); !I.isAtEnd(); ++I)
    if (I.hasCycle() && llvm::any_of(*I, [](const MachineBasicBlock *BB) {
          return !BB->empty() && BB->back().isIndirectBranch();
        }))
      return 5;
  return TargetInstrInfo::getTailMergeSize(MF);
}

int Z80InstrInfo::getSPAdjust(const MachineInstr &MI) const {
  switch (MI.getOpcode()) {
  case Z80::INC16s:
    return Subtarget.is24Bit() ? 0 : 1;
  case Z80::INC24s:
    return Subtarget.is24Bit() ? 1 : 0;
  case Z80::DEC16s:
    return Subtarget.is24Bit() ? 0 : -1;
  case Z80::DEC24s:
    return Subtarget.is24Bit() ? -1 : 0;
  case Z80::POP16r:
  case Z80::POP16AF:
  case Z80::BANK_POP16:
  case Z80::BANK_POP16AF:
    return 2;
  case Z80::POP24r:
  case Z80::POP24AF:
  case Z80::BANK_POP24:
  case Z80::BANK_POP24AF:
    return 3;
  case Z80::PUSH16r:
  case Z80::PUSH16AF:
  case Z80::BANK_PUSH16:
  case Z80::BANK_PUSH16AF:
  case Z80::PEA16o:
    return -2;
  case Z80::PUSH24r:
  case Z80::PUSH24AF:
  case Z80::BANK_PUSH24:
  case Z80::BANK_PUSH24AF:
  case Z80::PEA24o:
    return -3;
  }
  return TargetInstrInfo::getSPAdjust(MI);
}

MachineInstr &Z80InstrInfo::applySPAdjust(MachineInstr &MI) const {
  MachineBasicBlock &MBB = *MI.getParent();
  auto MBBI = std::next(MachineBasicBlock::iterator(MI));
  MachineFunction &MF = *MBB.getParent();
  int Adjust = getSPAdjust(MI);
  // Frame instructions are already handled in BuildStackAdjustment.
  if ((MBBI == MBB.end() || !MBBI->isCFIInstruction()) && !isFrameInstr(MI) &&
      Adjust && MF.needsFrameMoves() &&
      !Subtarget.getFrameLowering()->hasFP(MF))
    BuildMI(MBB, std::next(MachineBasicBlock::iterator(MI)),
            MBB.findDebugLoc(MI), get(TargetOpcode::CFI_INSTRUCTION))
        .addCFIIndex(MF.addFrameInst(
            MCCFIInstruction::createAdjustCfaOffset(nullptr, -Adjust)));
  return MI;
}

static bool isIndex(const MachineOperand &MO, const MCRegisterInfo &RI) {
  if (MO.isFI())
    return true;
  if (MO.isReg())
    if (Z80::I8RegClass.contains(MO.getReg()) ||
        Z80::I16RegClass.contains(MO.getReg()) ||
        Z80::I24RegClass.contains(MO.getReg()))
      return true;
  return false;
}

static void markUseUndef(MachineInstr &MI, Register Reg,
                         const TargetRegisterInfo &TRI) {
  if (MachineOperand *MO = MI.findRegisterUseOperand(Reg, &TRI))
    MO->setIsUndef();
}

/// Return whether a physical lane is undefined before an instruction. Use its
/// nearest definition or kill, or block live-ins when the scan reaches block
/// entry.
static bool isUndefLane(MachineBasicBlock &MBB, MachineBasicBlock::iterator I,
                        MCRegister R, const TargetRegisterInfo &TRI) {
  while (I != MBB.begin()) {
    auto Info = AnalyzePhysRegInBundle(*--I, R, &TRI);
    if (Info.DeadDef || Info.Clobbered || (Info.Killed && !Info.Defined))
      return true;
    // A pair use can include an undefined byte. Only a definition establishes
    // a value, so intervening reads cannot revive a killed lane.
    if (Info.Defined)
      return false;
  }
  LiveRegUnits Live(TRI);
  Live.addLiveIns(MBB);
  return Live.available(R);
}

static void markUseKill(MachineInstr &MI, Register Reg,
                        const TargetRegisterInfo &TRI) {
  if (MachineOperand *MO = MI.findRegisterUseOperand(Reg, &TRI))
    MO->setIsKill();
}

static void markDefDead(MachineInstr &MI, Register Reg,
                        const TargetRegisterInfo &TRI) {
  if (MachineOperand *MO = MI.findRegisterDefOperand(Reg, &TRI))
    MO->setIsDead();
}

static void splitWordMemRefs(MachineInstr &Low, MachineInstr &High) {
  MachineFunction &MF = *High.getMF();
  SmallVector<MachineMemOperand *, 2> LowRefs, HighRefs;
  for (auto *MMO : High.memoperands()) {
    LowRefs.push_back(MF.getMachineMemOperand(MMO, 0, 1));
    HighRefs.push_back(MF.getMachineMemOperand(MMO, 1, 1));
  }
  Low.setMemRefs(MF, LowRefs);
  High.setMemRefs(MF, HighRefs);
}

unsigned llvm::Z80::bankAddCost(MCRegister Dst, MCRegister Src, bool Bytes) {
  bool DstAlt = ALT16RegClass.contains(Dst),
       SrcAlt = ALT16RegClass.contains(Src);
  if (DstAlt && !SrcAlt)
    return Bytes ? 11 : 90;
  if (DstAlt)
    Dst = Dst == HL_ALT ? HL : Dst == DE_ALT ? DE : BC;
  unsigned Extra = Dst == DE                   ? (Bytes ? 2 : 8)
                   : Dst == BC                 ? (Bytes ? 6 : 37)
                   : I16RegClass.contains(Dst) ? (Bytes ? 1 : 4)
                                               : 0;
  if (DstAlt && SrcAlt)
    Extra += Bytes ? 2 : 8;
  else if (SrcAlt)
    Extra += Bytes ? 6 : 50;
  return (Bytes ? 1 : 11) + Extra;
}

std::pair<bool, bool> llvm::Z80::bankStackExchanges(const MachineInstr &MI) {
  // Interrupt state promotion can remove individual saves and restores.
  // Determine the remaining runs at emission time, when branch relaxation
  // and the assembly printer see the same frame instructions.
  if (!MI.getParent() || MI.getMF()->needsFrameMoves())
    return {true, true};
  auto Flag = MI.getOpcode() == BANK_PUSH16 || MI.getOpcode() == BANK_PUSH24
                  ? MachineInstr::FrameSetup
                  : MachineInstr::FrameDestroy;
  auto CanShare = [&](const MachineInstr *I) {
    return I && I->getOpcode() == MI.getOpcode() && I->getFlag(Flag) &&
           !I->isBundled() && !I->getPreInstrSymbol() && !I->getPostInstrSymbol();
  };
  if (!CanShare(&MI))
    return {true, true};
  return {!CanShare(MI.getPrevNode()), !CanShare(MI.getNextNode())};
}

MCRegister Z80InstrInfo::getAFTransferScratch(const MachineInstr &MI) {
  for (const auto &MO : MI.implicit_operands())
    if (MO.isReg() && MO.isDef() && MO.isDead() && MO.getReg() != Z80::A &&
        Z80::G8RegClass.contains(MO.getReg()))
      return MO.getReg().asMCReg();
  return MCRegister();
}

std::optional<unsigned>
Z80InstrInfo::getEmissionPseudoSize(const MachineInstr &MI) const {
  if (MI.isMetaInstruction())
    return 0;
  // These atomic pseudos are expanded by the assembly printer, after
  // scheduling and liveness-based optimizations. Branch relaxation needs their
  // exact encoded size, including an index prefix on the main-bank operand.
  switch (MI.getOpcode()) {
  case Z80::JP16_TABLE:
    return 12;
  case Z80::JP16_TABLE_LOW:
    return 11;
  case Z80::INCH16cc:
  case Z80::DECH16cc:
  case Z80::INC16cc:
  case Z80::DEC16cc:
    return 3 + unsigned(MI.getOperand(2).getImm() >= Z80::COND_PO) +
           unsigned(Z80::I16RegClass.contains(MI.getOperand(0).getReg()));
  case Z80::ALT_SPILL8o:
  case Z80::ALT_RELOAD8o:
    return 5;
  case Z80::ALT_SPILL8p:
  case Z80::ALT_RELOAD8p:
    return isIndex(MI.getOperand(0), getRegisterInfo()) ? 5 : 3;
  case Z80::LD8A_POST16:
  case Z80::BANK_LD8A_POST16: {
    Register R = MI.getOperand(1).getReg();
    return Z80::ALT16RegClass.contains(R) ? 4
           : Z80::I16RegClass.contains(R) ? 5 : 2;
  }
  case Z80::ALT_SWAP_SAVE8:
  case Z80::ALT_SWAP_LOAD8: {
    Register R = MI.getOperand(MI.getOpcode() == Z80::ALT_SWAP_LOAD8 ? 0 : 1)
                     .getReg();
    return 1 + unsigned(R != Z80::A) + unsigned(Z80::I8RegClass.contains(R));
  }
  case Z80::SADDSAT8ar:
    return 7 + unsigned(Subtarget.is24Bit()) +
           unsigned(Z80::I8RegClass.contains(MI.getOperand(0).getReg()));
  case Z80::SADDSAT8ai:
    return 8 + unsigned(Subtarget.is24Bit());
  case Z80::SADDSAT8ap:
    return 7 + unsigned(Subtarget.is24Bit()) +
           2 * unsigned(isIndex(MI.getOperand(0), getRegisterInfo()));
  case Z80::BANK_ADD16:
    return Z80::bankAddCost(MI.getOperand(0).getReg(),
                            MI.getOperand(2).getReg(), true);
  case Z80::BANK_LD16ri:
    return 5;
  case Z80::BANK_KNOWN16:
    return MI.getOperand(0).getReg() == MI.getOperand(1).getReg() ? 0 : 6;
  case Z80::BANK_LD16rm:
  case Z80::BANK_LD16mr:
    return MI.getOperand(MI.getOpcode() == Z80::BANK_LD16rm ? 0 : 1).getReg() ==
                   Z80::HL_ALT
               ? 5
               : 6;
  case Z80::BANK_SETH16:
  case Z80::BANK_LD8pg:
  case Z80::BANK_BIT8pb:
  case Z80::BANK_LD8pi:
    return 4;
  case Z80::BANK_PUSH16:
  case Z80::BANK_POP16:
  case Z80::BANK_PUSH24:
  case Z80::BANK_POP24: {
    auto [Enter, Exit] = Z80::bankStackExchanges(MI);
    return 1 + Enter + Exit;
  }
  case Z80::BANK_PUSH16AF:
  case Z80::BANK_POP16AF:
  case Z80::BANK_PUSH24AF:
  case Z80::BANK_POP24AF:
  case Z80::BANK_INC16:
  case Z80::BANK_DEC16:
  case Z80::BANK_INCL16:
  case Z80::BANK_DECL16:
  case Z80::BANK_LD8ap:
  case Z80::BANK_LD8pa:
    return 3;
  case Z80::ALT_COPY16:
    return 4;
  case Z80::ALT_SAVE16:
  case Z80::ALT_SAVE24:
  case Z80::ALT_LOAD16:
  case Z80::ALT_LOAD24: {
    bool Load =
        MI.getOpcode() == Z80::ALT_LOAD16 || MI.getOpcode() == Z80::ALT_LOAD24;
    MCRegister R = MI.getOperand(Load ? 0 : 1).getReg();
    return 4 + unsigned(Z80::I16RegClass.contains(R) ||
                        Z80::I24RegClass.contains(R));
  }
  case Z80::ALT_SAVE8:
  case Z80::ALT_LOAD8: {
    bool Load = MI.getOpcode() == Z80::ALT_LOAD8;
    MCRegister R = MI.getOperand(Load ? 0 : 1).getReg();
    if (MI.getOperand(Load ? 1 : 0).getReg() != Z80::A_ALT)
      return R == Z80::A ? 3 : 6 + unsigned(Z80::I8RegClass.contains(R));
    return R == Z80::A
               ? (getAFTransferScratch(MI) ||
                          (!Load && MI.modifiesRegister(Z80::F_ALT, &getRegisterInfo()))
                      ? 4
                      : 6)
               : 3 + unsigned(Z80::I8RegClass.contains(R));
  }
  default:
    return std::nullopt;
  }
}

// A pointer update can share the bank exchange of a neighbouring access.
// Sinking it past a branch would require a separate pair of exchanges.
bool Z80InstrInfo::shouldSink(const MachineInstr &MI) const {
  unsigned Opc = MI.getOpcode();
  if ((Opc != Z80::INCL16 && Opc != Z80::DECL16 && Opc != Z80::INC16r &&
       Opc != Z80::DEC16r) ||
      !Subtarget.useAlternateRegs() || !Subtarget.is16Bit() ||
      Subtarget.hasEZ80Ops())
    return true;
  Register R = MI.getOperand(1).getReg();
  const auto &MRI = MI.getMF()->getRegInfo();
  auto Origin = R;
  for (unsigned Budget = 16; Origin.isVirtual() && Budget; --Budget) {
    const auto *Def = MRI.getUniqueVRegDef(Origin);
    if (!Def ||
        (!Def->isFullCopy() && Def->getOpcode() != Z80::INCL16 &&
         Def->getOpcode() != Z80::DECL16 && Def->getOpcode() != Z80::INC16r &&
         Def->getOpcode() != Z80::DEC16r))
      return true;
    Origin = Def->getOperand(1).getReg();
  }
  if (!Z80::ALT16RegClass.contains(Origin))
    return true;
  auto I = MI.getIterator();
  while (I != MI.getParent()->instr_begin()) {
    const auto &Prev = *--I;
    if (Prev.isDebugInstr())
      continue;
    if (Prev.getOpcode() == Z80::LD8ap)
      return Prev.getOperand(1).getReg() != R;
    if (Prev.getOpcode() != Z80::LD8pa && Prev.getOpcode() != Z80::LD8pi)
      break;
    if (Prev.getOperand(0).getReg() == R)
      return false;
  }
  return true;
}

unsigned Z80InstrInfo::getInstSizeInBytes(const MachineInstr &MI) const {
  if (auto Size = getEmissionPseudoSize(MI))
    return *Size;
  unsigned Size = 0;
  const MCInstrDesc &Desc = MI.getDesc();
  auto TSFlags = Desc.TSFlags;
  ArrayRef<MCOperandInfo> OpInfos = Desc.operands();

  // compute the prefix and offset
  bool IdxPre = false;
  bool CBPre = TSFlags & Z80II::CBPre;
  bool EDPre = TSFlags & Z80II::EDPre;
  bool HasOff = TSFlags & Z80II::HasOff;
  assert(!(CBPre && EDPre));
  for (unsigned OpIdx = 0; OpIdx != 2; ++OpIdx) {
    if (!(TSFlags & Z80II::Idx0Pre << OpIdx) ||
      !isIndex(MI.getOperand(OpIdx), getRegisterInfo()))
      continue;
    IdxPre = true;
    // index prefix cannot be combined with ED prefix
    EDPre = false;
    // (ix) gains an offset
    if (OpIdx < Desc.getNumOperands() &&
      OpInfos[OpIdx].OperandType == MCOI::OPERAND_MEMORY)
      HasOff = true;
  }

  // suffix byte
  switch (TSFlags & Z80II::ModeMask) {
  case Z80II::AnyMode:
  case Z80II::CurMode:
    break;
  case Z80II::Z80Mode:
    Size += !Subtarget.is16Bit();
    break;
  case Z80II::EZ80Mode:
    Size += !Subtarget.is24Bit();
    break;
  }

  // prefix byte(s)
  Size += IdxPre + CBPre + EDPre;

  // opcode byte
  Size += 1;

  // immediate byte(s)
  if (TSFlags & Z80II::HasImm)
    switch (TSFlags & Z80II::ModeMask) {
    case Z80II::AnyMode:
      Size += 1;
      break;
    case Z80II::CurMode:
      Size += 2 + Subtarget.is24Bit();;
      break;
    case Z80II::Z80Mode:
      Size += 2;
      break;
    case Z80II::EZ80Mode:
      Size += 3;
      break;
    }

  // offset byte
  Size += HasOff;

  return Size;
}

Z80::CondCode Z80::GetBranchConditionForPredicate(CmpInst::Predicate Pred,
                                                  bool &IsSigned,
                                                  bool &IsSwapped,
                                                  bool &IsConst) {
  IsSigned = CmpInst::isSigned(Pred);
  IsSwapped = IsConst = false;
  switch (Pred) {
  case CmpInst::FCMP_FALSE:
  case CmpInst::FCMP_UNO:
    IsConst = true;
    return Z80::COND_C;
  case CmpInst::FCMP_TRUE:
  case CmpInst::FCMP_ORD:
    IsConst = true;
    return Z80::COND_NC;
  case CmpInst::FCMP_OEQ:
  case CmpInst::FCMP_UEQ:
  case CmpInst::ICMP_EQ:
    return Z80::COND_Z;
  case CmpInst::FCMP_ONE:
  case CmpInst::FCMP_UNE:
  case CmpInst::ICMP_NE:
    return Z80::COND_NZ;
  case CmpInst::ICMP_UGT:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::ICMP_ULT:
    return Z80::COND_C;
  case CmpInst::ICMP_ULE:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::ICMP_UGE:
    return Z80::COND_NC;
  case CmpInst::FCMP_OGT:
  case CmpInst::FCMP_UGT:
  case CmpInst::ICMP_SGT:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::FCMP_OLT:
  case CmpInst::FCMP_ULT:
  case CmpInst::ICMP_SLT:
    return Z80::COND_M;
  case CmpInst::FCMP_OLE:
  case CmpInst::FCMP_ULE:
  case CmpInst::ICMP_SLE:
    IsSwapped = true;
    LLVM_FALLTHROUGH;
  case CmpInst::FCMP_OGE:
  case CmpInst::FCMP_UGE:
  case CmpInst::ICMP_SGE:
    return Z80::COND_P;
  default:
    llvm_unreachable("Unknown predicate");
  }
}

/// Return the inverse of the specified condition,
/// e.g. turning COND_E to COND_NE.
Z80::CondCode Z80::GetOppositeBranchCondition(Z80::CondCode CC) {
  return CC == Z80::COND_INVALID ? CC : Z80::CondCode(CC ^ 1);
}

Z80::CondCode Z80::parseConstraintCode(StringRef Constraint) {
  return StringSwitch<Z80::CondCode>(Constraint)
      .Case("{@ccnz}", Z80::COND_NZ)
      .Case("{@ccz}", Z80::COND_Z)
      .Case("{@ccnc}", Z80::COND_NC)
      .Case("{@ccc}", Z80::COND_C)
      .Case("{@ccpo}", Z80::COND_PO)
      .Case("{@ccpe}", Z80::COND_PE)
      .Case("{@ccp}", Z80::COND_P)
      .Case("{@ccm}", Z80::COND_M)
      .Default(Z80::COND_INVALID);
}

bool Z80InstrInfo::analyzeBranch(MachineBasicBlock &MBB,
                                 MachineBasicBlock *&TBB,
                                 MachineBasicBlock *&FBB,
                                 SmallVectorImpl<MachineOperand> &Cond,
                                 bool AllowModify) const {
  // Start from the bottom of the block and work up, examining the
  // terminator instructions.
  MachineBasicBlock::iterator I = MBB.end(), UnCondBrIter = I;
  while (I != MBB.begin()) {
    --I;
    if (I->isDebugValue())
      continue;

    // Working from the bottom, when we see a non-terminator instruction, we're
    // done.
    if (!isUnpredicatedTerminator(*I))
      break;

    // A terminator that isn't a branch can't easily be handled by this
    // analysis.
    if (!I->isBranch())
      return true;

    // Cannot handle branches that don't branch to a block.
    if (!I->getOperand(0).isMBB())
      return true;

    // Handle unconditional branches.
    if (I->getNumExplicitOperands() == 1 && I->getOpcode() != Z80::DJNZ) {
      UnCondBrIter = I;

      if (!AllowModify) {
        TBB = I->getOperand(0).getMBB();
        continue;
      }

      // If the block has any instructions after a JMP, delete them.
      while (std::next(I) != MBB.end())
        std::next(I)->eraseFromParent();
      Cond.clear();
      FBB = nullptr;

      // Delete the JMP if it's equivalent to a fall-through.
      if (MBB.isLayoutSuccessor(I->getOperand(0).getMBB())) {
        TBB = nullptr;
        I->eraseFromParent();
        I = MBB.end();
        UnCondBrIter = I;
        continue;
      }

      // TBB is used to indicate the unconditional destination.
      TBB = I->getOperand(0).getMBB();
      continue;
    }

    // Handle conditional branches.
    assert(I->getNumExplicitOperands() ==
               (I->getOpcode() == Z80::DJNZ ? 1 : 2) &&
           "Invalid conditional branch");
    Z80::CondCode CC = I->getNumExplicitOperands() < 2
                           ? Z80::COND_INVALID
                           : Z80::CondCode(I->getOperand(1).getImm());

    // Working from the bottom, handle the first conditional branch.
    if (Cond.empty()) {
      MachineBasicBlock *TargetBB = I->getOperand(0).getMBB();
      if (CC != Z80::COND_INVALID && AllowModify && UnCondBrIter != MBB.end() &&
          MBB.isLayoutSuccessor(TargetBB)) {
        // Reverse the branch in place so the implicit flags operand
        // retains its liveness when the layout successor falls through.
        I->getOperand(0).setMBB(UnCondBrIter->getOperand(0).getMBB());
        I->getOperand(1).setImm(GetOppositeBranchCondition(CC));
        UnCondBrIter->getOperand(0).setMBB(TargetBB);

        // Restart the analysis.
        UnCondBrIter = MBB.end();
        I = MBB.end();
        continue;
      }

      FBB = TBB;
      TBB = I->getOperand(0).getMBB();
      Cond.push_back(MachineOperand::CreateImm(CC));
      // Rebuilding a branch on undefined flags must not introduce a live
      // use of F in a block with no reaching definition.
      if (auto *Flags = I->findRegisterUseOperand(Z80::F, nullptr))
        if (Flags->isUndef())
          Cond.push_back(*Flags);
      continue;
    }

    return true;
  }

  return false;
}

unsigned Z80InstrInfo::removeBranch(MachineBasicBlock &MBB,
                                    int *BytesRemoved) const {
  MachineBasicBlock::iterator I = MBB.end();
  int Bytes = 0;
  unsigned Count = 0;

  while (I != MBB.begin()) {
    --I;
    if (I->isDebugValue())
      continue;
    if (!I->isBranch())
      break;
    Bytes += getInstSizeInBytes(*I);
    I->eraseFromParent();
    I = MBB.end();
    ++Count;
  }

  if (BytesRemoved)
    *BytesRemoved = Bytes;
  return Count;
}

unsigned Z80InstrInfo::insertBranch(MachineBasicBlock &MBB,
                                    MachineBasicBlock *TBB,
                                    MachineBasicBlock *FBB,
                                    ArrayRef<MachineOperand> Cond,
                                    const DebugLoc &DL,
                                    int *BytesAdded) const {
  // Shouldn't be a fall through.
  assert(TBB && "InsertBranch must not be told to insert a fallthrough");
  assert(Cond.size() <= 2 && "Invalid Z80 branch condition!");
  int Bytes = 0;
  unsigned Count = 0;

  if (Cond.empty()) {
    // Unconditional branch?
    assert(!FBB && "Unconditional branch with multiple successors!");
    Bytes += getInstSizeInBytes(*BuildMI(&MBB, DL, get(Z80::JQ)).addMBB(TBB));
    ++Count;
  } else {
    // Conditional branch.
    auto Branch = BuildMI(&MBB, DL, get(Z80::JQCC)).addMBB(TBB).add(Cond[0]);
    if (Cond.size() == 2)
      Branch->findRegisterUseOperand(Z80::F, nullptr)
          ->setIsUndef(Cond[1].isUndef());
    Bytes += getInstSizeInBytes(*Branch);
    ++Count;

    // If FBB is null, it is implied to be a fall-through block.
    if (FBB) {
      // Two-way Conditional branch. Insert the second branch.
      Bytes += getInstSizeInBytes(*BuildMI(&MBB, DL, get(Z80::JQ)).addMBB(FBB));
      ++Count;
    }
  }

  if (BytesAdded)
    *BytesAdded = Bytes;
  return Count;
}

bool Z80InstrInfo::
reverseBranchCondition(SmallVectorImpl<MachineOperand> &Cond) const {
  assert(!Cond.empty() && Cond.size() <= 2 && "Invalid Z80 branch condition!");
  auto CC = Z80::CondCode(Cond[0].getImm());
  if (CC == Z80::COND_INVALID)
    return true;
  Cond[0].setImm(GetOppositeBranchCondition(CC));
  return false;
}

bool Z80::splitReg(
    unsigned ByteSize, unsigned Opc8, unsigned Opc16, unsigned Opc24,
    unsigned &RC, unsigned &LoOpc, unsigned &LoIdx, unsigned &HiOpc,
    unsigned &HiIdx, unsigned &HiOff, bool Has16BitEZ80Ops) {
  switch (ByteSize) {
  default: llvm_unreachable("Unexpected Size!");
  case 1:
    RC = Z80::R8RegClassID;
    LoOpc = HiOpc = Opc8;
    LoIdx = HiIdx = Z80::NoSubRegister;
    HiOff = 0;
    return false;
  case 2:
    if (Has16BitEZ80Ops) {
      RC = Z80::R16RegClassID;
      LoOpc = HiOpc = Opc16;
      LoIdx = HiIdx = Z80::NoSubRegister;
      HiOff = 0;
      return false;
    }
    RC = Z80::R16RegClassID;
    LoOpc = HiOpc = Opc8;
    LoIdx = Z80::sub_low;
    HiIdx = Z80::sub_high;
    HiOff = 1;
    return true;
  case 3:
    // Legalization should have taken care of this if we don't have eZ80 ops
    RC = Z80::R24RegClassID;
    LoOpc = HiOpc = Opc24;
    LoIdx = HiIdx = Z80::NoSubRegister;
    HiOff = 0;
    return false;
  }
}

bool Z80InstrInfo::canExchange(MCRegister RegA, MCRegister RegB) const {
  // The only regs that can be directly exchanged are DE and HL, in any order.
  bool DE = false, HL = false;
  for (MCRegister Reg : {RegA, RegB}) {
    if (RI.isSubRegisterEq(Z80::UDE, Reg))
      DE = true;
    else if (RI.isSubRegisterEq(Z80::UHL, Reg))
      HL = true;
  }
  return DE && HL;
}

void Z80InstrInfo::copyRegister(MachineBasicBlock &MBB,
                                MachineBasicBlock::iterator MI,
                                const DebugLoc &DL, Register DstReg,
                                Register SrcReg, bool KillSrc) const {
  if (DstReg.isPhysical() && SrcReg.isPhysical()) {
    copyPhysReg(MBB, MI, DL, DstReg, SrcReg, KillSrc);
    return;
  }
  if (DstReg == SrcReg)
    return;
  BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), DstReg)
      .addReg(SrcReg, getKillRegState(KillSrc));
}

void Z80InstrInfo::copyPhysReg(MachineBasicBlock &MBB,
                               MachineBasicBlock::iterator MI,
                               const DebugLoc &DL, Register DstReg,
                               Register SrcReg, bool KillSrc,
                               bool RenamableDest,
                               bool RenamableSrc) const {
  assert(DstReg.isPhysical() && SrcReg.isPhysical() &&
    "Expected physical registers");
  bool DstAlt = Z80::ALT16RegClass.contains(DstReg);
  bool SrcAlt = Z80::ALT16RegClass.contains(SrcReg);
  if (DstAlt || SrcAlt) {
    if (DstReg != SrcReg)
      BuildMI(MBB, MI, DL,
              get(DstAlt && SrcAlt ? Z80::ALT_COPY16
                  : DstAlt         ? Z80::ALT_SAVE16
                                   : Z80::ALT_LOAD16),
              DstReg)
          .addReg(SrcReg, getKillRegState(KillSrc));
    return;
  }
  bool DstAltByte = Z80::ALT8RegClass.contains(DstReg);
  bool SrcAltByte = Z80::ALT8RegClass.contains(SrcReg);
  if (DstAltByte != SrcAltByte) {
    // EXX leaves A visible in both banks. The byte moves preserve F, so
    // a dead accumulator can carry the value without saving AF.
    Register Alt = DstAltByte ? DstReg : SrcReg;
    Register Main = DstAltByte ? SrcReg : DstReg;
    if (Alt != Z80::A_ALT && Main != Z80::A &&
        MBB.getParent()->getProperties().hasTracksLiveness() &&
        MBB.computeRegisterLiveness(&RI, Z80::A, MI) ==
            MachineBasicBlock::LQR_Dead) {
      copyPhysReg(MBB, MI, DL, Z80::A, SrcReg, KillSrc);
      copyPhysReg(MBB, MI, DL, DstReg, Z80::A, true);
      return;
    }
    BuildMI(MBB, MI, DL, get(DstAltByte ? Z80::ALT_SAVE8 : Z80::ALT_LOAD8),
            DstReg)
        .addReg(SrcReg, getKillRegState(KillSrc));
    return;
  }
  (void)RenamableDest;
  (void)RenamableSrc;
  LLVM_DEBUG(dbgs() << RI.getName(DstReg) << " = " << RI.getName(SrcReg)
                    << '\n');
  if (DstReg == SrcReg)
    return;
  bool Is24Bit = Subtarget.is24Bit();
  const TargetRegisterInfo &TRI = getRegisterInfo();
  if (Z80::R8RegClass.contains(DstReg, SrcReg)) {
    // Byte copy.
    if (Z80::G8RegClass.contains(DstReg, SrcReg)) {
      // Neither are index registers.
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), DstReg)
        .addReg(SrcReg, getKillRegState(KillSrc));
    } else if (Z80::I8RegClass.contains(DstReg, SrcReg)) {
      assert(Subtarget.hasIndexHalfRegs() && "Need  index half registers");
      // Both are index registers.
      if (Z80::X8RegClass.contains(DstReg, SrcReg)) {
        BuildMI(MBB, MI, DL, get(Z80::LD8xx), DstReg)
          .addReg(SrcReg, getKillRegState(KillSrc));
      } else if (Z80::Y8RegClass.contains(DstReg, SrcReg)) {
        BuildMI(MBB, MI, DL, get(Z80::LD8yy), DstReg)
          .addReg(SrcReg, getKillRegState(KillSrc));
      } else {
        // We are copying between different index registers, so we need to use
        // an intermediate register.
        LiveRegUnits Preserve(TRI);
        Preserve.addLiveOuts(MBB);
        for (auto I = MBB.end(); I != MI;)
          Preserve.stepBackward(*--I);
        MachineInstr &PushAF = applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
        markUseUndef(PushAF, Z80::AF, TRI);
        // The stack save carries these values across the scratch use of A.
        // Marking the whole AF input undef lets copy propagation delete a
        // live incoming A definition, even though POP AF restores it later.
        for (MCRegister R : {Z80::A, Z80::F})
          if (!Preserve.available(R))
            MachineInstrBuilder(*MBB.getParent(), &PushAF)
                .addReg(R, RegState::Implicit);
        BuildMI(MBB, MI, DL, get(Z80::X8RegClass.contains(SrcReg) ? Z80::LD8xx
                                                                  : Z80::LD8yy),
                Z80::A).addReg(SrcReg, getKillRegState(KillSrc));
        BuildMI(MBB, MI, DL, get(Z80::X8RegClass.contains(DstReg) ? Z80::LD8xx
                                                                  : Z80::LD8yy),
                DstReg).addReg(Z80::A);
        applySPAdjust(
            *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
      }
    } else {
      assert(Subtarget.hasIndexHalfRegs() && "Need  index half registers");
      // Only one is an index register, which isn't directly possible if one of
      // them is from HL.  If so, surround with EX DE,HL and use DE instead.
      Register OriginalDst = DstReg, OriginalSrc = SrcReg;
      bool NeedEX = false;
      for (Register *Reg : {&DstReg, &SrcReg}) {
        switch (*Reg) {
        case Z80::H: *Reg = Z80::D; NeedEX = true; break;
        case Z80::L: *Reg = Z80::E; NeedEX = true; break;
        }
      }
      unsigned ExOpc = Is24Bit ? Z80::EX24DE : Z80::EX16DE;
      // The exchanges preserve the other pair. Keep its live byte uses
      // explicit so bank-region export analysis can see that preservation.
      std::optional<LiveRegUnits> Preserve;
      if (NeedEX) {
        Preserve.emplace(TRI);
        Preserve->addLiveOuts(MBB);
        for (auto I = MBB.end(); I != MI;)
          Preserve->stepBackward(*--I);
        Preserve->addReg(OriginalSrc);
      }
      auto ExchangeUses = [&](MachineInstrBuilder Ex, bool Restore) {
        markUseUndef(*Ex, Is24Bit ? Z80::UDE : Z80::DE, TRI);
        markUseUndef(*Ex, Is24Bit ? Z80::UHL : Z80::HL, TRI);
        for (auto Pair : {std::pair{Z80::D, Z80::H},
                          std::pair{Z80::E, Z80::L}}) {
          for (MCRegister R : {Pair.first, Pair.second})
            if (!Preserve->available(R))
              Ex.addReg(Restore ? (R == Pair.first ? Pair.second : Pair.first)
                                : R,
                        RegState::Implicit);
        }
        if (Is24Bit) {
          LiveRegUnits Upper = *Preserve;
          Upper.removeReg(Z80::DE);
          Upper.removeReg(Z80::HL);
          if (!Upper.available(Z80::UDE))
            Ex.addReg(Restore ? Z80::UHL : Z80::UDE, RegState::Implicit);
          if (!Upper.available(Z80::UHL))
            Ex.addReg(Restore ? Z80::UDE : Z80::UHL, RegState::Implicit);
        }
      };
      if (NeedEX) {
        // If the prev instr was an EX DE,HL, just kill it.
        if (MI == MBB.begin() || std::prev(MI)->getOpcode() != ExOpc) {
          auto Ex = BuildMI(MBB, MI, DL, get(ExOpc));
          ExchangeUses(Ex, false);
        } else
          std::prev(MI)->eraseFromParent();
      }
      // COPY expansion attaches the original source's kill to the final
      // exchange. Do not kill its last live byte before that.
      BuildMI(MBB, MI, DL,
              get(Z80::X8RegClass.contains(DstReg, SrcReg) ? Z80::LD8xx
                                                           : Z80::LD8yy),
              DstReg).addReg(SrcReg, getKillRegState(KillSrc && !NeedEX));
      if (NeedEX) {
        Preserve->addReg(OriginalDst);
        ExchangeUses(BuildMI(MBB, MI, DL, get(ExOpc)), true);
      }
    }
    return;
  }
  // Specialized byte copy.
  if (DstReg == Z80::F) {
    // Copies to F.
    bool NeedEX = false;
    switch (SrcReg) {
    case Z80::H: SrcReg = Z80::D; NeedEX = true; break;
    case Z80::L: SrcReg = Z80::E; NeedEX = true; break;
    }
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
             .addReg(TempReg, RegState::Undef));
    copyPhysReg(MBB, MI, DL, Z80::L, SrcReg, KillSrc);
    BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), Z80::H)
        .addReg(Z80::A, RegState::Undef); // Preserve A
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    return;
  }
  if (SrcReg == Z80::F) {
    // Copies from F.
    bool NeedEX = false;
    switch (DstReg) {
    case Z80::H: DstReg = Z80::D; NeedEX = true; break;
    case Z80::L: DstReg = Z80::E; NeedEX = true; break;
    }
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    MachineInstr &PushAF = applySPAdjust(
      *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
    markUseUndef(PushAF, Z80::AF, TRI);
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    copyPhysReg(MBB, MI, DL, DstReg, Z80::L, KillSrc);
    applySPAdjust(*BuildMI(MBB, MI, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), TempReg));
    if (NeedEX)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(Is24Bit ? Z80::UDE : Z80::DE, RegState::ImplicitDefine)
          .addReg(TempReg, RegState::ImplicitDefine);
    return;
  }
  // Specialized word copy.
  if (DstReg == Z80::SPS || DstReg == Z80::SPL) {
    // Copies to SP.
    assert((Z80::A16RegClass.contains(SrcReg) || SrcReg == Z80::DE ||
            Z80::A24RegClass.contains(SrcReg) || SrcReg == Z80::UDE) &&
           "Unimplemented");
    Is24Bit |= DstReg == Z80::SPL;
    MCRegister ExReg;
    if (SrcReg == Z80::DE || SrcReg == Z80::UDE) {
      ExReg = SrcReg;
      SrcReg = SrcReg == Z80::DE ? Z80::HL : Z80::UHL;
    }
    if (ExReg)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(ExReg, RegState::ImplicitDefine)
          .addReg(SrcReg, RegState::ImplicitKill);
    BuildMI(MBB, MI, DL, get(DstReg == Z80::SPL ? Z80::LD24sa : Z80::LD16sa))
        .addReg(SrcReg, getKillRegState(KillSrc));
    if (ExReg)
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24DE : Z80::EX16DE))
          .addReg(ExReg, RegState::ImplicitDefine)
          .addReg(SrcReg, RegState::ImplicitDefine);
    return;
  }
  if (SrcReg == Z80::SPL || SrcReg == Z80::SPS) {
    // Copies from SP.
    Is24Bit |= SrcReg == Z80::SPL;
    unsigned SPAdj = Is24Bit ? 3 : 2;
    bool PreserveFlags =
        MBB.computeRegisterLiveness(&TRI, Z80::F, MI) !=
        MachineBasicBlock::LQR_Dead;
    MCRegister PopReg, ExReg;
    SmallVector<MCRegister, 3> SavedLanes;
    if (DstReg == Z80::UBC || DstReg == Z80::BC ||
        DstReg == Z80::UDE || DstReg == Z80::DE) {
      // Preserve each defined HL lane through the temporary stack address.
      // Undefined lanes and the old destination impose no input dependency.
      for (MCRegister R : {Z80::L, Z80::H, Z80::HLU})
        if ((R != Z80::HLU || Is24Bit) && !isUndefLane(MBB, MI, R, TRI))
          SavedLanes.push_back(R);
    }
    if (DstReg == Z80::UBC || DstReg == Z80::BC) {
      PopReg = DstReg;
      DstReg = Is24Bit ? Z80::UHL : Z80::HL;
      auto Push = BuildMI(MBB, MI, DL,
                          get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
                      .addReg(DstReg, RegState::Undef);
      for (MCRegister R : SavedLanes)
        Push.addReg(R, RegState::Implicit);
      applySPAdjust(*Push);
    } else if (DstReg == Z80::UDE || DstReg == Z80::DE) {
      ExReg = DstReg;
      DstReg = Is24Bit ? Z80::UHL : Z80::HL;
      auto Ex = BuildMI(MBB, MI, DL,
                        get(Is24Bit ? Z80::EX24DE : Z80::EX16DE));
      markUseUndef(*Ex, ExReg, TRI);
      markUseUndef(*Ex, DstReg, TRI);
      markDefDead(*Ex, DstReg, TRI);
      for (MCRegister R : SavedLanes)
        Ex.addReg(R, RegState::Implicit);
    }
    unsigned BaseImm = PopReg ? SPAdj : 0;
    if (PreserveFlags)
      BaseImm += SPAdj;
    BuildMI(MBB, MI, DL, get(Subtarget.is24Bit() ? Z80::LD24ri : Z80::LD16ri),
            DstReg)
        .addImm(BaseImm);
    if (PreserveFlags) {
      auto PushAF = BuildMI(MBB, MI, DL,
                            get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF));
      markUseUndef(*PushAF, Z80::AF, TRI);
      // POP AF restores the incoming values. Make those dependencies visible
      // to subsequent copy propagation even though the full AF use is undef.
      for (MCRegister R : {Z80::A, Z80::F})
        if (!isUndefLane(MBB, PushAF->getIterator(), R, TRI))
          PushAF.addReg(R, RegState::Implicit);
      applySPAdjust(*PushAF);
    }
    BuildMI(MBB, MI, DL, get(SrcReg == Z80::SPL ? Z80::ADD24as : Z80::ADD16as),
            DstReg).addReg(DstReg)->addRegisterDead(Z80::F, &getRegisterInfo());
    if (PreserveFlags)
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    if (PopReg) {
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), DstReg)
          .addReg(DstReg);
      applySPAdjust(*BuildMI(MBB, MI, DL,
                             get(Is24Bit ? Z80::POP24r : Z80::POP16r), PopReg));
    } else if (ExReg) {
      auto Ex = BuildMI(MBB, MI, DL,
                        get(Is24Bit ? Z80::EX24DE : Z80::EX16DE));
      markUseUndef(*Ex, ExReg, TRI);
      for (MCRegister R : SavedLanes)
        Ex.addReg(R == Z80::L ? Z80::E : R == Z80::H ? Z80::D : Z80::DEU,
                  RegState::Implicit);
    }
    return;
  }
  Is24Bit = Z80::R24RegClass.contains(DstReg, SrcReg);
  if (Is24Bit == Subtarget.is24Bit()) {
    // Special case DE/HL = HL/DE<kill> as EX DE,HL.
    if (KillSrc && canExchange(DstReg, SrcReg)) {
      MachineInstrBuilder MIB = BuildMI(MBB, MI, DL,
                                        get(Is24Bit ? Z80::EX24DE
                                                    : Z80::EX16DE));
      markUseKill(*MIB, SrcReg, TRI);
      markDefDead(*MIB, SrcReg, TRI);
      markUseUndef(*MIB, DstReg, TRI);
      return;
    }
    bool IsSrcIndexReg = Z80::I16RegClass.contains(SrcReg) ||
                         Z80::I24RegClass.contains(SrcReg);
    // Special case copies from index registers when we have eZ80 ops.
    if (Subtarget.hasEZ80Ops() && IsSrcIndexReg) {
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::LEA24ro : Z80::LEA16ro), DstReg)
        .addReg(SrcReg, getKillRegState(KillSrc)).addImm(0);
      return;
    }
    // If both are 24-bit then the upper byte needs to be preserved.
    // Otherwise copies of index registers may need to use this method if:
    // - Both are index registers: PUSH/POP avoids two byte transfers through
    //   a saved accumulator and preserves AF in 29 T-states instead of 74.
    // - We are optimizing for size and exactly one reg is an index reg because
    //     PUSH SrcReg \ POP DstReg is (2 + NumIndexRegs) bytes but slower
    //     LD DstRegLo,SrcRegLo \ LD DstRegHi,SrcRegHi is 4 bytes but faster
    // - We don't have undocumented half index copies
    bool IsDstIndexReg = Z80::I16RegClass.contains(DstReg) ||
                         Z80::I24RegClass.contains(DstReg);
    unsigned NumIndexRegs = IsSrcIndexReg + IsDstIndexReg;
    bool OptSize = MBB.getParent()->getFunction().hasOptSize();
    if (Is24Bit || NumIndexRegs == 2 || (NumIndexRegs == 1 && OptSize) ||
        (NumIndexRegs && !Subtarget.hasIndexHalfRegs())) {
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
               .addReg(SrcReg, getKillRegState(KillSrc)));
      applySPAdjust(*BuildMI(MBB, MI, DL,
                             get(Is24Bit ? Z80::POP24r : Z80::POP16r), DstReg));
      return;
    }
  }
  // Otherwise, implement as two copies. A 16-bit copy should copy high and low
  // 8 bits separately.
  assert(Z80::R16RegClass.contains(DstReg, SrcReg) && "Unknown copy width");
  unsigned SubLo = Z80::sub_low;
  unsigned SubHi = Z80::sub_high;
  MCRegister DstLoReg = RI.getSubReg(DstReg, SubLo);
  MCRegister SrcLoReg = RI.getSubReg(SrcReg, SubLo);
  MCRegister DstHiReg = RI.getSubReg(DstReg, SubHi);
  MCRegister SrcHiReg = RI.getSubReg(SrcReg, SubHi);
 {
    // If SrcLoDstHiOverlap then copy out SrcLo before SrcHi overwrites it,
    // otherwise the order doesn't matter.
    // A whole-pair COPY may carry only one defined byte. Preserve that
    // information when exposing its byte uses to the machine verifier.
    for (auto [Dst, Src] :
         {std::pair{DstLoReg, SrcLoReg}, std::pair{DstHiReg, SrcHiReg}}) {
      if (Z80::G8RegClass.contains(Dst, Src) && isUndefLane(MBB, MI, Src, TRI))
        BuildMI(MBB, MI, DL, get(Z80::LD8gg), Dst).addReg(Src, RegState::Undef);
      else
        copyPhysReg(MBB, MI, DL, Dst, Src, KillSrc);
    }
  }
  --MI;
  MI->addRegisterDefined(DstReg, &RI);
  if (KillSrc)
    MI->addRegisterKilled(SrcReg, &RI, true);
}

void Z80InstrInfo::storeRegToStackSlot(MachineBasicBlock &MBB,
                                       MachineBasicBlock::iterator MI,
                                       Register SrcReg, bool IsKill, int FI,
                                       const TargetRegisterClass *TRC,
                                       Register VReg,
                                       MachineInstr::MIFlag Flags) const {
  const TargetRegisterInfo *TRI = &getRegisterInfo();
  (void)VReg;
  (void)Flags;
  const DebugLoc &DL = MBB.findDebugLoc(MI);
  bool Is24Bit = Subtarget.is24Bit();

  auto &MF = *MBB.getParent();
  auto *MMO = MF.getMachineMemOperand(
      MachinePointerInfo::getFixedStack(MF, FI), MachineMemOperand::MOStore,
      TRI->getSpillSize(*TRC), MF.getFrameInfo().getObjectAlign(FI));

  if (TRC->contains(Z80::HL_ALT) || TRC->contains(Z80::DE_ALT) ||
      TRC->contains(Z80::BC_ALT)) {
    BuildMI(MBB, MI, DL, get(Z80::BANK_LD16or))
        .addFrameIndex(FI)
        .addImm(0)
        .addReg(SrcReg, getKillRegState(IsKill))
        .addMemOperand(MMO);
    return;
  }

  switch (SrcReg) {
  case Z80::F: {
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    MachineInstr &PushAF = applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
    markUseUndef(PushAF, Z80::AF, *TRI);
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    storeRegToStackSlot(MBB, MI, Z80::L, true, FI, &Z80::R8RegClass,
              Register(), MachineInstr::NoFlags);
    applySPAdjust(*BuildMI(MBB, MI, DL,
                           get(Is24Bit ? Z80::POP24r : Z80::POP16r), TempReg));
    return;
  }
  }

  unsigned Opc;
  switch (TRI->getSpillSize(*TRC)) {
  default:
    llvm_unreachable("Unexpected regclass size");
  case 1:
    Opc = Z80::LD8or;
    break;
  case 2:
    if (Subtarget.has16BitEZ80Ops()) {
      Opc = Z80::LD16or;
    } else {
      // Spill the full register so InlineSpiller updates lane liveness for
      // that operand. Synthesizing a subregister store here can leave its lane
      // dead after splitting or rematerialization.
      Opc = Z80::LD88or;
    }
    break;
  case 3:
    assert(Is24Bit && "Only 24-bit should have 3 byte stack slots");
    Opc = Z80::LD24or;
    break;
  }
  BuildMI(MBB, MI, DL, get(Opc))
      .addFrameIndex(FI).addImm(0).addReg(SrcReg, getKillRegState(IsKill))
      .addMemOperand(MMO);
}

void Z80InstrInfo::loadRegFromStackSlot(MachineBasicBlock &MBB,
                                        MachineBasicBlock::iterator MI,
                                        Register DstReg, int FI,
                                        const TargetRegisterClass *TRC,
                                        Register VReg, unsigned SubReg,
                                        MachineInstr::MIFlag Flags) const {
  const TargetRegisterInfo *TRI = &getRegisterInfo();
  assert(!SubReg && "Partial reloads are not supported");
  (void)VReg;
  (void)Flags;
  const DebugLoc &DL = MBB.findDebugLoc(MI);
  bool Is24Bit = Subtarget.is24Bit();

  auto &MF = *MBB.getParent();
  auto *MMO = MF.getMachineMemOperand(
      MachinePointerInfo::getFixedStack(MF, FI), MachineMemOperand::MOLoad,
      TRI->getSpillSize(*TRC), MF.getFrameInfo().getObjectAlign(FI));

  if (TRC->contains(Z80::HL_ALT) || TRC->contains(Z80::DE_ALT) ||
      TRC->contains(Z80::BC_ALT)) {
    BuildMI(MBB, MI, DL, get(Z80::BANK_LD16ro), DstReg)
        .addFrameIndex(FI)
        .addImm(0)
        .addMemOperand(MMO);
    return;
  }

  switch (DstReg) {
  case Z80::F: {
    Register TempReg = Is24Bit ? Z80::UHL : Z80::HL;
    applySPAdjust(
        *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
             .addReg(TempReg, RegState::Undef));
    loadRegFromStackSlot(MBB, MI, Z80::L, FI, &Z80::R8RegClass, Register(), 0,
                         MachineInstr::NoFlags);
    BuildMI(MBB, MI, DL, get(TargetOpcode::COPY), Z80::H)
        .addReg(Z80::A, RegState::Undef); // Preserve A
    BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa), TempReg)
        .addReg(TempReg, RegState::Undef);
    applySPAdjust(
      *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    return;
  }
  }

  unsigned Opc;
  switch (TRI->getSpillSize(*TRC)) {
  default:
    llvm_unreachable("Unexpected regclass size");
  case 1:
    Opc = Z80::LD8ro;
    break;
  case 2:
    // Keep the destination and memory access at the spill slot's width. In ADL
    // mode the byte-pair pseudo reloads two bytes through a full-width
    // address. The spiller may still supply a virtual destination at this
    // stage.
    Opc = Subtarget.has16BitEZ80Ops() ? Z80::LD16ro : Z80::LD88ro;
    break;
  case 3:
    assert(Is24Bit && "Only 24-bit should have 3 byte stack slots");
    Opc = Z80::LD24ro;
    if (DstReg.isPhysical())
      if (auto SuperReg = TRI->getMatchingSuperReg(DstReg, Z80::sub_short,
                                                   &Z80::R24RegClass))
        DstReg = SuperReg;
    break;
  }
  BuildMI(MBB, MI, DL, get(Opc), DstReg).addFrameIndex(FI).addImm(0)
      .addMemOperand(MMO);
}

bool Z80InstrInfo::isFrameOperand(const MachineInstr &MI, unsigned int Op,
                                  int &FrameIndex) const {
  if (MI.getOperand(Op).isFI() &&
      MI.getOperand(Op + 1).isImm() && MI.getOperand(Op + 1).getImm() == 0) {
    FrameIndex = MI.getOperand(Op).getIndex();
    return true;
  }
  return false;
}

static bool isFrameLoadOpcode(int Opcode) {
  switch (Opcode) {
  case Z80::BANK_LD16ro:
    return true;
  default:
    return false;
  case Z80::LD8ro:
  case Z80::LD8go:
  case Z80::LD16ro:
  case Z80::LD88ro:
  case Z80::LD24ro:
    return true;
  }
}
Register Z80InstrInfo::isLoadFromStackSlot(const MachineInstr &MI,
                                           int &FrameIndex) const {
  if (isFrameLoadOpcode(MI.getOpcode()) && !MI.getOperand(0).getSubReg() &&
      isFrameOperand(MI, 1, FrameIndex))
    return MI.getOperand(0).getReg();
  return Register();
}

static Register scavengeOrCreateRegister(const TargetRegisterClass *RC,
                                         MachineRegisterInfo &MRI,
                                         MachineBasicBlock::iterator II,
                                         RegScavenger *RS = nullptr,
                                         int SPAdj = 0,
                                         bool AllowSpill = true) {
  return RS ? RS->scavengeRegisterBackwards(*RC, II, false, SPAdj, AllowSpill)
            : MRI.createVirtualRegister(RC);
}

static Register findUnusedOrCreateRegister(const TargetRegisterClass *RC,
                                           MachineRegisterInfo &MRI,
                                           RegScavenger *RS = nullptr) {
  return RS ? RS->FindUnusedReg(RC) : MRI.createVirtualRegister(RC);
}
static Register createIfVirtual(Register Reg, MachineRegisterInfo &MRI) {
  return Reg.isPhysical() ? Reg
                          : MRI.createVirtualRegister(MRI.getRegClass(Reg));
}

bool Z80InstrInfo::isSchedulingBoundary(const MachineInstr &MI,
                                       const MachineBasicBlock *MBB,
                                       const MachineFunction &MF) const {
  // Keep register bank switches and interrupt boundaries in place. In
  // particular, EI defers interrupts until the next instruction completes.
  if (MI.isInlineAsm() || MI.getOpcode() == Z80::DI ||
      MI.getOpcode() == Z80::EI || MI.getOpcode() == Z80::EXX16 ||
      MI.getOpcode() == Z80::EXX24 || MI.getOpcode() == Z80::EXAF)
    return true;

  // Import ABI inputs before computing addresses. An address addition
  // alongside two incoming byte pairs can occupy every legal source pair.
  // Spilling virtual values cannot release these fixed physical lifetimes.
  if (MBB == &MF.front() && MI.isCopy() &&
      MI.getOperand(0).getReg().isVirtual() &&
      MI.getOperand(1).getReg().isPhysical() &&
      MF.getRegInfo().isLiveIn(MI.getOperand(1).getReg()))
    return true;
  return TargetInstrInfo::isSchedulingBoundary(MI, MBB, MF);
}

void Z80InstrInfo::rewriteFrameIndex(MachineInstr &MI, unsigned FIOperandNum,
                                     Register BaseReg, int64_t Offset,
                                     RegScavenger *RS, int SPAdj) const {
  MachineBasicBlock::iterator II(MI);
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const Z80RegisterInfo &TRI = getRegisterInfo();
  DebugLoc DL = MI.getDebugLoc();
  bool Is24Bit = Subtarget.is24Bit();
  int64_t NewOffset = Offset + TRI.getFrameIndexInstrOffset(&MI, FIOperandNum);

  unsigned Opc = MI.getOpcode();
  bool IllegalLEA = Opc == Z80::LEA16ro && !Subtarget.hasEZ80Ops();
  bool BaseIsIndex = Is24Bit ? Z80::I24RegClass.contains(BaseReg)
                             : Z80::I16RegClass.contains(BaseReg);
  if (BaseIsIndex && TRI.isFrameOffsetLegal(&MI, BaseReg, Offset) &&
      !IllegalLEA) {
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, false);
    if (!NewOffset && (Opc == Z80::PEA24o || Opc == Z80::PEA16o)) {
      MI.setDesc(get(Opc == Z80::PEA24o ? Z80::PUSH24r : Z80::PUSH16r));
      MI.removeOperand(FIOperandNum + 1);
      return;
    }
    MI.getOperand(FIOperandNum + 1).ChangeToImmediate(NewOffset);
    return;
  }

  // Save F only when it is live at the insertion point.
  bool SaveFlags = BaseReg == Z80::SPL || BaseReg == Z80::SPS ||
                   MBB.computeRegisterLiveness(&getRegisterInfo(), Z80::F, II) !=
                       MachineBasicBlock::LQR_Dead;
  Register OffsetReg = scavengeOrCreateRegister(
      Is24Bit ? &Z80::O24RegClass : &Z80::O16RegClass, MRI, II, RS, SPAdj);
  if ((Opc == Z80::LEA24ro &&
       Z80::A24RegClass.contains(MI.getOperand(0).getReg())) ||
      (Opc == Z80::LEA16ro &&
       Z80::A16RegClass.contains(MI.getOperand(0).getReg()))) {
    Register Op0Reg = MI.getOperand(0).getReg();
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LD24ri : Z80::LD16ri), OffsetReg)
        .addImm(NewOffset);
    copyRegister(MBB, II, DL, Op0Reg, BaseReg);
    if (SaveFlags)
      markUseUndef(applySPAdjust(*BuildMI(MBB, II, DL,
                                         get(Is24Bit ? Z80::PUSH24AF
                                                     : Z80::PUSH16AF))),
                   Z80::AF, TRI);
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::ADD24ao : Z80::ADD16ao), Op0Reg)
        .addReg(Op0Reg).addReg(OffsetReg, RegState::Kill)
        ->addRegisterDead(Z80::F, &TRI);
    if (SaveFlags)
      applySPAdjust(
          *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    MI.eraseFromParent();
    return;
  }

  if (Register ScratchReg = scavengeOrCreateRegister(
          Is24Bit ? &Z80::A24RegClass : &Z80::A16RegClass, MRI, II, RS,
          SPAdj)) {
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LD24ri : Z80::LD16ri), OffsetReg)
        .addImm(NewOffset);
    copyRegister(MBB, II, DL, ScratchReg, BaseReg);
    if (SaveFlags)
      markUseUndef(applySPAdjust(*BuildMI(MBB, II, DL,
                                         get(Is24Bit ? Z80::PUSH24AF
                                                     : Z80::PUSH16AF))),
                   Z80::AF, TRI);
    Register TempReg = createIfVirtual(ScratchReg, MRI);
    BuildMI(MBB, II, DL, get(Is24Bit ? Z80::ADD24ao : Z80::ADD16ao), TempReg)
        .addReg(ScratchReg).addReg(OffsetReg, RegState::Kill)
        ->addRegisterDead(Z80::F, &TRI);
    if (SaveFlags)
      applySPAdjust(
          *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    if (IllegalLEA) {
      copyRegister(MBB, II, DL, MI.getOperand(0).getReg(), TempReg);
      MI.eraseFromParent();
      return;
    }
    MI.getOperand(FIOperandNum).ChangeToRegister(TempReg, false);
    if ((Is24Bit ? Z80::I24RegClass : Z80::I16RegClass).contains(TempReg)) {
      MI.getOperand(FIOperandNum + 1).ChangeToImmediate(0);
      return;
    }
    switch (Opc) {
    default: llvm_unreachable("Unexpected opcode!");
    case Z80::ALT_SPILL8o: Opc = Z80::ALT_SPILL8p; break;
    case Z80::ALT_RELOAD8o: Opc = Z80::ALT_RELOAD8p; break;
    case Z80::LD24ro:  Opc = Z80::LD24rp;  break;
    case Z80::LD16ro:  Opc = Z80::LD16rp;  break;
    case Z80::LD88ro:  Opc = Z80::LD88rp;  break;
    case Z80::LD8ro:   Opc = Z80::LD8rp;   break;
    case Z80::LD8go:   Opc = Z80::LD8gp;   break;
    case Z80::LD24or:  Opc = Z80::LD24pr;  break;
    case Z80::LD16or:  Opc = Z80::LD16pr;  break;
    case Z80::LD88or:  Opc = Z80::LD88pr;  break;
    case Z80::LD8or:   Opc = Z80::LD8pr;   break;
    case Z80::LD8og:   Opc = Z80::LD8pg;   break;
    case Z80::LD8oi:   Opc = Z80::LD8pi;   break;
    case Z80::PEA24o:  Opc = Z80::PUSH24r; break;
    case Z80::PEA16o:  Opc = Z80::PUSH16r; break;
    case Z80::RLC8o:   Opc = Z80::RLC8p;   break;
    case Z80::RRC8o:   Opc = Z80::RRC8p;   break;
    case Z80::RL8o:    Opc = Z80::RL8p;    break;
    case Z80::RR8o:    Opc = Z80::RR8p;    break;
    case Z80::SLA8o:   Opc = Z80::SLA8p;   break;
    case Z80::SRA8o:   Opc = Z80::SRA8p;   break;
    case Z80::SRL8o:   Opc = Z80::SRL8p;   break;
    case Z80::BIT8ob:  Opc = Z80::BIT8pb;  break;
    case Z80::RES8ob:  Opc = Z80::RES8pb;  break;
    case Z80::SET8ob:  Opc = Z80::SET8pb;  break;
    case Z80::INC8o:   Opc = Z80::INC8p;   break;
    case Z80::DEC8o:   Opc = Z80::DEC8p;   break;
    case Z80::ADD8ao:  Opc = Z80::ADD8ap;  break;
    case Z80::ADC8ao:  Opc = Z80::ADC8ap;  break;
    case Z80::SUB8ao:  Opc = Z80::SUB8ap;  break;
    case Z80::SBC8ao:  Opc = Z80::SBC8ap;  break;
    case Z80::AND8ao:  Opc = Z80::AND8ap;  break;
    case Z80::XOR8ao:  Opc = Z80::XOR8ap;  break;
    case Z80::OR8ao:   Opc = Z80::OR8ap;   break;
    case Z80::CP8ao:   Opc = Z80::CP8ap;   break;
    case Z80::LEA24ro: case Z80::LEA16ro:
      copyRegister(MBB, ++II, DL, MI.getOperand(0).getReg(),
                   MI.getOperand(FIOperandNum).getReg());
      MI.eraseFromParent();
      return;
    }
    MI.setDesc(get(Opc));
    MI.removeOperand(FIOperandNum + 1);
    return;
  }

  applySPAdjust(
      *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
           .addReg(BaseReg));
  BuildMI(MBB, II, DL, get(Is24Bit ? Z80::LD24ri : Z80::LD16ri), OffsetReg)
      .addImm(NewOffset);
  if (SaveFlags)
    markUseUndef(applySPAdjust(*BuildMI(MBB, II, DL,
                                       get(Is24Bit ? Z80::PUSH24AF
                                                   : Z80::PUSH16AF))),
                 Z80::AF, TRI);
  BuildMI(MBB, II, DL, get(Is24Bit ? Z80::ADD24ao : Z80::ADD16ao), BaseReg)
      .addReg(BaseReg).addReg(OffsetReg, RegState::Kill)
      ->addRegisterDead(Z80::F, &TRI);
  if (SaveFlags)
    applySPAdjust(
        *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
  if (Opc == Z80::PEA24o || Opc == Z80::PEA16o) {
    MI.setDesc(get(Opc == Z80::PEA24o ? Z80::EX24sa : Z80::EX16sa));
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, true);
    MI.getOperand(FIOperandNum + 1).ChangeToRegister(BaseReg, false);
    MI.tieOperands(0, 1);
    return;
  }
  ++II;
  if (IllegalLEA) {
    copyRegister(MBB, II, DL, MI.getOperand(0).getReg(), BaseReg);
    MI.eraseFromParent();
  } else {
    MI.getOperand(FIOperandNum).ChangeToRegister(BaseReg, false);
    MI.getOperand(FIOperandNum + 1).ChangeToImmediate(0);
  }
  applySPAdjust(
      *BuildMI(MBB, II, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r), BaseReg));
}

static bool isFrameStoreOpcode(int Opcode) {
  switch (Opcode) {
  case Z80::BANK_LD16or:
    return true;
  default:
    return false;
  case Z80::LD8or:
  case Z80::LD8og:
  case Z80::LD16or:
  case Z80::LD88or:
  case Z80::LD24or:
    return true;
  }
}
Register Z80InstrInfo::isStoreToStackSlot(const MachineInstr &MI,
                                          int &FrameIndex) const {
  if (isFrameStoreOpcode(MI.getOpcode()) && !MI.getOperand(2).getSubReg() &&
      isFrameOperand(MI, 0, FrameIndex))
    return MI.getOperand(2).getReg();
  return Register();
}

bool Z80InstrInfo::isIgnorableUse(const MachineInstr &MI,
                                  unsigned OpIdx) const {
  // Rematerialization uses the proven constant, independently of the bank's
  // current contents. The original instruction still reads its incoming pair.
  return MI.getOpcode() == Z80::BANK_KNOWN16;
}

bool Z80InstrInfo::isReMaterializableImpl(const MachineInstr &MI) const {
  switch (MI.getOpcode()) {
  case Z80::LD8r0:
  case Z80::LD24r0:
  case Z80::LD24r_1:
  case Z80::LD8ri:
  case Z80::LD16ri:
  case Z80::LD24ri:
  case Z80::BANK_LD16ri:
  case Z80::BANK_KNOWN16:
    return true;
  }
  return false;
}

void Z80InstrInfo::reMaterialize(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator I, Register DstReg,
                                 unsigned SubIdx, const MachineInstr &Orig,
                                 LaneBitmask UsedLanes) const {
  const TargetRegisterInfo &TRI = getRegisterInfo();
  if (Orig.getOpcode() == Z80::BANK_KNOWN16) {
    assert(!SubIdx && "known addresses are rematerialized as whole pairs");
    BuildMI(MBB, I, Orig.getDebugLoc(), get(Z80::BANK_LD16ri), DstReg)
        .add(Orig.getOperand(2));
    return;
  }
  if (!Orig.modifiesRegister(Z80::F, &TRI) ||
      MBB.computeRegisterLiveness(&TRI, Z80::F, I) ==
      MachineBasicBlock::LQR_Dead)
    return TargetInstrInfo::reMaterialize(MBB, I, DstReg, SubIdx, Orig,
                                          UsedLanes);
  // The instruction clobbers F. Re-materialize as LDri to avoid side effects.
  unsigned Opc;
  int Value;
  switch (Orig.getOpcode()) {
  default: llvm_unreachable("Unexpected instruction!");
  case Z80::LD8r0:   Opc = Z80::LD8ri;  Value =  0; break;
  case Z80::LD24r0:  Opc = Z80::LD24ri; Value =  0; break;
  case Z80::LD24r_1: Opc = Z80::LD24ri; Value = -1; break;
  }
  const MachineOperand &OrigReg = Orig.getOperand(0);
  MachineInstr &NewMI =
      *BuildMI(MBB, I, Orig.getDebugLoc(), get(Opc)).add(OrigReg).addImm(Value);
  NewMI.substituteRegister(OrigReg.getReg(), DstReg, SubIdx, TRI);
}

void Z80InstrInfo::
expandLoadStoreWord(const TargetRegisterClass *ARC, unsigned AOpc,
                    const TargetRegisterClass *ORC, unsigned OOpc,
                    MachineInstr &MI, unsigned RegIdx) const {
  MCRegister Reg = MI.getOperand(RegIdx).getReg();
  assert(ARC->contains(Reg) != ORC->contains(Reg) &&
         "RegClasses should be covering and disjoint");
  MI.setDesc(get(ARC->contains(Reg) ? AOpc : OOpc));
  (void)ORC;
}

bool Z80InstrInfo::expandPostRAPseudo(MachineInstr &MI) const {
  DebugLoc DL = MI.getDebugLoc();
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  auto Next = ++MachineBasicBlock::iterator(MI);
  MachineInstrBuilder MIB(MF, MI);
  const TargetRegisterInfo &TRI = getRegisterInfo();
  bool Is24Bit = Subtarget.is24Bit();
  bool UseLEA = Is24Bit && !MF.getFunction().hasOptSize();
  // Check physical-register liveness at the insertion point.
  auto isLive = [&](MCRegister R, MachineBasicBlock::iterator Where) {
    return MBB.computeRegisterLiveness(&getRegisterInfo(), R, Where) !=
           MachineBasicBlock::LQR_Dead;
  };
  LLVM_DEBUG(dbgs() << "\nZ80InstrInfo::expandPostRAPseudo:"; MI.dump());
  switch (unsigned Opc = MI.getOpcode()) {
  default:
    return false;
  case Z80::BANK_SETH16:
    if (Z80::ALT16RegClass.contains(MI.getOperand(0).getReg()))
      return false;
    [[fallthrough]];
  case Z80::SETH16:
    MI.setDesc(get(Z80::LD8ri));
    MI.getOperand(0).setReg(
        TRI.getSubReg(MI.getOperand(0).getReg(), Z80::sub_high));
    MI.untieRegOperand(0);
    MI.removeOperand(1);
    break;
  case Z80::INCL16:
  case Z80::DECL16:
    MI.setDesc(get(Opc == Z80::INCL16 ? Z80::INC8r : Z80::DEC8r));
    for (unsigned Op : {0u, 1u})
      MI.getOperand(Op).setReg(
          TRI.getSubReg(MI.getOperand(Op).getReg(), Z80::sub_low));
    break;
  case Z80::BANK_ADD16:
    if (Z80::ALT16RegClass.contains(MI.getOperand(0).getReg()) ||
        Z80::ALT16RegClass.contains(MI.getOperand(2).getReg()))
      return false;
    MI.setDesc(get(Z80::ADD16rr));
    return expandPostRAPseudo(MI);
  case Z80::BANK_LD16ro:
  case Z80::BANK_LD16or: {
    bool Load = Opc == Z80::BANK_LD16ro;
    unsigned Op = Load ? 0 : 2;
    Register R = MI.getOperand(Op).getReg();
    MI.setDesc(get(Load ? Z80::LD88ro : Z80::LD88or));
    if (!Z80::ALT16RegClass.contains(R))
      break;
    // Lower bank spills before frame layout. The ordinary frame access can
    // then select and scavenge its address with HL's temporary use visible.
    auto Push = BuildMI(MBB, MI, DL, get(Z80::PUSH16r))
                    .addReg(Z80::HL, RegState::Undef);
    for (MCRegister Lane : {Z80::H, Z80::L})
      if (!isUndefLane(MBB, Push->getIterator(), Lane, TRI))
        Push.addReg(Lane, RegState::Implicit);
    applySPAdjust(*Push);
    if (Load) {
      BuildMI(MBB, Next, DL, get(Z80::ALT_SAVE16))
          .add(MI.getOperand(0))
          .addReg(Z80::HL);
      MI.getOperand(0).setIsDead(false);
    } else
      BuildMI(MBB, MI, DL, get(Z80::ALT_LOAD16), Z80::HL).addReg(R);
    MI.getOperand(Op).setReg(Z80::HL);
    applySPAdjust(*BuildMI(MBB, Next, DL, get(Z80::POP16r), Z80::HL));
    break;
  }
  case Z80::BANK_LD8pg: {
    Register Dst = MI.getOperand(0).getReg();
    Register Src = MI.getOperand(1).getReg();
    int Scratch = MI.findRegisterDefOperandIdx(Z80::A, nullptr);
    if (Scratch != -1)
      MI.removeOperand(Scratch);
    if (Z80::A16RegClass.contains(Dst)) {
      MI.setDesc(get(Z80::LD8pg));
      break;
    }
    if (Src != Z80::A)
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), Z80::A).add(MI.getOperand(1));
    MI.getOperand(1).setReg(Z80::A);
    MI.getOperand(1).setIsKill(true);
    MI.setDesc(get(Z80::ALT16RegClass.contains(Dst) ? Z80::BANK_LD8pa
                                                  : Z80::LD8pa));
    break;
  }
  case Z80::BANK_LD16ri:
  case Z80::BANK_LD16rm:
  case Z80::BANK_LD16mr:
  case Z80::BANK_INC16:
  case Z80::BANK_DEC16:
  case Z80::BANK_INCL16:
  case Z80::BANK_DECL16:
  case Z80::BANK_LD8ap:
  case Z80::BANK_LD8pa: {
    unsigned Op = Opc == Z80::BANK_LD8ap || Opc == Z80::BANK_LD16mr ? 1 : 0;
    if (Z80::ALT16RegClass.contains(MI.getOperand(Op).getReg()))
      return false;
    if (Opc == Z80::BANK_INCL16 || Opc == Z80::BANK_DECL16) {
      MI.setDesc(get(Opc == Z80::BANK_INCL16 ? Z80::INC8r : Z80::DEC8r));
      for (unsigned I : {0u, 1u})
        MI.getOperand(I).setReg(TRI.getSubReg(MI.getOperand(I).getReg(),
                                            Z80::sub_low));
      break;
    }
    unsigned MainOpc = Opc == Z80::BANK_LD16ri  ? Z80::LD16ri
                       : Opc == Z80::BANK_LD16rm ? Z80::LD16rm
                       : Opc == Z80::BANK_LD16mr ? Z80::LD16mr
                       : Opc == Z80::BANK_INC16 ? Z80::INC16r
                       : Opc == Z80::BANK_DEC16 ? Z80::DEC16r
                       : Opc == Z80::BANK_LD8ap ? Z80::LD8ap
                                                : Z80::LD8pa;
    MI.setDesc(get(MainOpc));
    if (Opc == Z80::BANK_LD16rm || Opc == Z80::BANK_LD16mr)
      return expandPostRAPseudo(MI);
    break;
  }
  case Z80::ALU8_ADJ: {
    Register Base = MI.getOperand(0).getReg();
    int64_t Offset = MI.getOperand(1).getImm();
    unsigned MemoryOpc = MI.getOperand(2).getImm();
    assert((Offset == 1 || Offset == -1) && "expected adjacent byte");
    if (Z80::I16RegClass.contains(Base)) {
      unsigned IndexedOpc = 0;
      switch (MemoryOpc) {
      case Z80::ADD8ap: IndexedOpc = Z80::ADD8ao; break;
      case Z80::SUB8ap: IndexedOpc = Z80::SUB8ao; break;
      case Z80::AND8ap: IndexedOpc = Z80::AND8ao; break;
      case Z80::OR8ap: IndexedOpc = Z80::OR8ao; break;
      case Z80::XOR8ap: IndexedOpc = Z80::XOR8ao; break;
      default: llvm_unreachable("unexpected adjacent ALU operation");
      }
      MI.removeOperand(2);
      MI.setDesc(get(IndexedOpc));
      return true;
    }
    BuildMI(MBB, MI, DL, get(Offset > 0 ? Z80::INC16r : Z80::DEC16r), Base)
        .addReg(Base);
    BuildMI(MBB, MI, DL, get(MemoryOpc)).addReg(Base).cloneMemRefs(MI);
    bool Restore = !MI.getOperand(0).isKill() &&
                   MBB.computeRegisterLiveness(&TRI, Base, Next) !=
                       MachineBasicBlock::LQR_Dead;
    // The pseudo preserves its base, including any callee-saved value that
    // prologue insertion has already decided needs no save.
    for (const MCPhysReg *Saved = TRI.getCalleeSavedRegs(&MF);
         !Restore && Saved && *Saved; ++Saved)
      Restore = TRI.regsOverlap(Base, *Saved);
    if (Restore)
      BuildMI(MBB, MI, DL, get(Offset > 0 ? Z80::DEC16r : Z80::INC16r), Base)
          .addReg(Base);
    MI.eraseFromParent();
    return true;
  }
  case Z80::LD8_ADJ:
  case Z80::ST8_ADJ: {
    bool Load = Opc == Z80::LD8_ADJ;
    unsigned Op = Load ? 1 : 0;
    Register Base = MI.getOperand(Op).getReg();
    int64_t Offset = MI.getOperand(Op + 1).getImm();
    assert((Offset == 1 || Offset == -1) && "expected adjacent byte");
    bool SamePage = MI.getOperand(3).getImm();
    MI.removeOperand(3);
    if (Z80::I16RegClass.contains(Base)) {
      MI.setDesc(get(Load ? Z80::LD8ro : Z80::LD8or));
      return expandPostRAPseudo(MI);
    }
    // Byte steps are two cycles cheaper but overwrite the flags.
    bool Byte = SamePage && MF.getProperties().hasTracksLiveness() &&
                MBB.computeRegisterLiveness(&TRI, Z80::F, Next) ==
                    MachineBasicBlock::LQR_Dead;
    for (const MCPhysReg *Saved = TRI.getCalleeSavedRegs(&MF);
         Byte && Saved && *Saved; ++Saved)
      Byte = !TRI.regsOverlap(*Saved, Z80::F);
    Register Step = Byte ? Register(TRI.getSubReg(Base, Z80::sub_low)) : Base;
    unsigned Inc = Byte ? Z80::INC8r : Z80::INC16r;
    unsigned Dec = Byte ? Z80::DEC8r : Z80::DEC16r;
    BuildMI(MBB, MI, DL, get(Offset > 0 ? Inc : Dec), Step).addReg(Step);
    auto Access = BuildMI(MBB, MI, DL, get(Load ? Z80::LD8ap : Z80::LD8pa));
    if (Load)
      Access.addDef(Z80::A);
    Access.addReg(Base);
    if (!Load)
      Access.addReg(Z80::A);
    Access.cloneMemRefs(MI);
    bool Restore = !MI.getOperand(Op).isKill() &&
                   MBB.computeRegisterLiveness(&TRI, Base, Next) !=
                       MachineBasicBlock::LQR_Dead;
    // Prologue insertion has already processed the pseudo's preserved base.
    // Keep that contract for callee-saved pairs even when its local value dies.
    for (const MCPhysReg *Saved = TRI.getCalleeSavedRegs(&MF);
         !Restore && Saved && *Saved; ++Saved)
      Restore = TRI.regsOverlap(Base, *Saved);
    if (Restore)
      BuildMI(MBB, MI, DL, get(Offset > 0 ? Dec : Inc), Step).addReg(Step);
    MI.eraseFromParent();
    return true;
  }
  case Z80::BANK_BIT8pb:
  case Z80::BANK_LD8pi:
    if (MI.getOperand(0).getReg() == Z80::HL_ALT)
      return false;
    MI.setDesc(get(Opc == Z80::BANK_BIT8pb ? Z80::BIT8pb : Z80::LD8pi));
    break;
  case Z80::BANK_KNOWN16:
    if (MI.getOperand(0).getReg() != MI.getOperand(1).getReg())
      copyPhysReg(MBB, MI, DL, MI.getOperand(0).getReg(),
                  MI.getOperand(1).getReg(), MI.getOperand(1).isKill());
    MI.eraseFromParent();
    return true;
  case Z80::ADD16rr: {
    Register Dst = MI.getOperand(0).getReg();
    Register Src = MI.getOperand(2).getReg();
    MI.setDesc(get(Z80::ADD16ao));
    if (Dst != Z80::DE && Dst != Z80::BC)
      break;
    bool KeepH = !isUndefLane(MBB, MI, Z80::H, TRI);
    bool KeepL = !isUndefLane(MBB, MI, Z80::L, TRI);
    if (Dst == Z80::DE) {
      auto Exchange = [&](MachineBasicBlock::iterator Where, bool Restore) {
        auto Ex = BuildMI(MBB, Where, DL, get(Z80::EX16DE));
        Register Saved = Restore ? Z80::DE : Z80::HL;
        markUseUndef(*Ex, Saved, TRI);
        if (KeepH)
          Ex.addReg(Restore ? Z80::D : Z80::H, RegState::Implicit);
        if (KeepL)
          Ex.addReg(Restore ? Z80::E : Z80::L, RegState::Implicit);
      };
      Exchange(MI, false);
      Exchange(Next, true);
      if (Src == Z80::DE) {
        MI.setDesc(get(Z80::ADD16aa));
        MI.removeOperand(2);
      }
    } else {
      auto Push = BuildMI(MBB, MI, DL, get(Z80::PUSH16r))
                      .addReg(Z80::HL, RegState::Undef);
      if (KeepH)
        Push.addReg(Z80::H, RegState::Implicit);
      if (KeepL)
        Push.addReg(Z80::L, RegState::Implicit);
      applySPAdjust(*Push);
      copyPhysReg(MBB, MI, DL, Z80::HL, Z80::BC);
      copyPhysReg(MBB, Next, DL, Z80::BC, Z80::HL);
      applySPAdjust(*BuildMI(MBB, Next, DL, get(Z80::POP16r), Z80::HL));
    }
    MI.getOperand(0).setReg(Z80::HL);
    MI.getOperand(0).setIsDead(false);
    MI.getOperand(1).setReg(Z80::HL);
    break;
  }
  case Z80::RCF:
    MI.setDesc(get(Z80::OR8aa));
    MIB.addReg(Z80::A, RegState::Implicit | RegState::Undef);
    break;
  case Z80::LD8r0:
    if (MI.getOperand(0).getReg() == Z80::A &&
        MI.definesRegister(Z80::F, &TRI)) {
      MI.setDesc(get(Z80::XOR8ar));
      MI.getOperand(0).setIsUse();
      MI.getOperand(0).setIsUndef();
      MIB.addReg(Z80::A, RegState::ImplicitDefine);
    } else {
      MI.setDesc(get(Z80::LD8ri));
      if (MachineOperand *MO = MI.findRegisterDefOperand(Z80::F, &TRI))
        MO->ChangeToImmediate(0);
      MI.addOperand(MachineOperand::CreateImm(0));
    }
    break;
  case Z80::LD24r0:
  case Z80::LD24r_1:
    if (MI.getOperand(0).getReg() == Z80::UHL &&
        MI.definesRegister(Z80::F, &TRI)) {
      if (Opc == Z80::LD24r0)
        expandPostRAPseudo(*BuildMI(MBB, MI, DL, get(Z80::RCF)));
      else
        BuildMI(MBB, MI, DL, get(Z80::SCF));
      MI.setDesc(get(Z80::SBC24aa));
      MI.getOperand(0).setImplicit();
      MIB.addReg(Z80::UHL, RegState::Implicit | RegState::Undef)
          .addReg(Z80::F, RegState::Implicit);
    } else {
      MI.setDesc(get(Z80::LD24ri));
      if (MachineOperand *MO = MI.findRegisterDefOperand(Z80::F, &TRI))
        MO->ChangeToImmediate(Opc == Z80::LD24r0 ? 0 : -1);
      MI.addOperand(
          MachineOperand::CreateImm(Opc == Z80::LD24r0 ? 0 : -1));
    }
    break;
  case Z80::Cmp16ao:
  case Z80::Cmp24ao: {
    MCRegister Reg = Opc == Z80::Cmp24ao ? Z80::UHL : Z80::HL;
    if (MBB.computeRegisterLiveness(&TRI, Reg, Next) !=
        MachineBasicBlock::LQR_Dead) {
      BuildMI(MBB, Next, DL,
              get(Opc == Z80::Cmp24ao ? Z80::ADD24ao : Z80::ADD16ao), Reg)
          .addReg(Reg).add(MI.getOperand(0));
      MI.getOperand(0).setIsKill(false);
    }
    MIB.addReg(Reg, RegState::ImplicitDefine);
    LLVM_FALLTHROUGH;
  }
  case Z80::Sub16ao:
  case Z80::Sub24ao:
    expandPostRAPseudo(*BuildMI(MBB, MI, DL, get(Z80::RCF)));
    MI.setDesc(get(Opc == Z80::Cmp24ao || Opc == Z80::Sub24ao ? Z80::SBC24ao
                                                              : Z80::SBC16ao));
    MIB.addReg(Z80::F, RegState::Implicit);
    break;
  case Z80::Cmp16a0:
  case Z80::Cmp24a0: {
    MCRegister Reg = Opc == Z80::Cmp24a0 ? Z80::UHL : Z80::HL;
    if (Opc == Z80::Cmp16a0) {
      // For 16-bit: LD A, H; OR A, L
      MCRegister HLReg = Reg;
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), Z80::A)
          .addReg(RI.getSubReg(HLReg, Z80::sub_high));
      MI.setDesc(get(Z80::OR8ar));
      MIB.addReg(RI.getSubReg(HLReg, Z80::sub_low))
          .addReg(Z80::A, RegState::ImplicitDefine)
          .addReg(Z80::F, RegState::ImplicitDefine);
    } else {
      // For 24-bit, fall back to original method for now
      // TODO: Implement efficient 24-bit zero check
      MCRegister UndefReg = Z80::UBC;
      BuildMI(MBB, MI, DL, get(Z80::ADD24ao), Reg)
          .addReg(Reg).addReg(UndefReg, RegState::Undef);
      expandPostRAPseudo(*BuildMI(MBB, MI, DL, get(Z80::RCF)));
      MI.setDesc(get(Z80::SBC24ao));
      MIB.addReg(UndefReg, RegState::Undef).addReg(Reg, RegState::ImplicitDefine)
          .addReg(Z80::F, RegState::Implicit);
    }
    break;
  }
  case Z80::BANK_LD8A_POST16:
    if (Z80::ALT16RegClass.contains(MI.getOperand(1).getReg()))
      return false;
    [[fallthrough]];
  case Z80::LD8_POST16:
  case Z80::LD8A_POST16: {
    Register Value = MI.getOperand(0).getReg();
    Register Ptr = MI.getOperand(1).getReg();
    auto *Load = BuildMI(MBB, MI, DL,
                         get(Value == Z80::A ? Z80::LD8ap : Z80::LD8rp), Value)
                     .addReg(Ptr)
                     .cloneMemRefs(MI)
                     .getInstr();
    BuildMI(MBB, MI, DL, get(Z80::INC16r), Ptr).addReg(Ptr);
    MI.eraseFromParent();
    if (Load->getOpcode() == Z80::LD8rp)
      expandPostRAPseudo(*Load);
    return true;
  }
  case Z80::LD8ro:
  case Z80::LD8rp: {
    MachineOperand &DstOp = MI.getOperand(0);
    if (Z80::I8RegClass.contains(DstOp.getReg())) {
      bool emitPushPop = isLive(Z80::A, MI) || isLive(Z80::F, MI);

      if (emitPushPop) {
        markUseUndef(applySPAdjust(*BuildMI(MBB, MI, DL,
                                            get(Is24Bit ? Z80::PUSH24AF
                                                        : Z80::PUSH16AF))),
                      Z80::AF, TRI);
      }
      copyPhysReg(MBB, Next, DL, DstOp.getReg(), Z80::A, true);
      DstOp.setReg(Z80::A);
      if (emitPushPop)
        applySPAdjust(
            *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    }
    MI.setDesc(get(Opc == Z80::LD8ro ? Z80::LD8go : Z80::LD8gp));
    break;
  }
  case Z80::LD88rp:
  case Z80::LD88ro: {
    assert(!Subtarget.has16BitEZ80Ops() &&
           "LD88rp/LD88ro should not be used on the ez80 in 16-bit mode");
    MachineOperand &DstOp = MI.getOperand(0);
    MCRegister OrigReg = DstOp.getReg();
    MCRegister Reg = OrigReg;
    const MachineOperand &AddrOp = MI.getOperand(1);
    MCRegister AddrReg = AddrOp.getReg();
    unsigned LowOpc = Opc == Z80::LD88rp ? Z80::LD8rp : Z80::LD8ro;
    unsigned HighOpc =
        RI.isSubRegisterEq(Z80::UHL, AddrReg) ? Z80::LD8rp : Z80::LD8ro;
    bool Index = Z80::I16RegClass.contains(Reg);
    if (Index)
      Reg = Z80::HL;
    bool Overlap = RI.isSubRegisterEq(AddrReg, Reg);
    if (Overlap)
      Reg = Z80::DE;
    MCRegister ScratchReg =
        Is24Bit
            ? TRI.getMatchingSuperReg(Reg, Z80::sub_short, &Z80::R24RegClass)
            : Reg;
    bool SaveScratch = (Index || Overlap) &&
                       (Is24Bit || isLive(ScratchReg, MI));
    if (SaveScratch) {
      auto Save = BuildMI(MBB, MI, DL,
                          get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
                      .addReg(ScratchReg, RegState::Undef);
      // The stack carries the incoming scratch value across byte loads. Keep
      // its defined, live lanes visible so later liveness consumers preserve
      // the value restored by EX (SP) or POP.
      for (unsigned Sub : {Z80::sub_low, Z80::sub_high, Z80::sub_upper})
        if (MCRegister Lane = TRI.getSubReg(ScratchReg, Sub))
          if (!isUndefLane(MBB, MI, Lane, TRI) && isLive(Lane, MI))
            Save.addReg(Lane, RegState::Implicit);
      applySPAdjust(*Save);
    }
    MI.setDesc(get(HighOpc));
    DstOp.setReg(TRI.getSubReg(Reg, Z80::sub_high));
    if (LowOpc != HighOpc) {
      assert(LowOpc == Z80::LD8rp && HighOpc == Z80::LD8ro &&
             "Can't offset low only");
      MIB.addImm(1);
    }
    MIB = BuildMI(MBB, MI, DL, get(LowOpc), TRI.getSubReg(Reg, Z80::sub_low))
              .addReg(AddrReg);
    if (HighOpc == Z80::LD8rp) {
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::INC24r : Z80::INC16r), AddrReg)
          .addReg(AddrReg);
      if (!AddrOp.isKill())
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::DEC24r : Z80::DEC16r),
                AddrReg).addReg(AddrReg);
    } else if (LowOpc == Z80::LD8ro) {
      MachineOperand &OffsetMO = MI.getOperand(2);
      MIB.add(OffsetMO);
      OffsetMO.setImm(OffsetMO.getImm() + 1);
      assert(isInt<8>(OffsetMO.getImm()) && "LD88 can't have maximum offset.");
    }
    if (Index) {
      if (SaveScratch && Reg == Z80::HL)
        // Restore scratch register and prepare to set original register below
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa),
                ScratchReg).addReg(ScratchReg);
      else
        copyPhysReg(MBB, Next, DL, OrigReg, Reg);
    } else if (Overlap)
      copyPhysReg(MBB, Next, DL, OrigReg, Reg, true);
    if (SaveScratch)
      applySPAdjust(*BuildMI(
          MBB, Next, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r),
          Index && Reg == Z80::HL
              ? Is24Bit ? TRI.getMatchingSuperReg(OrigReg, Z80::sub_short,
                                                  &Z80::R24RegClass)
                        : OrigReg
              : ScratchReg));
    splitWordMemRefs(*MIB, MI);
    expandPostRAPseudo(*MIB);
    expandPostRAPseudo(MI);
    break;
  }
  case Z80::LD8or:
  case Z80::LD8pr: {
    MachineOperand &SrcOp = MI.getOperand(MI.getNumExplicitOperands() - 1);
    if (Z80::I8RegClass.contains(SrcOp.getReg())) {
      bool emitPushPop = isLive(Z80::A, MI) || isLive(Z80::F, MI);
      if (emitPushPop) {
        markUseUndef(applySPAdjust(*BuildMI(MBB, MI, DL,
                                            get(Is24Bit ? Z80::PUSH24AF
                                                        : Z80::PUSH16AF))),
                      Z80::AF, TRI);
      }
      copyPhysReg(MBB, MI, DL, Z80::A, SrcOp.getReg(), SrcOp.isKill());
      SrcOp.setReg(Z80::A);
      SrcOp.setIsKill();
      if (emitPushPop) {
        MachineInstrBuilder PopMIB =
            BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF));
        applySPAdjust(*PopMIB);
      }
    }
    MI.setDesc(get(Opc == Z80::LD8or ? Z80::LD8og : Z80::LD8pg));
    break;
  }
  case Z80::LD88pr:
  case Z80::LD88or: {
    assert(!Subtarget.has16BitEZ80Ops() &&
           "LD88pr/LD88or should not be used on the ez80 in 16-bit mode");
    const MachineOperand &AddrOp = MI.getOperand(0);
    MCRegister AddrReg = AddrOp.getReg();
    MachineOperand &SrcOp = MI.getOperand(MI.getNumExplicitOperands() - 1);
    MCRegister OrigReg = SrcOp.getReg();
    // A spilled pair may have only one defined byte. Mark undefined lanes
    // explicitly when expanding a valid pair use into separate byte uses.
    auto UndefLane = [&](MCRegister R) { return isUndefLane(MBB, MI, R, TRI); };
    bool UndefLow = UndefLane(TRI.getSubReg(OrigReg, Z80::sub_low));
    bool UndefHigh = UndefLane(TRI.getSubReg(OrigReg, Z80::sub_high));
    if (Opc == Z80::LD88pr &&
        (Z80::O16RegClass.contains(AddrReg) ||
         Z80::O24RegClass.contains(AddrReg))) {
      bool SaveA = isLive(Z80::A, MI);
      if (SaveA) {
        auto &Save = applySPAdjust(
            *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
        markUseUndef(Save, Z80::AF, TRI);
        MachineInstrBuilder(MF, &Save).addReg(Z80::A, RegState::Implicit);
        if (isLive(Z80::F, MI))
          MachineInstrBuilder(MF, &Save).addReg(Z80::F, RegState::Implicit);
      }
      MCRegister Source = OrigReg;
      bool IndexSource = Z80::I16RegClass.contains(Source);
      MCRegister Scratch = Is24Bit ? Z80::UHL : Z80::HL;
      bool SaveHL = IndexSource && isLive(Scratch, MI);
      if (SaveHL)
        applySPAdjust(*BuildMI(MBB, MI, DL,
                              get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
                           .addReg(Scratch));
      if (IndexSource) {
        copyPhysReg(MBB, MI, DL, Z80::HL, Source);
        Source = Z80::HL;
      }
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), Z80::A)
          .addReg(TRI.getSubReg(Source, Z80::sub_low),
                  getUndefRegState(UndefLow));
      auto Low = BuildMI(MBB, MI, DL, get(Z80::LD8pa))
                     .addReg(AddrReg).addReg(Z80::A);
      // Source may alias AddrReg, whose increment can change the high byte.
      BuildMI(MBB, MI, DL, get(Z80::LD8gg), Z80::A)
          .addReg(TRI.getSubReg(Source, Z80::sub_high),
                  getUndefRegState(UndefHigh));
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::INC24r : Z80::INC16r), AddrReg)
          .addReg(AddrReg);
      bool Restore = !AddrOp.isKill() ||
                     (TRI.regsOverlap(OrigReg, AddrReg) && !SrcOp.isKill());
      MI.setDesc(get(Z80::LD8pa));
      if (Restore)
        MI.getOperand(0).setIsKill(false);
      SrcOp.setReg(Z80::A);
      SrcOp.setIsKill(false);
      SrcOp.setIsUndef(false);
      splitWordMemRefs(*Low, MI);
      if (Restore)
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::DEC24r : Z80::DEC16r), AddrReg)
            .addReg(AddrReg);
      if (SaveHL)
        applySPAdjust(*BuildMI(MBB, Next, DL,
                              get(Is24Bit ? Z80::POP24r : Z80::POP16r), Scratch));
      if (SaveA)
        applySPAdjust(*BuildMI(MBB, Next, DL,
                              get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
      break;
    }
    MCRegister Reg = OrigReg;
    unsigned LowOpc = Opc == Z80::LD88pr ? Z80::LD8pr : Z80::LD8or;
    unsigned HighOpc =
        RI.isSubRegisterEq(Z80::UHL, AddrReg) ? Z80::LD8pr : Z80::LD8or;
    bool Index = Z80::I16RegClass.contains(Reg);
    if (Index)
      Reg = Z80::HL;
    bool Overlap = RI.isSubRegisterEq(AddrReg, Reg);
    if (Overlap && Index) {
      // Just use DE instead, so there's no overlap to worry about.
      Reg = Z80::DE;
      Overlap = false;
      assert(!RI.isSubRegisterEq(AddrReg, Reg) && "Shouldn't overlap");
    }
    assert((!Overlap || HighOpc == Z80::LD8pr) &&
           "If we are overlapping, then high shouldn't be offset");
    MCRegister ScratchReg =
        Is24Bit
            ? TRI.getMatchingSuperReg(Reg, Z80::sub_short, &Z80::R24RegClass)
            : Reg;
    MCRegister OrigHighReg = TRI.getSubReg(Reg, Z80::sub_high);
    MCRegister HighReg = OrigHighReg;
    bool SavedScratchOnStack = false;
    bool SaveScratch = Index && (Is24Bit || isLive(ScratchReg, MI));
    if (Index && !SaveScratch) {
      // The primary scratch pair is dead, so it can hold the index value
      // without preservation. Index reloads use the same liveness rule.
      copyPhysReg(MBB, MI, DL, Reg, OrigReg);
    } else if (Index) {
      MCRegister OrigSuperReg =
          TRI.getMatchingSuperReg(OrigReg, Z80::sub_short, &Z80::R24RegClass);
      // Save scratch register or prepare to set scratch register
      MCRegister SavedReg = UseLEA || Reg == Z80::DE ? ScratchReg
                            : Is24Bit              ? OrigSuperReg
                                                   : OrigReg;
      applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24r : Z80::PUSH16r))
               .addReg(SavedReg,
                       SavedReg == ScratchReg && !isLive(ScratchReg, MI)
                           ? RegState::Undef
                           : RegState::NoFlags));
      if (UseLEA)
        BuildMI(MBB, MI, DL, get(Z80::LEA24ro), ScratchReg)
            .addReg(OrigSuperReg).addImm(0);
      else if (Reg == Z80::HL) {
        // A dead scratch value may be undefined on entry to this block. Its
        // saved stack bytes are only read back to restore that dead value.
        bool PreserveLow = !Is24Bit && !UndefLane(Z80::L) && isLive(Z80::L, MI);
        bool PreserveHigh =
            !Is24Bit && !UndefLane(Z80::H) && isLive(Z80::H, MI);
        auto Exchange =
            BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa),
                    ScratchReg)
                .addReg(ScratchReg, Is24Bit && isLive(ScratchReg, MI)
                                        ? RegState::NoFlags
                                        : RegState::Undef);
        if (!Is24Bit)
          // A later partially defined pair spill can look like a use of the
          // incoming scratch even when that lane has no incoming definition.
          // Preserve only the defined, live byte inputs of the exchange.
          for (auto Lane : {std::pair{Z80::L, PreserveLow},
                            std::pair{Z80::H, PreserveHigh}})
            if (Lane.second)
              Exchange.addReg(Lane.first, RegState::Implicit);
        SavedScratchOnStack = true;
      } else
        copyPhysReg(MBB, MI, DL, Reg, OrigReg);
    } else if (Overlap) {
      MachineInstr &PushAF = applySPAdjust(
          *BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::PUSH24AF : Z80::PUSH16AF)));
      markUseUndef(PushAF, Z80::AF, TRI);
      HighReg = Z80::A;
    }
    MI.setDesc(get(HighOpc));
    SrcOp.setReg(TRI.getSubReg(Reg, Z80::sub_high));
    if (LowOpc != HighOpc) {
      assert(LowOpc == Z80::LD8pr && HighOpc == Z80::LD8or &&
             "Can't offset low only");
      SrcOp.ChangeToImmediate(1);
      MIB.addReg(HighReg);
    } else
      SrcOp.setReg(HighReg);
    MI.getOperand(MI.getNumExplicitOperands() - 1).setIsUndef(UndefHigh);
    MIB = BuildMI(MBB, MI, DL, get(LowOpc)).addReg(AddrReg);
    if (HighOpc == Z80::LD8pr) {
      if (Overlap) {
        assert(!Index && "Should have changed to DE above");
        // Save high reg in A so it isn't clobbered by the inc below
        copyPhysReg(MBB, MI, DL, HighReg, OrigHighReg, false);
      }
      BuildMI(MBB, MI, DL, get(Is24Bit ? Z80::INC24r : Z80::INC16r), AddrReg)
          .addReg(AddrReg);
      if (!AddrOp.isKill())
        BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::DEC24r : Z80::DEC16r),
                AddrReg).addReg(AddrReg);
    } else if (LowOpc == Z80::LD8or) {
      MachineOperand &OffsetMO = MI.getOperand(1);
      MIB.add(OffsetMO);
      OffsetMO.setImm(OffsetMO.getImm() + 1);
      assert(isInt<8>(OffsetMO.getImm()) && "LD88 can't have maximum offset.");
    }
    MIB.addReg(TRI.getSubReg(Reg, Z80::sub_low),
               UndefLow ? RegState::Undef : RegState::NoFlags);
    if (SavedScratchOnStack) {
      // Swap back the saved value and drop the temporary stack entry.
      BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::EX24sa : Z80::EX16sa),
              ScratchReg)
          .addReg(ScratchReg, RegState::Undef);
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::INC24s : Z80::INC16s)));
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::INC24s : Z80::INC16s)));
    } else if (SaveScratch)
      applySPAdjust(*BuildMI(
          MBB, Next, DL, get(Is24Bit ? Z80::POP24r : Z80::POP16r), ScratchReg));
    else if (Overlap)
      applySPAdjust(
          *BuildMI(MBB, Next, DL, get(Is24Bit ? Z80::POP24AF : Z80::POP16AF)));
    splitWordMemRefs(*MIB, MI);
    expandPostRAPseudo(*MIB);
    expandPostRAPseudo(MI);
    break;
  }
  case Z80::LD16rm:
    expandLoadStoreWord(&Z80::A16RegClass, Z80::LD16am,
                        &Z80::O16RegClass, Z80::LD16gm, MI, 0);
    break;
  case Z80::LD24rm:
    expandLoadStoreWord(&Z80::A24RegClass, Z80::LD24am,
                        &Z80::O24RegClass, Z80::LD24gm, MI, 0);
    break;
  case Z80::LD16mr:
    expandLoadStoreWord(&Z80::A16RegClass, Z80::LD16ma,
                        &Z80::O16RegClass, Z80::LD16mg, MI, 1);
    break;
  case Z80::LD24mr:
    expandLoadStoreWord(&Z80::A24RegClass, Z80::LD24ma,
                        &Z80::O24RegClass, Z80::LD24mg, MI, 1);
    break;
  case Z80::CALL16r:
  case Z80::CALL24r: {
    Register TargetReg = MI.getOperand(0).getReg();
    bool KillTarget = MI.getOperand(0).isKill();
    const char *Symbol;
    switch (TargetReg) {
    default: llvm_unreachable("Unexpected indcall register");
    case Z80::HL: case Z80::UHL: Symbol = "_indcallhl"; break;
    case Z80::IX: case Z80::UIX: Symbol = "_indcallix"; break;
    case Z80::IY: case Z80::UIY: Symbol = "_indcall"; break;
    }
    MI.setDesc(get(Opc == Z80::CALL24r ? Z80::CALL24 : Z80::CALL16));
    MI.getOperand(0).ChangeToES(Symbol);
    // The helper jumps through the original destination register. Keep that
    // input live after replacing the explicit operand with the helper name.
    MachineInstrBuilder(MF, &MI).addReg(
        TargetReg, RegState::Implicit | getKillRegState(KillTarget));
    break;
  }
  case Z80::EI_RETI:
    BuildMI(MBB, MI, DL, get(Z80::EI));
    MI.setDesc(get(Is24Bit ? Z80::RETI24 : Z80::RETI16));
    MI.addImplicitDefUseOperands(MF);
    break;
  case Z80::TCRETURN16:
    MI.setDesc(get(Z80::JP16));
    break;
  case Z80::TCRETURN24:
    MI.setDesc(get(Z80::JP24));
    break;
  case Z80::TCRETURN16r:
    MI.setDesc(get(Z80::JP16r));
    break;
  case Z80::TCRETURN24r:
    MI.setDesc(get(Z80::JP24r));
    break;
  case TargetOpcode::INSERT_SUBREG:
    copyPhysReg(MBB, MI, DL, MI.getOperand(0).getReg(),
                MI.getOperand(1).getReg(), MI.getOperand(1).isKill());
    copyPhysReg(
        MBB, MI, DL,
        TRI.getSubReg(MI.getOperand(0).getReg(), MI.getOperand(3).getImm()),
        MI.getOperand(2).getReg(), MI.getOperand(2).isKill());
    MI.eraseFromParent();
    return true;
  case TargetOpcode::EXTRACT_SUBREG:
    copyPhysReg(
        MBB, MI, DL, MI.getOperand(0).getReg(),
        TRI.getSubReg(MI.getOperand(1).getReg(), MI.getOperand(2).getImm()),
        MI.getOperand(1).isKill());
    MI.eraseFromParent();
    return true;
  }
  LLVM_DEBUG(MI.dump());
  return true;
}

bool Z80InstrInfo::analyzeCompare(const MachineInstr &MI, Register &SrcReg,
                                  Register &SrcReg2, int64_t &CmpMask,
                                  int64_t &CmpValue) const {
  switch (MI.getOpcode()) {
  default: return false;
  case Z80::BIT8gb:
    if (MI.getOperand(1).getImm() != 7)
      return false;
    SrcReg = MI.getOperand(0).getReg();
    SrcReg2 = Register();
    CmpMask = 0x80;
    CmpValue = 0;
    break;
  case Z80::OR8aa:
    SrcReg = Z80::A;
    SrcReg2 = Register();
    CmpMask = ~0;
    CmpValue = 0;
    break;
  case Z80::OR8ar:
  case Z80::TST8ag:
    SrcReg = Z80::A;
    SrcReg2 = MI.getOperand(0).getReg();
    CmpMask = ~0;
    CmpValue = 0;
    break;
  case Z80::CP8ai:
  case Z80::SUB8ai:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = ~0;
    CmpValue = MI.getOperand(0).getImm();
    break;
  case Z80::TST8ai:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = MI.getOperand(0).getImm();
    CmpValue = 0;
    break;
  case Z80::CP8ar:
  case Z80::SUB8ar:
    SrcReg = Z80::A;
    SrcReg2 = MI.getOperand(0).getReg();
    CmpMask = 0;
    CmpValue = 0;
    break;
  case Z80::CP8ap:
  case Z80::CP8ao:
  case Z80::SUB8ap:
  case Z80::SUB8ao:
    SrcReg = Z80::A;
    SrcReg2 = 0;
    CmpMask = 0;
    CmpValue = 0;
    break;
  }
  MachineBasicBlock::const_reverse_iterator I = MI, E = MI.getParent()->rend();
  while (++I != E && I->isFullCopy())
    for (Register *Reg : {&SrcReg, &SrcReg2})
      if (Reg->isPhysical() && *Reg == I->getOperand(0).getReg())
        *Reg = I->getOperand(1).getReg();
  if (MI.getOpcode() == Z80::OR8ar || MI.getOpcode() == Z80::TST8ag) {
    // A self-test compares one value with zero. An OR or AND of distinct
    // values cannot reuse either operand's flags, even when A is implicit.
    if (SrcReg != SrcReg2)
      return false;
    SrcReg2 = Register();
  }
  return true;
}

/// Return whether OI produces the flags required by FI. SrcReg2 and ImmValue
/// describe the comparison's register and immediate inputs, respectively.
inline static bool isRedundantFlagInstr(MachineInstr &FI, Register SrcReg,
                                        Register SrcReg2, int ImmMask,
                                        int ImmValue, MachineInstr &OI) {
  if (ImmMask == ~0)
    return (FI.getOpcode() == Z80::CP8ai && OI.getOpcode() == Z80::SUB8ai) &&
           OI.getOperand(1).getImm() == ImmValue;
  return (FI.getOpcode() == Z80::CP8ar && OI.getOpcode() == Z80::SUB8ar) &&
         OI.getOperand(1).getReg() == SrcReg2;
}

/// Check whether the instruction sets the sign and zero flag based on its
/// result.
inline static bool isSZSettingInstr(MachineInstr &MI) {
  switch (MI.getOpcode()) {
  default: return false;
  case Z80::INC8r:   case Z80::INC8p:   case Z80::INC8o:
  case Z80::DEC8r:   case Z80::DEC8p:   case Z80::DEC8o:
  case Z80::ADD8ar:  case Z80::ADD8ai:  case Z80::ADD8ap:  case Z80::ADD8ao:
  case Z80::ADC8ar:  case Z80::ADC8ai:  case Z80::ADC8ap:  case Z80::ADC8ao:
  case Z80::SUB8ar:  case Z80::SUB8ai:  case Z80::SUB8ap:  case Z80::SUB8ao:
  case Z80::SBC8aa:
  case Z80::SBC8ar:  case Z80::SBC8ai:  case Z80::SBC8ap:  case Z80::SBC8ao:
  case Z80::AND8ar:  case Z80::AND8ai:  case Z80::AND8ap:  case Z80::AND8ao:
  case Z80::XOR8ar:  case Z80::XOR8ai:  case Z80::XOR8ap:  case Z80::XOR8ao:
  case Z80:: OR8ar:  case Z80:: OR8ai:  case Z80:: OR8ap:  case Z80:: OR8ao:
  case Z80::TST8ag:  case Z80::TST8ai:  case Z80::TST8ap:
  case Z80::NEG:     case Z80::Sub16ao: case Z80::Sub24ao:
  case Z80::ADD16aa: case Z80::ADD16ao: case Z80::ADD16as:
  case Z80::SBC16aa: case Z80::SBC16ao: case Z80::SBC16as:
  case Z80::ADC16aa: case Z80::ADC16ao: case Z80::ADC16as:
  case Z80::ADD24aa: case Z80::ADD24ao: case Z80::ADD24as:
  case Z80::SBC24aa: case Z80::SBC24ao: case Z80::SBC24as:
  case Z80::ADC24aa: case Z80::ADC24ao: case Z80::ADC24as:
  case Z80::RLC8g:   case Z80::RLC8p:   case Z80::RLC8o:
  case Z80::RRC8g:   case Z80::RRC8p:   case Z80::RRC8o:
  case Z80:: RL8g:   case Z80:: RL8p:   case Z80:: RL8o:
  case Z80:: RR8g:   case Z80:: RR8p:   case Z80:: RR8o:
  case Z80::SLA8g:   case Z80::SLA8p:   case Z80::SLA8o:
  case Z80::SRA8g:   case Z80::SRA8p:   case Z80::SRA8o:
  case Z80::SRL8g:   case Z80::SRL8p:   case Z80::SRL8o:
    return true;
  }
}

inline static bool isMatchingRMW(MachineInstr &LoadMI,
                                 MachineInstr &RMWMI) {
  // Ordinary memory can reuse the update's result flags. Ordered accesses
  // can observe externally changed memory between the update and reload.
  if (LoadMI.hasOrderedMemoryRef() || RMWMI.hasOrderedMemoryRef())
    return false;
  switch (LoadMI.getOpcode()) {
  default: return false;
  case Z80::LD8rp:
  case Z80::LD8gp:
    switch (RMWMI.getOpcode()) {
    default: return false;
    case Z80::INC8p:
    case Z80::DEC8p:
    case Z80::RLC8p:
    case Z80::RRC8p:
    case Z80:: RL8p:
    case Z80:: RR8p:
    case Z80::SLA8p:
    case Z80::SRA8p:
    case Z80::SRL8p:
      return LoadMI.getOperand(1).isIdenticalTo(RMWMI.getOperand(0));
    }
  case Z80::LD8ro:
  case Z80::LD8go:
    switch (RMWMI.getOpcode()) {
    default: return false;
    case Z80::INC8o:
    case Z80::DEC8o:
    case Z80::RLC8o:
    case Z80::RRC8o:
    case Z80:: RL8o:
    case Z80:: RR8o:
    case Z80::SLA8o:
    case Z80::SRA8o:
    case Z80::SRL8o:
      return LoadMI.getOperand(1).isIdenticalTo(RMWMI.getOperand(0)) &&
             LoadMI.getOperand(2).isIdenticalTo(RMWMI.getOperand(1));
    }
  }
}

bool Z80InstrInfo::optimizeCompareInstr(MachineInstr &CmpInstr, Register SrcReg,
                                        Register SrcReg2, int64_t CmpMask,
                                        int64_t CmpValue,
                                        const MachineRegisterInfo *MRI) const {
  // If we are comparing against zero, check whether we can use MI to update F.
  const TargetRegisterInfo &TRI = getRegisterInfo();
  bool SignTest = CmpInstr.getOpcode() == Z80::BIT8gb;
  bool UseResultFlags = SignTest || (CmpMask == ~0 && !CmpValue);

  // Check whether we can replace SUB with CP.
  unsigned CpOpc;
  switch (CmpInstr.getOpcode()) {
  default: CpOpc = 0; break;
  case Z80::SUB8ai: CpOpc = UseResultFlags ? Z80::OR8ar : Z80::CP8ai; break;
  case Z80::SUB8ar: CpOpc = Z80::CP8ar; break;
  case Z80::SUB8ap: CpOpc = Z80::CP8ap; break;
  case Z80::SUB8ao: CpOpc = Z80::CP8ao; break;
  }
  if (CpOpc) {
    int DeadDef =
        CmpInstr.findRegisterDefOperandIdx(Z80::A, &TRI, /*isDead*/true);
    if (DeadDef == -1)
      return false;
    // There is no use of the destination register, so we replace SUB with CP.
    CmpInstr.setDesc(get(CpOpc));
    if (CpOpc == Z80::OR8ar)
      CmpInstr.getOperand(0).ChangeToRegister(Z80::A, false);
    else
      CmpInstr.removeOperand(DeadDef);
  }

  // Follow copies to the instruction that produced the compared value.
  MachineInstr *MI = nullptr;
  MachineInstr *Use = &CmpInstr;
  Register LookthroughReg = SrcReg;
  unsigned Budget = 64;
  while (Budget) {
    --Budget;
    if (LookthroughReg.isVirtual()) {
      MI = MRI->getUniqueVRegDef(LookthroughReg);
    } else if (UseResultFlags && LookthroughReg == Z80::A) {
      // Accumulator ALU instructions define A implicitly. The virtual result
      // is a following COPY, so find A's reaching definition at that copy.
      MI = nullptr;
      auto I = Use->getIterator();
      while (I != Use->getParent()->begin() && Budget) {
        --Budget;
        auto &Previous = *--I;
        if (Previous.modifiesRegister(Z80::A, &TRI)) {
          MI = &Previous;
          break;
        }
      }
    } else {
      break;
    }
    if (!MI || !MI->isFullCopy())
      break;
    Use = MI;
    LookthroughReg = MI->getOperand(1).getReg();
  }
  if (!MI) return false;

  MachineBasicBlock::iterator I = CmpInstr, Def = MI;
  if (Def != MI->getParent()->begin()) {
    auto PrevII = std::prev(Def);
    if (isMatchingRMW(*MI, *PrevII))
      MI = &*PrevII;
  }

  // If MI is not in the same BB as CmpInstr, do not optimize.
  if (UseResultFlags &&
      (MI->getParent() != CmpInstr.getParent() || !isSZSettingInstr(*MI)))
    return false;

  // We are searching for an earlier instruction, which will be stored in
  // SubInstr, that can make CmpInstr redundant.
  MachineInstr *SubInstr = nullptr;

  // We iterate backwards, starting from the instruction before CmpInstr, and
  // stopping when we reach the definition of a source register or the end of
  // the BB. RI points to the instruction before CmpInstr. If the definition is
  // in this BB, RE points to it, otherwise RE is the beginning of the BB.
  MachineBasicBlock::reverse_iterator RE = CmpInstr.getParent()->rend();
  if (CmpInstr.getParent() == MI->getParent())
    RE = Def.getReverse(); // points to MI
  auto IsByteUpdate = [&](const MachineInstr &I) {
    return (I.getOpcode() == Z80::INC8r || I.getOpcode() == Z80::DEC8r) &&
           !I.isBundled() && I.getNumOperands() == 3 &&
           I.getOperand(0).getReg().isVirtual() &&
           I.getOperand(1).getReg().isVirtual() &&
           I.registerDefIsDead(Z80::F, &TRI);
  };
  MachineInstr *MoveBefore = nullptr;
  for (auto RI = ++I.getReverse(); RI != RE; ++RI) {
    MachineInstr &Instr = *RI;
    // Check whether CmpInstr can be made redundant by the current instruction.
    if (!UseResultFlags && isRedundantFlagInstr(CmpInstr, SrcReg, SrcReg2,
                                                CmpMask, CmpValue, Instr)) {
      SubInstr = &Instr;
      break;
    }

    // Place the tested update last so its flags reach the branch. In SSA
    // only a use of its result can tie the two adjacent updates together.
    if (UseResultFlags && Instr.getPrevNode() == MI && MRI->isSSA() &&
        IsByteUpdate(*MI) && IsByteUpdate(Instr) &&
        MI->getOperand(0).getReg() != Instr.getOperand(1).getReg()) {
      MoveBefore = &Instr;
      continue;
    }
    // If this instruction modifies F, we can't remove CmpInstr.
    if (Instr.modifiesRegister(Z80::F, &TRI) ||
        (SignTest && Instr.killsRegister(Z80::F, &TRI)))
      return false;
  }

  if (!UseResultFlags && !SubInstr)
    return false;

  // Scan forward from the instruction after CmpInstr for uses of F.
  // It is safe to remove CmpInstr if F is redefined or killed.
  // If we are at the end of the BB, we need to check whether F is live-out.
  SmallVector<MachineOperand *, 2> SignBranches;
  bool IsSafe = false;
  MachineBasicBlock::iterator E = CmpInstr.getParent()->end();
  for (++I; I != E; ++I) {
    MachineInstr &Instr = *I;
    bool ModifiesFlags = Instr.modifiesRegister(Z80::F, &TRI);
    bool UsesFlags = Instr.readsRegister(Z80::F, &TRI);
    if (ModifiesFlags && !UsesFlags) {
      IsSafe = true;
      break;
    }
    if (!ModifiesFlags && !UsesFlags)
      continue;
    if (UseResultFlags) {
      Z80::CondCode OldCC;
      switch (Instr.getOpcode()) {
      default:
        OldCC = Z80::COND_INVALID;
        break;
      case Z80::JQCC:
        OldCC = Z80::CondCode(Instr.getOperand(1).getImm());
        break;
      case Z80::ADC8ar: case Z80::ADC8ai: case Z80::ADC8ap: case Z80::ADC8ao:
      case Z80::SBC8aa:
      case Z80::SBC8ar: case Z80::SBC8ai: case Z80::SBC8ap: case Z80::SBC8ao:
      case Z80::SBC16ao:case Z80::ADC16ao:
        OldCC = Z80::COND_C;
        break;
      }
      switch (OldCC) {
      default: return false;
      case Z80::COND_NZ: case Z80::COND_Z:
        if (SignTest)
          SignBranches.push_back(&Instr.getOperand(1));
        break;
      case Z80::COND_P: case Z80::COND_M:
        if (SignTest)
          return false;
        break;
      }
    }
    if (ModifiesFlags || Instr.killsRegister(Z80::F, &TRI)) {
      // It is safe to remove CmpInstr if F is updated again or killed.
      IsSafe = true;
      break;
    }
  }
  if (UseResultFlags && !IsSafe) {
    MachineBasicBlock *MBB = CmpInstr.getParent();
    for (MachineBasicBlock *Successor : MBB->successors())
      if (Successor->isLiveIn(Z80::F))
        return false;
  }

  if (MoveBefore) {
    MI->getParent()->splice(MI, MI->getParent(), MoveBefore);
    if (MoveBefore->getOperand(1).getReg() == MI->getOperand(1).getReg())
      MoveBefore->getOperand(1).setIsKill(false);
  }

  // The instruction to be updated is either Sub or MI.
  if (UseResultFlags)
    SubInstr = MI;

  // Make sure Sub instruction defines F and mark the def live.
  unsigned i = 0, e = SubInstr->getNumOperands();
  for (; i != e; ++i) {
    MachineOperand &MO = SubInstr->getOperand(i);
    if (MO.isReg() && MO.isDef() && MO.getReg() == Z80::F) {
      MO.setIsDead(false);
      break;
    }
  }
  assert(i != e && "Unable to locate a def EFLAGS operand");

  // BIT 7 sets Z when the result is nonnegative. Rewrite all consumers
  // together once the producer's sign flag reaches every branch.
  for (MachineOperand *CC : SignBranches)
    CC->setImm(CC->getImm() == Z80::COND_Z ? Z80::COND_P : Z80::COND_M);
  CmpInstr.eraseFromParent();
  return true;
}

MachineInstr *Z80InstrInfo::optimizeLoadInstr(MachineInstr &MI,
                                              const MachineRegisterInfo *MRI,
                                              Register &FoldAsLoadDefReg,
                                              MachineInstr *&DefMI,
                                              MachineInstr *&CopyMI) const {
  CopyMI = nullptr;
  // Check whether we can move DefMI here.
  DefMI = MRI->getUniqueVRegDef(FoldAsLoadDefReg);
  bool SawStore = false;
  if (!DefMI || DefMI->getParent() != MI.getParent())
    return nullptr;
  bool AdjacentBit =
      MI.getOpcode() == Z80::BIT8gb && DefMI->getOpcode() == Z80::LD8gp &&
      std::next(DefMI->getIterator()) == MI.getIterator() &&
      DefMI->hasOneMemOperand() && !(*DefMI->memoperands_begin())->isAtomic();
  if (!AdjacentBit && !DefMI->isSafeToMove(SawStore))
    return nullptr;

  // This hook also runs after coalescing, when an address register can have
  // several definitions. Folding must use the address value at the load,
  // including its byte lanes, rather than a later definition of that register.
  SmallVector<Register, 2> Inputs;
  for (const auto &MO : DefMI->uses())
    if (MO.isReg() && MO.readsReg())
      Inputs.push_back(MO.getReg());
  unsigned Distance = 0;
  MachineInstr *DelayedStep = nullptr;
  for (auto I = std::next(DefMI->getIterator()); I != MI.getIterator(); ++I) {
    if (I == MI.getParent()->end() || ++Distance > 32 || I->isLoadFoldBarrier())
      return nullptr;
    if (DelayedStep && I->readsRegister(Inputs.front(), &getRegisterInfo()))
      return nullptr;
    if (llvm::any_of(Inputs, [&](Register R) {
          return I->modifiesRegister(R, &getRegisterInfo());
        })) {
      if (DelayedStep || DefMI->getOpcode() != Z80::LD8gp ||
          Inputs.size() != 1 || !Inputs.front().isVirtual() ||
          (I->getOpcode() != Z80::INC16r && I->getOpcode() != Z80::DEC16r) ||
          I->isBundled() || I->getNumOperands() != 2 ||
          I->getOperand(0).getReg() != Inputs.front() ||
          I->getOperand(1).getReg() != Inputs.front() ||
          I->getOperand(0).getSubReg() || I->getOperand(1).getSubReg())
        return nullptr;
      DelayedStep = &*I;
    }
  }
  if (DelayedStep &&
      (MI.isBundled() || MI.readsRegister(Inputs.front(), &getRegisterInfo()) ||
       MI.modifiesRegister(Inputs.front(), &getRegisterInfo())))
    return nullptr;

  // Folding a byte load can extend a scarce address-pair live range in place
  // of one byte. In lookup/mixing loops, keeping several such addresses alive
  // across subsequent loads costs far more in spills than the folded ALU
  // instruction saves. Retain the early load when its address dies there and
  // another memory access separates it from the consumer.
  if (DefMI->getParent() == MI.getParent() &&
      getRegisterInfo().getRegSizeInBits(*MRI->getRegClass(FoldAsLoadDefReg)) ==
          8) {
    bool Dies =
        llvm::any_of(DefMI->explicit_uses(), [&](const MachineOperand &MO) {
          return MO.isReg() && MO.getReg().isVirtual() &&
                 getRegisterInfo().getRegSizeInBits(
                     *MRI->getRegClass(MO.getReg())) > 8 &&
                 llvm::all_of(MRI->use_nodbg_instructions(MO.getReg()),
                              [&](const MachineInstr &Use) {
                                // Two-address rewriting adds a read of the old
                                // value to the address definition. It does not
                                // keep this loaded address live.
                                return &Use == DefMI ||
                                       Use.definesRegister(MO.getReg(),
                                                           &getRegisterInfo());
                              });
        });
    if (Dies) {
      unsigned Distance = 0;
      for (auto I = std::next(DefMI->getIterator()); I != MI.getIterator();
           ++I) {
        if (I == MI.getParent()->end() || ++Distance > 32 || I->mayLoad() ||
            I->mayStore())
          return nullptr;
      }
    }
  }

  // Collect information about virtual register operands of MI.
  SmallVector<unsigned, 1> SrcOperandIds;
  for (unsigned i = 0, e = MI.getNumOperands(); i != e; ++i) {
    MachineOperand &MO = MI.getOperand(i);
    if (!MO.isReg())
      continue;
    Register Reg = MO.getReg();
    if (Reg != FoldAsLoadDefReg)
      continue;
    // Do not fold if we have a subreg use or a def.
    if (MO.getSubReg() || MO.isDef())
      return nullptr;
    SrcOperandIds.push_back(i);
  }
  if (SrcOperandIds.empty())
    return nullptr;

  // Check whether we can fold the def into SrcOperandId.
  if (MachineInstr *FoldMI =
          foldMemoryOperand(MI, SrcOperandIds, *DefMI, CopyMI)) {
    // Coalescing may update a cursor between its load and ALU consumer. A word
    // increment preserves flags and can follow the folded read when its
    // updated address has no intervening users. This removes the byte
    // temporary while retaining one cursor lifetime.
    if (DelayedStep) {
      auto *MBB = MI.getParent();
      MBB->splice(std::next(MI.getIterator()), MBB, DelayedStep->getIterator());
      MRI->clearKillFlags(Inputs.front());
      MRI->markUsesInDebugValueAsUndef(Inputs.front());
    }
    FoldAsLoadDefReg = Register();
    return FoldMI;
  }

  return nullptr;
}

bool Z80InstrInfo::isRegisterOperandSubClassEq(
    const MachineOperand &RegMO, const TargetRegisterClass &RC) const {
  assert(RegMO.isReg() && "Expected a register operand.");

  const TargetRegisterInfo &TRI = getRegisterInfo();
  const MachineInstr &MI = *RegMO.getParent();
  const MachineFunction &MF = *MI.getMF();
  const MachineRegisterInfo &MRI = MF.getRegInfo();

  Register Reg = RegMO.getReg();
  if (Reg.isPhysical())
    return RC.contains(Reg);

  assert(Reg.isVirtual() && "Expected a physical or virtual register.");
  const TargetRegisterClass &RegRC = *MRI.getRegClass(Reg);
  if (unsigned SubReg = RegMO.getSubReg())
    return TRI.getMatchingSuperRegClass(&RegRC, &RC, SubReg) == &RegRC;
  return RC.hasSubClassEq(&RegRC);
}

void Z80InstrInfo::updateOperandRegConstraints(MachineFunction &MF,
                                               MachineInstr &NewMI) const {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const TargetRegisterInfo &TRI = getRegisterInfo();

  for (unsigned Idx : llvm::seq(0u, NewMI.getNumOperands())) {
    MachineOperand &MO = NewMI.getOperand(Idx);
    // We only need to update constraints on virtual register operands.
    if (!MO.isReg())
      continue;
    Register Reg = MO.getReg();
    if (!Reg.isVirtual())
      continue;

    auto *NewRC =
        MRI.constrainRegClass(Reg, getRegClass(NewMI.getDesc(), Idx));
    if (!NewRC) {
      LLVM_DEBUG(
          dbgs() << "WARNING: Unable to update register constraint for operand "
                 << Idx << " of instruction:\n";
          NewMI.dump(); dbgs() << "\n");
    }
  }
}

MachineInstr *Z80InstrInfo::foldMemoryOperandImpl(
    MachineFunction &MF, MachineInstr &MI, unsigned OpNum,
    ArrayRef<MachineOperand> MOs, MachineBasicBlock::iterator InsertPt,
    unsigned Size) const {
  bool IsOff;
  if (MOs.size() == 1 && MOs[0].isReg())
    IsOff = false;
  else if (MOs.size() == 2 && (MOs[0].isReg() || MOs[0].isFI()) &&
           MOs[1].isImm())
    IsOff = true;
  else
    return nullptr;

  unsigned Opc;
  unsigned OpSize = 1;
  switch (OpNum) {
  default: return nullptr;
  case 0:
    switch (MI.getOpcode()) {
    default: return nullptr;
    case Z80::BIT8gb: Opc = IsOff ? Z80::BIT8ob : Z80::BIT8pb; break;
    case Z80::ADD8ar: Opc = IsOff ? Z80::ADD8ao : Z80::ADD8ap; break;
    case Z80::SADDSAT8ar:
      if (IsOff)
        return nullptr;
      Opc = Z80::SADDSAT8ap;
      break;
    case Z80::ADC8ar: Opc = IsOff ? Z80::ADC8ao : Z80::ADC8ap; break;
    case Z80::SUB8ar: Opc = IsOff ? Z80::SUB8ao : Z80::SUB8ap; break;
    case Z80::SBC8ar: Opc = IsOff ? Z80::SBC8ao : Z80::SBC8ap; break;
    case Z80::AND8ar: Opc = IsOff ? Z80::AND8ao : Z80::AND8ap; break;
    case Z80::XOR8ar: Opc = IsOff ? Z80::XOR8ao : Z80::XOR8ap; break;
    case Z80:: OR8ar: Opc = IsOff ? Z80:: OR8ao : Z80:: OR8ap; break;
    case Z80::TST8ag: {
      if (IsOff)
        return nullptr;
      const TargetRegisterClass *RC = getRegClass(get(Z80::TST8ap), 0);
      Register AddrReg = MOs[0].getReg();
      if (MOs[0].getSubReg() ||
          (AddrReg.isPhysical()
               ? !RC->contains(AddrReg)
               : !getRegisterInfo().getCommonSubClass(
                     MF.getRegInfo().getRegClass(AddrReg), RC)))
        return nullptr;
      Opc = Z80::TST8ap;
      break;
    }
    case TargetOpcode::COPY:
      if (!isRegisterOperandSubClassEq(MI.getOperand(1), Z80::R8RegClass))
        return nullptr;
      Opc = IsOff ? Z80::LD8or : Z80::LD8pr;
      break;
    }
    break;
  case 1:
    switch (MI.getOpcode()) {
    default: return nullptr;
    case TargetOpcode::COPY:
      if (!isRegisterOperandSubClassEq(MI.getOperand(0), Z80::R8RegClass))
        return nullptr;
      Opc = IsOff ? Z80::LD8ro : Z80::LD8rp;
      break;
    }
    break;
  }

  if (Size && Size != OpSize)
    return nullptr;

  MachineInstrBuilder MIB(
      MF, MF.CreateMachineInstr(get(Opc), MI.getDebugLoc(), true));
  for (unsigned Idx : llvm::seq(0u, MI.getNumOperands())) {
    MachineOperand &MO = MI.getOperand(Idx);
    if (Idx == OpNum) {
      assert(MO.isReg() && "Expected to fold into reg operand!");
      for (auto &AddrMO : MOs)
        MIB.add(AddrMO);
    } else
      MIB.add(MO);
  }
  updateOperandRegConstraints(MF, *MIB);
  InsertPt->getParent()->insert(InsertPt, MIB);
  return MIB;
}

MachineInstr *
Z80InstrInfo::foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
                                    ArrayRef<unsigned> Ops, int FrameIndex,
                                    MachineInstr *&CopyMI, LiveIntervals *LIS,
                                    VirtRegMap *VRM) const {
  CopyMI = nullptr;
  auto InsertPt = MI.getIterator();
  for (auto Op : Ops)
    if (MI.getOperand(Op).getSubReg())
      return nullptr;

  const MachineFrameInfo &MFI = MF.getFrameInfo();
  unsigned Size = MFI.getObjectSize(FrameIndex);

  if (Ops.size() != 1)
    return nullptr;

  MachineOperand MOs[2] = {MachineOperand::CreateFI(FrameIndex),
                           MachineOperand::CreateImm(0)};
  return foldMemoryOperandImpl(MF, MI, Ops[0], MOs, InsertPt, Size);
}

MachineInstr *
Z80InstrInfo::foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
                                    ArrayRef<unsigned> Ops,
                                    MachineInstr &LoadMI, MachineInstr *&CopyMI,
                                    LiveIntervals *LIS, VirtRegMap *VRM) const {
  CopyMI = nullptr;
  auto InsertPt = MI.getIterator();
  for (auto Op : Ops)
    if (MI.getOperand(Op).getSubReg())
      return nullptr;

  int FrameIndex;
  if (isLoadFromStackSlot(LoadMI, FrameIndex))
    return foldMemoryOperandImpl(MF, MI, Ops, FrameIndex, CopyMI, LIS, VRM);

  if (Ops.size() != 1)
    return nullptr;

  // A shared store value can return to immediate form under pressure.
  // Retaining the immediate alternative lets the spiller release its byte
  // register without adding a rematerialization before every store.
  if (LoadMI.getOpcode() == Z80::LD8ri ||
      LoadMI.getOpcode() == Z80::LD8r0) {
    unsigned Opc = 0;
    if (Ops[0] == 1 &&
        (MI.getOpcode() == Z80::LD8pg || MI.getOpcode() == Z80::LD8pr))
      Opc = Z80::LD8pi;
    else if (Ops[0] == 2 &&
             (MI.getOpcode() == Z80::LD8og || MI.getOpcode() == Z80::LD8or))
      Opc = Z80::LD8oi;
    if (!Opc)
      return nullptr;
    MachineInstrBuilder Folded(
        MF, MF.CreateMachineInstr(get(Opc), MI.getDebugLoc(), true));
    for (unsigned Op = 0; Op != MI.getNumOperands(); ++Op) {
      if (Op != Ops[0])
        Folded.add(MI.getOperand(Op));
      else if (LoadMI.getOpcode() == Z80::LD8r0)
        Folded.addImm(0);
      else
        Folded.add(LoadMI.getOperand(1));
    }
    Folded.setMIFlags(MI.getFlags());
    MI.getParent()->insert(InsertPt, Folded);
    return Folded;
  }

  // Fold a rematerialized constant address into an accumulator access. This
  // lets allocation release a shared address when retaining it would spill.
  if (LoadMI.getOpcode() == Z80::LD16ri ||
      LoadMI.getOpcode() == Z80::BANK_LD16ri ||
      LoadMI.getOpcode() == Z80::BANK_KNOWN16) {
    bool Store =
        (MI.getOpcode() == Z80::LD8pa || MI.getOpcode() == Z80::BANK_LD8pa) &&
        Ops[0] == 0 && MI.getOperand(1).getReg() == Z80::A;
    bool Load =
        (MI.getOpcode() == Z80::LD8ap || MI.getOpcode() == Z80::BANK_LD8ap) &&
        Ops[0] == 1 && MI.getOperand(0).getReg() == Z80::A;
    if (Store || Load)
      return BuildMI(*MI.getParent(), InsertPt, MI.getDebugLoc(),
                     get(Store ? Z80::LD8ma : Z80::LD8am))
          .add(LoadMI.getOperand(LoadMI.getOpcode() == Z80::BANK_KNOWN16 ? 2
                                                                         : 1));
    return nullptr;
  }

  auto MOs = LoadMI.explicit_uses();
  return foldMemoryOperandImpl(MF, MI, Ops[0], {MOs.begin(), MOs.end()},
                               InsertPt);
}

bool Z80InstrInfo::shouldOutlineFromFunctionByDefault(MachineFunction &MF) const {
  return MF.getFunction().hasMinSize();
}

bool Z80InstrInfo::isFunctionSafeToOutlineFrom(
    MachineFunction &MF, bool OutlineFromLinkOnceODRs) const {
  // A call or jump after EI would consume the one-instruction delay before
  // maskable interrupts can be accepted, even across a fallthrough boundary.
  for (const MachineBasicBlock &MBB : MF)
    if (llvm::any_of(MBB, [](const MachineInstr &MI) {
          return MI.getOpcode() == Z80::EI;
        }))
      return false;
  const Function &F = MF.getFunction();
  return !F.hasFnAttribute(Attribute::Naked) &&
         !F.hasFnAttribute("interrupt") && !MF.needsFrameMoves() &&
         !MF.getFrameInfo().hasOpaqueSPAdjustment() &&
         TargetInstrInfo::isFunctionSafeToOutlineFrom(MF,
                                                      OutlineFromLinkOnceODRs);
}

outliner::InstrType
Z80InstrInfo::getOutliningTypeImpl(const MachineModuleInfo &,
                                   MachineBasicBlock::iterator &It,
                                   unsigned) const {
  const MachineInstr &MI = *It;
  if (MI.isBundled() || MI.getFlag(MachineInstr::FrameSetup))
    return outliner::InstrType::Illegal;
  if (MI.getOpcode() == (Subtarget.is24Bit() ? Z80::RET24 : Z80::RET16))
    return outliner::InstrType::LegalTerminator;
  if (MI.isPseudo() || MI.isTerminator() || MI.isCall() ||
      MI.hasUnmodeledSideEffects())
    return outliner::InstrType::Illegal;
  return outliner::InstrType::Legal;
}

std::optional<std::unique_ptr<outliner::OutlinedFunction>>
Z80InstrInfo::getOutliningCandidateInfo(
    const MachineModuleInfo &, std::vector<outliner::Candidate> &Candidates,
    unsigned MinRepeats) const {
  auto &ST = Candidates.front().getMF()->getSubtarget<Z80Subtarget>();
  llvm::erase_if(Candidates, [&](outliner::Candidate &C) {
    return &C.getMF()->getSubtarget() != &ST;
  });
  if (Candidates.size() < MinRepeats)
    return std::nullopt;
  auto &Sequence = Candidates.front();
  bool Tail = Sequence.back().isReturn();
  unsigned Bytes = 0;
  for (const auto &MI : Sequence) {
    if (MI.isMetaInstruction())
      continue;
    // A jump into a shared epilogue preserves the caller's stack layout.
    // A call puts its own return address on top of that stack.
    if (!Tail &&
        (MI.getFlag(MachineInstr::FrameDestroy) ||
         MI.readsRegister(Z80::SPS, &RI) ||
         MI.modifiesRegister(Z80::SPS, &RI) ||
         MI.readsRegister(Z80::SPL, &RI) || MI.modifiesRegister(Z80::SPL, &RI)))
      return std::nullopt;
    Bytes += getInstSizeInBytes(MI);
  }
  for (auto &C : Candidates)
    C.setCallInfo(Tail, ST.is24Bit() ? 4 : 3);
  return std::make_unique<outliner::OutlinedFunction>(Candidates, Bytes,
                                                      Tail ? 0 : 1, Tail);
}

void Z80InstrInfo::buildOutlinedFrame(
    MachineBasicBlock &MBB, MachineFunction &MF,
    const outliner::OutlinedFunction &OF) const {
  if (OF.FrameConstructionID)
    return;
  bool Is24 = MF.getSubtarget<Z80Subtarget>().is24Bit();
  BuildMI(MBB, MBB.end(), DebugLoc(), get(Is24 ? Z80::RET24 : Z80::RET16));
}

MachineBasicBlock::iterator Z80InstrInfo::insertOutlinedCall(
    Module &, MachineBasicBlock &MBB, MachineBasicBlock::iterator &It,
    MachineFunction &MF, outliner::Candidate &C) const {
  bool Is24 = MF.getSubtarget<Z80Subtarget>().is24Bit();
  unsigned Opc = C.CallConstructionID ? (Is24 ? Z80::JP24 : Z80::JP16)
                                      : (Is24 ? Z80::CALL24 : Z80::CALL16);
  It = BuildMI(MBB, It, DebugLoc(), get(Opc))
           .addGlobalAddress(&MF.getFunction())
           .getInstr();
  return It;
}
