//===-- Z80ISelLowering.cpp - Z80 DAG Lowering Implementation -------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file defines the interfaces that Z80 uses to lower LLVM code into a
// selection DAG.
//
//===----------------------------------------------------------------------===//

#include "Z80ISelLowering.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80JumpTable.h"
#include "Z80TargetMachine.h"
#include "llvm/CodeGen/GlobalISel/GISelValueTracking.h"
#include "llvm/CodeGen/MachineJumpTableInfo.h"
#include "llvm/IR/Attributes.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/CommandLine.h"
using namespace llvm;

#define DEBUG_TYPE "z80-isel"

static cl::opt<bool> SplitBranchConditions(
    "z80-split-branch-conditions", cl::Hidden, cl::init(true),
    cl::desc("Use control flow for compound comparison conditions"));

bool Z80TargetLowering::shouldSplitBranchConditions() const {
  return SplitBranchConditions && Subtarget.is16Bit() && !Subtarget.hasEZ80Ops();
}

bool Z80TargetLowering::isLegalAddressingMode(
    const DataLayout &DL, const AddrMode &AM, Type *Ty, unsigned AS,
    Instruction *I) const {
  if (AM.ScalableOffset || AS > 1 ||
      (AS == 1 && !Subtarget.hasEZ80Ops()))
    return false;
  bool HasRegister = AM.HasBaseReg || AM.Scale;
  if (AM.Scale && (AM.Scale != 1 || AM.HasBaseReg))
    return false;
  if (!HasRegister) {
    unsigned Bits = DL.getPointerSizeInBits(AS);
    return isIntN(Bits, AM.BaseOffs) || isUIntN(Bits, AM.BaseOffs);
  }
  if (AM.BaseGV)
    return false;
  if (!AM.BaseOffs)
    return true;
  // Indexed accesses encode a signed byte displacement. eZ80 supports this
  // encoding for pair accesses, while Z80 words require separate byte
  // operations. Exposing the limit preserves shared index bases when combining
  // record-field addresses.
  return isInt<8>(AM.BaseOffs) && Ty && Ty->isSized() && !Ty->isVectorTy() &&
         (DL.getTypeStoreSize(Ty) == 1 ||
          (Subtarget.hasEZ80Ops() && DL.getTypeStoreSize(Ty) <= 3));
}

Z80TargetLowering::Z80TargetLowering(const Z80TargetMachine &TM,
                                     const Z80Subtarget &STI)
    : TargetLowering(TM, STI), Subtarget(STI) {
  bool Is24Bit = Subtarget.is24Bit();

  setSchedulingPreference(Sched::RegPressure);

  addRegisterClass(MVT::i8, &Z80::R8RegClass);
  addRegisterClass(MVT::i16, &Z80::R16RegClass);
  if (Is24Bit)
    addRegisterClass(MVT::i24, &Z80::R24RegClass);

  setStackPointerRegisterToSaveRestore(Is24Bit ? Z80::SPL : Z80::SPS);

  computeRegisterProperties(STI.getRegisterInfo());

  // Z80-family shifts operate one bit at a time. Variable counts require
  // expansion, so shared lowering must price them as sequences when choosing
  // between comparisons and shift-based switch tests.
  for (MVT VT : {MVT::i8, MVT::i16, MVT::i24})
    for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA})
      setOperationAction(Op, VT, Expand);

  // Legalize add-with-carry on 16-bit so multi-precision expansion (i32)
  // forms become pairs of ADDC/ADDE instead of libcalls.
  setOperationAction(ISD::ADDC, MVT::i16, Legal);
  setOperationAction(ISD::ADDE, MVT::i16, Legal);

  // Prefer native multi-precision expansion over libcalls for basic integer
  // ops on wider-than-legal types in 16-bit mode. This lets i32 add become two
  // 16-bit adds with carry, avoiding libcall CC overhead and index regs.
  if (Subtarget.is16Bit()) {
    setOperationAction(ISD::ADD, MVT::i32, Expand);
    setOperationAction(ISD::SRL, MVT::i32, Expand);
  }

  setOperationAction(ISD::UDIV, MVT::i16, LibCall);

}

static cl::opt<bool> AlignByteJumpTables(
    "z80-align-byte-jump-tables", cl::Hidden,
    cl::desc("Page-align full byte jump tables for direct indexing"));

Z80::JumpTableLayout Z80::getJumpTableLayout(const MachineFunction &MF,
                                             unsigned Index) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  const auto &Info = *MF.getJumpTableInfo();
  if (!ST.is16Bit() || ST.hasEZ80Ops() ||
      Info.getEntryKind() != MachineJumpTableInfo::EK_BlockAddress ||
      Info.getJumpTables()[Index].MBBs.size() != 256)
    return JumpTableLayout::Words;

  // A full byte domain puts the high bytes exactly one page above the
  // low bytes even when the table starts partway through a page. Alignment
  // eliminates the base addition but can cost up to 255 bytes of padding.
  if (AlignByteJumpTables.getNumOccurrences())
    return AlignByteJumpTables ? JumpTableLayout::AlignedSplit
                               : JumpTableLayout::Split;
  if (!MF.getFunction().hasOptSize())
    return JumpTableLayout::AlignedSplit;
  if (MF.getTarget().getMCSubtargetInfo().hasFeature(Z80::FeatureRelax))
    return JumpTableLayout::RelaxableSplit;
  return JumpTableLayout::Split;
}

unsigned Z80TargetLowering::getJumpTableEncoding() const {
  return MachineJumpTableInfo::EK_BlockAddress;
}

unsigned Z80TargetLowering::getNumRegistersForCallingConv(
    LLVMContext &Context, CallingConv::ID CC, EVT VT) const {
  if (!VT.isVector()) {
    MVT RegVT = getRegisterTypeForCallingConv(Context, CC, VT);
    // The scalar type list includes i24. Counting each successive
    // type as twice as wide overcounts parts such as an i32 in i16 registers.
    return divideCeil(VT.getSizeInBits(), RegVT.getSizeInBits());
  }
  return TargetLowering::getNumRegistersForCallingConv(Context, CC, VT);
}

bool Z80TargetLowering::isTypeDesirableForOp(unsigned Opc, EVT VT) const {
  if (!TargetLowering::isTypeDesirableForOp(Opc, VT))
    return false;
  if (Subtarget.is16Bit())
    return true;

  switch (Opc) {
  default:
  case ISD::SIGN_EXTEND:
  case ISD::ZERO_EXTEND:
  case ISD::ANY_EXTEND:
    return true;
  case ISD::LOAD:
  case ISD::STORE:
  case ISD::ADD:
  case ISD::SUB:
    return VT != MVT::i16;
  case ISD::MUL:
  case ISD::AND:
  case ISD::OR:
  case ISD::XOR:
  case ISD::SHL:
  case ISD::SRA:
  case ISD::SRL:
    return VT != MVT::i24;
  }
}

bool Z80TargetLowering::isDesirableToShrinkOp(unsigned Opc, EVT SrcVT,
                                              EVT DstVT) const {
  if (!isTypeLegal(DstVT))
    return false;
  switch (Opc) {
  default:
    return false;
  case ISD::ADD:
  case ISD::SUB:
  case ISD::ADDC:
  case ISD::SUBC:
  case ISD::ADDE:
  case ISD::SUBE:
    // These require a .sis suffix for i24 -> i16
    return DstVT != MVT::i16 || Subtarget.is16Bit();
  case ISD::MUL:
  case ISD::AND:
  case ISD::OR:
  case ISD::XOR:
  case ISD::SHL:
  case ISD::SRA:
  case ISD::SRL:
  case ISD::ROTL:
  case ISD::ROTR:
    // These are more expensive on larger types, so always shrink.
    return true;
  }
}

/// Return whether promoting the operation is profitable, setting PVT to the
/// preferred type on success.
bool Z80TargetLowering::IsDesirableToPromoteOp(SDValue Op, EVT &PVT) const {
  if (isDesirableToShrinkOp(Op.getOpcode(), MVT::i24, Op.getValueType()))
      return false;
  PVT = MVT::i24;
  return true;
}

MachineBasicBlock *
Z80TargetLowering::EmitInstrWithCustomInserter(MachineInstr &MI,
                                               MachineBasicBlock *BB) const {
  switch (MI.getOpcode()) {
  default: llvm_unreachable("Unexpected instr type to insert");
  case Z80::SHL8v:
  case Z80::LSHR8v:
  case Z80::ASHR8v:
  case Z80::FSHL8v:
  case Z80::FSHR8v:
    return EmitLoweredVariableShift(MI, BB);
  case Z80::SetCC:
  case Z80::Select8:
  case Z80::Select16:
  case Z80::Select24:
    return EmitLoweredSelect(MI, BB);
  case Z80::SExt8:
  case Z80::SExt16:
  case Z80::SExt24:
    return EmitLoweredSExt(MI, BB);
  case Z80::LDR16:
  case Z80::LDR24:
    return EmitLoweredMemMove(MI, BB);
  }
}

void Z80TargetLowering::AdjustInstrPostInstrSelection(MachineInstr &MI,
                                                      SDNode *Node) const {
  switch (MI.getOpcode()) {
  default: llvm_unreachable("Unexpected instr type to insert");
  case Z80::ADJCALLSTACKUP16:
  case Z80::ADJCALLSTACKUP24:
  case Z80::ADJCALLSTACKDOWN16:
  case Z80::ADJCALLSTACKDOWN24:
    return AdjustAdjCallStack(MI);
  }
}

void Z80TargetLowering::AdjustAdjCallStack(MachineInstr &MI) const {
  bool Is24Bit = MI.getOpcode() == Z80::ADJCALLSTACKUP24 ||
                 MI.getOpcode() == Z80::ADJCALLSTACKDOWN24;
  assert((Is24Bit || MI.getOpcode() == Z80::ADJCALLSTACKUP16 ||
                     MI.getOpcode() == Z80::ADJCALLSTACKDOWN16) &&
         "Unexpected opcode");
  MachineRegisterInfo &MRI = MI.getMF()->getRegInfo();
  unsigned Reg = MRI.createVirtualRegister(Is24Bit ? &Z80::A24RegClass
                                                   : &Z80::A16RegClass);
  MachineInstrBuilder(*MI.getMF(), MI)
      .addReg(Reg, RegState::ImplicitDefine | RegState::Dead);
  LLVM_DEBUG(MI.dump());
}

// Bias a constant by one step in the opposite direction. The loop can
// then execute count + 1 steps and omit the initial zero test. A single
// set bit at the edge wraps exactly once for all defined byte counts.
static bool getShiftSeed(unsigned &Opc, uint8_t &Seed) {
  switch (Opc) {
  case Z80::SLA8g:
    if (Seed == 1) {
      Seed = 128;
      Opc = Z80::RLC8g;
    } else if (!(Seed & 1))
      Seed >>= 1;
    else
      return false;
    return true;
  case Z80::SRL8g:
    if (Seed == 128) {
      Seed = 1;
      Opc = Z80::RRC8g;
    } else if (!(Seed & 128))
      Seed <<= 1;
    else
      return false;
    return true;
  case Z80::SRA8g:
    if (((Seed >> 1) ^ Seed) & 64)
      return false;
    Seed <<= 1;
    return true;
  default:
    return false;
  }
}

static MachineBasicBlock *emitCountedShift(MachineInstr &MI,
                                           MachineBasicBlock *BB,
                                           const Z80InstrInfo &TII,
                                           unsigned Opc, uint8_t Seed) {
  MachineFunction &MF = *BB->getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  DebugLoc DL = MI.getDebugLoc();
  bool Left = MI.getOpcode() == Z80::FSHL8v;
  bool Funnel = Left || MI.getOpcode() == Z80::FSHR8v;
  bool Rotate = Opc == Z80::RLC8g || Opc == Z80::RRC8g;
  auto Reg = [&]() { return MRI.createVirtualRegister(&Z80::G8RegClass); };
  Register InitialCount = Reg(), Count = Reg(), NextCount = Reg();
  Register Value = Reg(), NextValue = Reg();
  auto *Step = MF.CreateMachineBasicBlock(BB->getBasicBlock());
  auto *Done = MF.CreateMachineBasicBlock(BB->getBasicBlock());
  auto Insert = std::next(BB->getIterator());
  MF.insert(Insert, Step);
  MF.insert(Insert, Done);
  Done->splice(Done->begin(), BB, std::next(MI.getIterator()), BB->end());
  Done->transferSuccessorsAndUpdatePHIs(BB);
  BB->addSuccessor(Step);
  Step->addSuccessor(Step);
  Step->addSuccessor(Done);

  Register Src = MI.getOperand(1).getReg();
  Register Amount = MI.getOperand(2).getReg();
  if (Funnel) {
    // The mask reduces the count modulo eight and tests for zero.
    BuildMI(BB, DL, TII.get(TargetOpcode::COPY), Z80::A).addReg(Amount);
    BuildMI(BB, DL, TII.get(Z80::AND8ai)).addImm(7);
    BuildMI(BB, DL, TII.get(TargetOpcode::COPY), InitialCount).addReg(Z80::A);
    BuildMI(BB, DL, TII.get(Z80::JQCC)).addMBB(Done).addImm(Z80::COND_Z);
    BB->addSuccessor(Done);
  } else {
    Src = Reg();
    BuildMI(BB, DL, TII.get(Z80::LD8ri), Src).addImm(Seed);
    BuildMI(BB, DL, TII.get(Z80::INC8r), InitialCount).addReg(Amount);
  }

  auto Phi = [&](Register Dst, Register Initial, Register Next) {
    BuildMI(Step, DL, TII.get(TargetOpcode::PHI), Dst)
        .addReg(Initial)
        .addMBB(BB)
        .addReg(Next)
        .addMBB(Step);
  };
  Phi(Count, InitialCount, NextCount);
  Phi(Value, Src, NextValue);
  // A funnel shift feeds the next bit of the second byte through carry.
  // For a rotation the outgoing bit already belongs to the result.
  if (Funnel && !Rotate) {
    Register Feed = Reg(), NextFeed = Reg();
    Phi(Feed, MI.getOperand(3).getReg(), NextFeed);
    BuildMI(Step, DL, TII.get(Left ? Z80::SLA8g : Z80::SRL8g), NextFeed)
        .addReg(Feed);
  }
  BuildMI(Step, DL, TII.get(Opc), NextValue).addReg(Value);
  BuildMI(Step, DL, TII.get(Z80::DEC8r), NextCount).addReg(Count);
  BuildMI(Step, DL, TII.get(Z80::JQCC)).addMBB(Step).addImm(Z80::COND_NZ);
  auto Result = BuildMI(*Done, Done->begin(), DL, TII.get(TargetOpcode::PHI),
                        MI.getOperand(0).getReg());
  if (Funnel)
    Result.addReg(Src).addMBB(BB);
  Result.addReg(NextValue).addMBB(Step);
  MI.eraseFromParent();
  return Done;
}

// Shift a byte by a runtime count, preserving the input for a zero count.
// Counts from zero through seven have the corresponding LLVM shift semantics.
MachineBasicBlock *Z80TargetLowering::EmitLoweredVariableShift(
    MachineInstr &MI, MachineBasicBlock *BB) const {
  MachineFunction &MF = *BB->getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const auto &TII = *Subtarget.getInstrInfo();
  DebugLoc DL = MI.getDebugLoc();
  bool Left = MI.getOpcode() == Z80::FSHL8v;
  if (Left || MI.getOpcode() == Z80::FSHR8v) {
    bool Rotate = MI.getOperand(1).getReg() == MI.getOperand(3).getReg();
    unsigned Opc = Rotate ? (Left ? Z80::RLC8g : Z80::RRC8g)
                          : (Left ? Z80::RL8g : Z80::RR8g);
    return emitCountedShift(MI, BB, TII, Opc, 0);
  }
  unsigned Opc = MI.getOpcode() == Z80::SHL8v    ? Z80::SLA8g
                 : MI.getOpcode() == Z80::LSHR8v ? Z80::SRL8g
                                                : Z80::SRA8g;
  Register Source = MI.getOperand(1).getReg();
  auto *Input = Source.isVirtual() ? MRI.getVRegDef(Source) : nullptr;
  if (Input && Input->getOpcode() == Z80::LD8ri &&
      Input->getOperand(1).isImm()) {
    uint8_t Seed = Input->getOperand(1).getImm();
    if (getShiftSeed(Opc, Seed))
      return emitCountedShift(MI, BB, TII, Opc, Seed);
  }
  auto Reg = [&]() { return MRI.createVirtualRegister(&Z80::G8RegClass); };
  Register InitialCount = Reg(), Count = Reg(), NextCount = Reg();
  Register Value = Reg(), NextValue = Reg();
  auto *Step = MF.CreateMachineBasicBlock(BB->getBasicBlock());
  auto *Check = MF.CreateMachineBasicBlock(BB->getBasicBlock());
  auto *Done = MF.CreateMachineBasicBlock(BB->getBasicBlock());
  auto Insert = std::next(BB->getIterator());
  MF.insert(Insert, Step);
  MF.insert(Insert, Check);
  MF.insert(Insert, Done);
  Done->splice(Done->begin(), BB, std::next(MI.getIterator()), BB->end());
  Done->transferSuccessorsAndUpdatePHIs(BB);
  BB->addSuccessor(Check);
  Step->addSuccessor(Check);
  Check->addSuccessor(Step);
  Check->addSuccessor(Done);

  // Bias the count by one so the shared decrement tests both the initial zero
  // case and each subsequent iteration without an accumulator comparison.
  BuildMI(BB, DL, TII.get(Z80::INC8r), InitialCount)
      .addReg(MI.getOperand(2).getReg());
  BuildMI(BB, DL, TII.get(Z80::JQ)).addMBB(Check);
  BuildMI(Step, DL, TII.get(Opc), NextValue).addReg(Value);
  BuildMI(Check, DL, TII.get(TargetOpcode::PHI), Value)
      .addReg(MI.getOperand(1).getReg()).addMBB(BB)
      .addReg(NextValue).addMBB(Step);
  BuildMI(Check, DL, TII.get(TargetOpcode::PHI), Count)
      .addReg(InitialCount).addMBB(BB).addReg(NextCount).addMBB(Step);
  BuildMI(Check, DL, TII.get(Z80::DEC8r), NextCount).addReg(Count);
  BuildMI(Check, DL, TII.get(Z80::JQCC)).addMBB(Step).addImm(Z80::COND_NZ);
  BuildMI(*Done, Done->begin(), DL, TII.get(TargetOpcode::COPY),
          MI.getOperand(0).getReg()).addReg(Value);
  MI.eraseFromParent();
  return Done;
}

// Sink a conditional accumulator update onto the fallthrough edge. The
// unmodified value can then stay in A across a register bit test.
static bool sinkSelectUpdate(MachineInstr &Select,
                             MachineBasicBlock &Fallthrough,
                             MachineBasicBlock &Join, Register Base,
                             Register Updated, const TargetRegisterInfo &TRI) {
  auto &MRI = Select.getMF()->getRegInfo();
  if (!Updated.isVirtual() || !Base.isVirtual() ||
      !MRI.hasOneNonDBGUse(Updated))
    return false;
  auto *Result = MRI.getVRegDef(Updated);
  if (!Result || Result->getParent() != Select.getParent() ||
      !Result->isCopy() || Result->getNumOperands() != 2 ||
      Result->getOperand(1).getReg() != Z80::A ||
      Result->getOperand(0).getSubReg())
    return false;
  auto *Test = Result->getNextNode();
  if (!Test || Test->getNextNode() != &Select ||
      Test->getOpcode() != Z80::BIT8gb || Test->readsRegister(Z80::A, &TRI))
    return false;
  auto *Op = Result->getPrevNode();
  if (!Op)
    return false;
  switch (Op->getOpcode()) {
  case Z80::OR8ai:
  case Z80::AND8ai:
  case Z80::XOR8ai:
  case Z80::ADD8ai:
  case Z80::SUB8ai:
    break;
  default:
    return false;
  }
  auto *Input = Op->getPrevNode();
  if (!Input || !Input->isCopy() || Input->getNumOperands() != 2 ||
      Input->getOperand(0).getReg() != Z80::A ||
      Input->getOperand(1).isUndef() || Input->getOperand(1).getReg() != Base ||
      Input->getOperand(1).getSubReg() || Input->isBundled() ||
      Op->isBundled() || Result->isBundled() ||
      Join.computeRegisterLiveness(&TRI, Z80::A, Join.begin(), UINT_MAX) !=
          MachineBasicBlock::LQR_Dead)
    return false;
  MRI.markUsesInDebugValueAsUndef(Updated);
  Input->getOperand(1).setIsKill(false);
  Fallthrough.splice(Fallthrough.end(), Select.getParent(),
                     Input->getIterator(), Test->getIterator());
  return true;
}

MachineBasicBlock *
Z80TargetLowering::EmitLoweredSelect(MachineInstr &MI,
                                     MachineBasicBlock *BB) const {
  MachineRegisterInfo &MRI = BB->getParent()->getRegInfo();
  const TargetInstrInfo *TII = Subtarget.getInstrInfo();
  DebugLoc DL = MI.getDebugLoc();

  Register FalseReg, TrueReg;
  int CCIdx;
  if (MI.getOpcode() == Z80::SetCC) {
    FalseReg = MRI.createVirtualRegister(&Z80::R8RegClass);
    BuildMI(*BB, MI, DL, TII->get(Z80::LD8ri), FalseReg).addImm(0);
    TrueReg = MRI.createVirtualRegister(&Z80::R8RegClass);
    BuildMI(*BB, MI, DL, TII->get(Z80::LD8ri), TrueReg).addImm(1);
    CCIdx = 1;
  } else {
    TrueReg = MI.getOperand(1).getReg();
    FalseReg = MI.getOperand(2).getReg();
    CCIdx = 3;
  }

  // To "insert" a SELECT_CC instruction, we actually have to insert the
  // diamond control-flow pattern.  The incoming instruction knows the
  // destination vreg to set, the condition code register to branch on, the
  // true/false values to select between, and a branch opcode to use.
  const BasicBlock *LLVM_BB = BB->getBasicBlock();
  MachineFunction::iterator I = ++BB->getIterator();

  //  thisMBB:
  //  ...
  //   %FalseVal = ...
  //   cmpTY ccX, r1, r2
  //   bCC copy1MBB
  //   fallthrough --> copy0MBB
  MachineBasicBlock *thisMBB = BB;
  MachineFunction *F = BB->getParent();
  MachineBasicBlock *copy0MBB = F->CreateMachineBasicBlock(LLVM_BB);
  MachineBasicBlock *copy1MBB = F->CreateMachineBasicBlock(LLVM_BB);
  F->insert(I, copy0MBB);
  F->insert(I, copy1MBB);

  // Update machine-CFG edges by transferring all successors of the current
  // block to the new block which will contain the Phi node for the select.
  copy1MBB->splice(copy1MBB->begin(), BB,
                   std::next(MachineBasicBlock::iterator(MI)), BB->end());
  copy1MBB->transferSuccessorsAndUpdatePHIs(BB);
  // The select consumes flags without changing them. A later select can
  // therefore read the same comparison on either path through the diamond.
  if (copy1MBB->computeRegisterLiveness(Subtarget.getRegisterInfo(), Z80::F,
                                        copy1MBB->begin(), UINT_MAX) ==
      MachineBasicBlock::LQR_Live) {
    Register Flags = MRI.createVirtualRegister(&Z80::F8RegClass);
    BuildMI(BB, DL, TII->get(TargetOpcode::COPY), Flags).addReg(Z80::F);
    BuildMI(*copy1MBB, copy1MBB->begin(), DL, TII->get(TargetOpcode::COPY),
            Z80::F).addReg(Flags);
  }
  // Next, add the true and fallthrough blocks as its successors.
  BB->addSuccessor(copy0MBB);
  BB->addSuccessor(copy1MBB);

  auto CC = Z80::CondCode(MI.getOperand(CCIdx).getImm());
  if (MI.getOpcode() == Z80::Select8 &&
      (CC == Z80::COND_Z || CC == Z80::COND_NZ) &&
      !MI.getOperand(1).getSubReg() && !MI.getOperand(2).getSubReg()) {
    const auto &TRI = *Subtarget.getRegisterInfo();
    if (!sinkSelectUpdate(MI, *copy0MBB, *copy1MBB, TrueReg, FalseReg, TRI) &&
        sinkSelectUpdate(MI, *copy0MBB, *copy1MBB, FalseReg, TrueReg, TRI)) {
      std::swap(TrueReg, FalseReg);
      CC = Z80::GetOppositeBranchCondition(CC);
    }
  }
  BuildMI(BB, DL, TII->get(Z80::JQCC)).addMBB(copy1MBB).addImm(CC);

  //  copy0MBB:
  //   %TrueVal = ...
  //   # fallthrough to copy1MBB
  BB = copy0MBB;

  BB->addSuccessor(copy1MBB);

  //  copy1MBB:
  //   %Result = phi [ %TrueValue, thisMBB ], [ %FalseValue, copy0MBB ]
  //  ...
  BB = copy1MBB;
  BuildMI(*BB, BB->begin(), DL, TII->get(Z80::PHI), MI.getOperand(0).getReg())
      .addReg(TrueReg).addMBB(thisMBB).addReg(FalseReg).addMBB(copy0MBB);

  MI.eraseFromParent();   // The pseudo instruction is gone now.
  LLVM_DEBUG(F->dump());
  return BB;
}

MachineBasicBlock *Z80TargetLowering::EmitLoweredSExt(
    MachineInstr &MI, MachineBasicBlock *BB) const {
  const TargetInstrInfo *TII = Subtarget.getInstrInfo();
  DebugLoc DL = MI.getDebugLoc();
  unsigned Opc, Reg;
  switch (MI.getOpcode()) {
  default: llvm_unreachable("Unexpected opcode");
  case Z80::SExt8:
    Opc = Z80::SBC8aa;
    Reg = Z80::A;
    break;
  case Z80::SExt16:
    Opc = Z80::SBC16aa;
    Reg = Z80::HL;
    break;
  case Z80::SExt24:
    Opc = Z80::SBC24aa;
    Reg = Z80::UHL;
    break;
  }
  MachineInstrBuilder MIB = BuildMI(*BB, MI, DL, TII->get(Opc));
  if (MachineOperand *MO =
          MIB->findRegisterUseOperand(Reg, Subtarget.getRegisterInfo()))
    MO->setIsUndef();
  MI.eraseFromParent();
  return BB;
}

MachineBasicBlock *
Z80TargetLowering::EmitLoweredMemMove(MachineInstr &MI,
                                      MachineBasicBlock *BB) const {
  bool Is24Bit = MI.getOpcode() == Z80::LDR24;
  Register DE = Is24Bit ? Z80::UDE : Z80::DE;
  Register HL = Is24Bit ? Z80::UHL : Z80::HL;
  Register BC = Is24Bit ? Z80::UBC : Z80::BC;
  Register PhysRegs[] = { DE, HL, BC };
  assert((Is24Bit || MI.getOpcode() == Z80::LDR16) && "Unexpected opcode");

  const TargetInstrInfo *TII = Subtarget.getInstrInfo();
  DebugLoc DL = MI.getDebugLoc();

  // A memmove needs to choose between a forward and backwards copy.
  const BasicBlock *LLVM_BB = BB->getBasicBlock();
  MachineFunction::iterator I = ++BB->getIterator();

  MachineFunction *F = BB->getParent();
  MachineBasicBlock *LDIR_BB = F->CreateMachineBasicBlock(LLVM_BB);
  MachineBasicBlock *LDDR_BB = F->CreateMachineBasicBlock(LLVM_BB);
  MachineBasicBlock *NextBB = F->CreateMachineBasicBlock(LLVM_BB);
  for (auto *MBB : {LDIR_BB, LDDR_BB}) {
    F->insert(I, MBB);
    for (auto LiveIn : {BC, DE, HL})
      MBB->addLiveIn(LiveIn);
  }
  F->insert(I, NextBB);

  // Update machine-CFG edges by transferring all successors of the current
  // block to the new block.
  NextBB->splice(NextBB->begin(), BB,
                 std::next(MachineBasicBlock::iterator(MI)), BB->end());
  NextBB->transferSuccessorsAndUpdatePHIs(BB);

  // BB:
  //   JP C,LDDR_BB
  //   fallthrough --> LDIR_BB
  BuildMI(BB, DL, TII->get(Z80::JQCC)).addMBB(LDDR_BB)
      .addImm(Z80::COND_C);
  // Next, add the LDIR and LDDR blocks as its successors.
  BB->addSuccessor(LDIR_BB);
  BB->addSuccessor(LDDR_BB);

  // LDIR_BB:
  //   LDIR
  //   JP NextBB
  for (int I = 0; I != 3; ++I)
    BuildMI(LDIR_BB, DL, TII->get(Z80::COPY), PhysRegs[I])
        .add(MI.getOperand(I));
  BuildMI(LDIR_BB, DL, TII->get(Is24Bit ? Z80::LDIR24 : Z80::LDIR16));
  BuildMI(LDIR_BB, DL, TII->get(Z80::JQ)).addMBB(NextBB);
  LDIR_BB->addSuccessor(NextBB);

  // LDDR_BB:
  //   ADD HL,BC
  //   DEC HL
  //   EX DE,HL
  //   ADD HL,BC
  //   DEC HL
  //   EX DE,HL
  //   LDDR
  // # Fallthrough to Next MBB
  for (int I = 0; I != 3; ++I)
    BuildMI(LDDR_BB, DL, TII->get(Z80::COPY), PhysRegs[I])
        .add(MI.getOperand(I));
  for (int I = 0; I != 2; ++I) {
    BuildMI(LDDR_BB, DL, TII->get(Is24Bit ? Z80::ADD24ao : Z80::ADD16ao), HL)
        .addReg(HL).addReg(BC);
    BuildMI(LDDR_BB, DL, TII->get(Is24Bit ? Z80::DEC24r : Z80::DEC16r), HL)
        .addReg(HL);
    BuildMI(LDDR_BB, DL, TII->get(Is24Bit ? Z80::EX24DE : Z80::EX16DE));
  }
  BuildMI(LDDR_BB, DL, TII->get(Is24Bit ? Z80::LDDR24 : Z80::LDDR16));
  LDDR_BB->addSuccessor(NextBB);

  MI.eraseFromParent();   // The pseudo instruction is gone now.
  LLVM_DEBUG(F->dump());
  return NextBB;
}

void Z80TargetLowering::computeKnownBitsForTargetInstr(
    GISelValueTracking &Analysis, Register Reg, KnownBits &Known,
    const APInt &DemandedElts, const MachineRegisterInfo &MRI,
    unsigned Depth) const {
  const MachineInstr *MI = MRI.getVRegDef(Reg);
  if (!MI) {
    TargetLowering::computeKnownBitsForTargetInstr(Analysis, Reg, Known,
                                                   DemandedElts, MRI, Depth);
    return;
  }

  switch (MI->getOpcode()) {
  case Z80::SetCC:
    Known.Zero.setBitsFrom(1);
    break;
  default:
    TargetLowering::computeKnownBitsForTargetInstr(Analysis, Reg, Known,
                                                   DemandedElts, MRI, Depth);
    break;
  }
}

void Z80TargetLowering::HandleByVal(CCState *State, unsigned &Size,
                                    Align Alignment) const {
  // Round up to a multiple of the stack slot size.
  Size = alignTo(Size, Subtarget.is24Bit() ? 3 : 2);
}

//===----------------------------------------------------------------------===//
//                           Z80 Inline Assembly Support
//===----------------------------------------------------------------------===//

/// Given a constraint letter, return the type of constraint for this target.
TargetLowering::ConstraintType
Z80TargetLowering::getConstraintType(StringRef Constraint) const {
  if (Constraint.size() == 1)
    switch (Constraint[0]) {
    case 'I':
    case 'J':
    case 'M':
    case 'N':
    case 'O':
      return C_Immediate;
    case 'R':
      return C_RegisterClass;
    }
  else if (Z80::parseConstraintCode(Constraint) != Z80::COND_INVALID)
    return C_Other;
  return TargetLowering::getConstraintType(Constraint);
}

std::pair<unsigned, const TargetRegisterClass *>
Z80TargetLowering::getRegForInlineAsmConstraint(const TargetRegisterInfo *TRI,
                                                StringRef Constraint,
                                                MVT VT) const {
  if (Constraint.size() == 1)
    switch (Constraint[0]) {
    case 'r':
      if (VT == MVT::i8 || VT == MVT::i8)
        return std::make_pair(Z80::NoRegister, &Z80::G8RegClass);
      if (VT == MVT::i16)
        return std::make_pair(Z80::NoRegister, &Z80::G16RegClass);
      if (VT == MVT::i24)
        return std::make_pair(Z80::NoRegister, &Z80::G24RegClass);
      break;

    case 'R':
      if (VT == MVT::i8 || VT == MVT::i8)
        return std::make_pair(Z80::NoRegister, &Z80::R8RegClass);
      if (VT == MVT::i16)
        return std::make_pair(Z80::NoRegister, &Z80::R16RegClass);
      if (VT == MVT::i24)
        return std::make_pair(Z80::NoRegister, &Z80::R24RegClass);
      break;
    }

  if (Z80::parseConstraintCode(Constraint) != Z80::COND_INVALID)
    return std::make_pair(Z80::F, &Z80::F8RegClass);

  // SP has mode-specific identities sharing one assembly name. Resolve it
  // explicitly so inline-asm clobbers retain the active stack dependency.
  if (Constraint.equals_insensitive("{sp}"))
    return Subtarget.is24Bit() ? std::make_pair(Z80::SPL, &Z80::Z24RegClass)
                               : std::make_pair(Z80::SPS, &Z80::Z16RegClass);

  // Use the default implementation in TargetLowering to convert the register
  // constraint into a member of a register class.
  auto Res = TargetLowering::getRegForInlineAsmConstraint(TRI, Constraint, VT);

  if (!Res.second) {
    if (Constraint.equals_insensitive("{f}"))
      return std::make_pair(Z80::F, &Z80::F8RegClass);

    return Res;
  }

  // Otherwise, check to see if this is a register class of the wrong value
  // type.  For example, we want to map "{l},i16" -> {hl}.
  // MVT::Other is used to specify clobber names.
  if (TRI->isTypeLegalForClass(*Res.second, VT) || VT == MVT::Other)
    return Res;   // Correct type already, nothing to do.

  if (VT == MVT::i8)
    Res.second = &Z80::R8RegClass;
  else if (VT == MVT::i16)
    Res.second = &Z80::R16RegClass;
  else if (VT == MVT::i24)
    Res.second = &Z80::R24RegClass;

  for (unsigned SubIdx : {Z80::sub_low, Z80::sub_short})
    if (MCRegister SuperReg =
            TRI->getMatchingSuperReg(Res.first, SubIdx, Res.second))
      Res.first = SuperReg;

  if (Res.second && Res.second->contains(Res.first))
    return Res;

  return std::make_pair(Z80::NoRegister, nullptr);
}

InlineAsm::ConstraintCode
Z80TargetLowering::getInlineAsmMemConstraint(StringRef Constraint) const {
  if (Constraint.size() == 1)
    switch (Constraint[0]) {
    case 'V': return InlineAsm::ConstraintCode::v;
    case 'o': return InlineAsm::ConstraintCode::o;
    case 'X': return InlineAsm::ConstraintCode::X;
    }
  if (Constraint == "Y" || Constraint == "y" || Constraint == "n" ||
      Constraint == "p")
    return InlineAsm::ConstraintCode::m; // Indirect
  return TargetLowering::getInlineAsmMemConstraint(Constraint);
}

bool Z80TargetLowering::isIntDivCheap(EVT VT, AttributeList Attr) const {
  // Reciprocal multiplication expands a byte divide to a wider software
  // multiply on the base Z80. Keep division available to its byte lowering.
  if (VT == MVT::i16 ||
      (VT == MVT::i8 && !Subtarget.hasZ180Ops() && !Subtarget.hasEZ80Ops()))
    return true;
  return TargetLowering::isIntDivCheap(VT, Attr);
}
