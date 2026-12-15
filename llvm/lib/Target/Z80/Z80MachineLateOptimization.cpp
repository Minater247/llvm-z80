//=== lib/Target/Z80/Z80MachineLateOptimization.cpp -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does combining of machine instructions at the generic MI level,
// after register allocation.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80RegisterInfo.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"

#define DEBUG_TYPE "z80-machine-late-opt"

using namespace llvm;

namespace {
static void advanceLiveRegUnitsForward(LiveRegUnits &Units,
                                       const MachineInstr &MI) {
  for (const MachineOperand &MO : phys_regs_and_masks(MI)) {
    if (MO.isRegMask()) {
      Units.removeRegsNotPreserved(MO.getRegMask());
      continue;
    }

    // A dead definition still ends the incoming value, even if a tied
    // or implicit use has no kill flag.
    if (MO.isDef() || MO.isKill())
      Units.removeReg(MO.getReg());
  }

  for (const MachineOperand &MO : phys_regs_and_masks(MI))
    if (MO.isReg() && MO.isDef() && !MO.isDead())
      Units.addReg(MO.getReg());
}

class RegVal {
  static constexpr int UnknownOff = ~0;
  const GlobalValue *GV = nullptr;
  int Off = UnknownOff, Mask = 0;
  MachineInstr *DeadOrKilledBy = nullptr;

public:
  RegVal() {}
  RegVal(MCRegister Reg, const TargetRegisterInfo &TRI) {
    if (auto *RC = TRI.getMinimalPhysRegClass(Reg))
      Mask = maskTrailingOnes<unsigned>(TRI.getRegSizeInBits(*RC));
  }
  RegVal(const MachineOperand &MO, MCRegister Reg,
         const TargetRegisterInfo &TRI)
      : RegVal(Reg, TRI) {
    switch (MO.getType()) {
    case MachineOperand::MO_Immediate:
      Off = MO.getImm();
      break;
    case MachineOperand::MO_CImmediate:
      Off = MO.getCImm()->getZExtValue();
      break;
    case MachineOperand::MO_GlobalAddress:
      GV = MO.getGlobal();
      Off = MO.getOffset();
      break;
    default:
      return;
    }
    Off &= Mask;
    assert(valid() && "Mask should have been less than 32 bits");
  }
  RegVal(int Imm, MCRegister Reg, const TargetRegisterInfo &TRI)
      : RegVal(Reg, TRI) {
    Off = Imm & Mask;
    assert(valid() && "Mask should have been less than 32 bits");
  }
  RegVal(int Imm, int KnownMask, MCRegister Reg, const TargetRegisterInfo &TRI)
      : RegVal{Imm, Reg, TRI} {
    Mask &= KnownMask;
  }
  RegVal(const RegVal &SuperVal, unsigned Idx, MCRegister Reg,
         const TargetRegisterInfo &TRI) {
    Mask = maskTrailingOnes<unsigned>(TRI.getSubRegIdxSize(Idx));
    if (!SuperVal.isImm())
      return;
    Off = SuperVal.Off >> TRI.getSubRegIdxOffset(Idx) & Mask;
    assert(valid() && "Mask should have been less than 32 bits");
  }

  void clobber() {
    Off = UnknownOff;
    DeadOrKilledBy = nullptr;
  }

  bool valid() const { return Off != UnknownOff; }
  bool isImm() const { return valid() && !GV; }
  bool isGlobal() const { return valid() && GV; }

  bool matches(const RegVal &Val, int Delta = 0) const {
    return valid() && Val.valid() && GV == Val.GV && Mask == Val.Mask &&
           Off == ((Val.Off + Delta) & Mask);
  }
  std::pair<int, int> getKnownBits(int KnownMask = ~0) const {
    if (!isImm())
      return {0, 0};
    return {Off & KnownMask, Mask & KnownMask};
  }

  void setDeadOrKilledBy(MachineInstr *MI) { DeadOrKilledBy = MI; }
  MachineInstr *takeDeadOrKilledBy() {
    return std::exchange(DeadOrKilledBy, nullptr);
  }

#ifndef NDEBUG
  friend raw_ostream &operator<<(raw_ostream &OS, RegVal &Val) {
    unsigned Width = 2 + divideCeil(1 + Log2_32(Val.Mask), 4);
    OS << " & " << format_hex(Val.Mask, Width, true) << " == ";
    if (!Val.valid())
      return OS << "?";
    if (Val.GV)
      OS << Val.GV << '+';
    return OS << format_hex(Val.Off, Width, true);
  }
#endif
};

class Z80MachineLateOptimization : public MachineFunctionPass {
  enum {
    CarryFlag = 1 << 0,
    SubtractFlag = 1 << 1,
    ParityOverflowFlag = 1 << 2,
    HalfCarryFlag = 1 << 4,
    ZeroFlag = 1 << 6,
    SignFlag = 1 << 7,
  };

  const TargetRegisterInfo *TRI;
  RegVal RegVals[Z80::NUM_TARGET_REGS];

  template <typename... Args> void assign(MCRegister Reg, Args &&...args) {
    RegVals[Reg] = RegVal(std::forward<Args>(args)..., Reg, *TRI);
  }
  void clobberAll() {
    for (unsigned Reg = 1; Reg != Z80::NUM_TARGET_REGS; ++Reg)
      assign(Reg);
  }
  template <typename MCRegIterator>
  void clobber(MCRegister Reg, bool IncludeSelf) {
    for (MCRegIterator I(Reg, TRI, IncludeSelf); I.isValid(); ++I)
      assign(*I);
  }
  void updateDeadOrKilledBy(MachineInstr *MI,
                            bool (MachineOperand::*Pred)() const) {
    for (const MachineOperand &MO : MI->operands())
      if (MO.isReg() && (MO.*Pred)())
        for (MCRegAliasIterator I(MO.getReg(), TRI, true); I.isValid(); ++I)
          RegVals[*I].setDeadOrKilledBy(MI);
  }
  bool reuse(MCRegister Reg) {
    if (MachineInstr *DeadOrKilledBy = RegVals[Reg].takeDeadOrKilledBy()) {
      if (DeadOrKilledBy->registerDefIsDead(Reg, TRI)) {
        // A byte may be reused from a dead pair definition. Clear the dead
        // marker on the defining alias, which can be wider than Reg.
        for (auto &MO : DeadOrKilledBy->all_defs())
          if (TRI->regsOverlap(MO.getReg(), Reg))
            MO.setIsDead(false);
        return true;
      }
      if (DeadOrKilledBy->killsRegister(Reg, TRI)) {
        DeadOrKilledBy->clearRegisterKills(Reg, TRI);
        return true;
      }
    }
    return false;
  }

  bool isKnownSpecificImm(MCRegister Reg, int Val) const {
    return RegVals[Reg].matches({Val, Reg, *TRI});
  }
  bool isKnownSpecificImm(const MachineOperand &MO, int Val) const {
    if (MO.isImm())
      return MO.getImm() == Val;
    if (MO.isCImm())
      return MO.getCImm()->getSExtValue() == Val;
    return MO.isReg() && isKnownSpecificImm(MO.getReg(), Val);
  }

  void debug(const MachineInstr &MI);

  std::tuple<uint8_t, uint8_t, MCRegister, RegVal>
  getKnownVal(const MachineInstr &MI) const;

  struct KnownFlags {
    static const KnownFlags PreserveDocumented;
    const uint8_t SetMask = 0, ResetMask = 0, PreserveMask = 0;
    operator bool() const { return SetMask | ResetMask; }
    uint8_t getKnownVal(uint8_t KnownFlagsVal) const {
      return SetMask | (KnownFlagsVal & PreserveMask);
    }
    uint8_t getKnownMask(uint8_t KnownFlagsMask) const {
      return SetMask | ResetMask | (KnownFlagsMask & PreserveMask);
    }
  };
  KnownFlags getKnownFlags(const MachineInstr &MI, uint8_t KnownFlagsVal,
                           uint8_t KnownFlagsMask) const;

public:
  static char ID;

  Z80MachineLateOptimization() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "Z80 Machine Late Optimization";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // end anonymous namespace

Z80MachineLateOptimization::KnownFlags const
    Z80MachineLateOptimization::KnownFlags::PreserveDocumented{
        0, 0,
        SignFlag | ZeroFlag | HalfCarryFlag | ParityOverflowFlag |
            SubtractFlag | CarryFlag};

void Z80MachineLateOptimization::debug(const MachineInstr &MI) {
  for (unsigned Reg = 1; Reg != Z80::NUM_TARGET_REGS; ++Reg)
    if (RegVals[Reg].valid())
      LLVM_DEBUG(dbgs() << TRI->getName(Reg) << RegVals[Reg] << ", ");
  LLVM_DEBUG(MI.dump());
}

std::tuple<uint8_t, uint8_t, MCRegister, RegVal>
Z80MachineLateOptimization::getKnownVal(const MachineInstr &MI) const {
  uint8_t KnownFlagsVal, KnownFlagsMask;
  std::tie(KnownFlagsVal, KnownFlagsMask) = RegVals[Z80::F].getKnownBits();
  MCRegister DstReg;
  RegVal DstVal;
  if (MI.getNumExplicitDefs() == 1)
    DstReg = MI.getOperand(0).getReg();
  switch (unsigned Opc = MI.getOpcode()) {
  case Z80::RCF: case Z80::SCF:
    DstReg = Z80::F;
    if (!(KnownFlagsMask & CarryFlag) ||
        (Opc == Z80::RCF) ^ !(KnownFlagsVal & CarryFlag))
      break;
    DstVal = {KnownFlagsVal, KnownFlagsMask, DstReg, *TRI};
    break;
  case Z80:: LD8ai: case Z80::LD16ai: case Z80::LD24ai:
  case Z80:: LD8ar: case Z80::LD8amb: case Z80:: LD8am: case Z80:: LD8ap:
  case Z80::SExt8: case Z80::SBC8aa: case Z80::CPL: case Z80::NEG: case Z80::DAA:
  case Z80::RLCA: case Z80::RRCA: case Z80::RLA: case Z80::RRA:
  case Z80::RRD16: case Z80::RLD16: case Z80::RRD24: case Z80::RLD24:
  case Z80::ADD8ar: case Z80::ADD8ai: case Z80::ADD8ap: case Z80::ADD8ao:
  case Z80::ADC8ar: case Z80::ADC8ai: case Z80::ADC8ap: case Z80::ADC8ao:
  case Z80::SUB8ar: case Z80::SUB8ai: case Z80::SUB8ap: case Z80::SUB8ao:
  case Z80::SBC8ar: case Z80::SBC8ai: case Z80::SBC8ap: case Z80::SBC8ao:
  case Z80::AND8ar: case Z80::AND8ai: case Z80::AND8ap: case Z80::AND8ao:
  case Z80::XOR8ar: case Z80::XOR8ai: case Z80::XOR8ap: case Z80::XOR8ao:
  case Z80:: OR8ar: case Z80:: OR8ai: case Z80:: OR8ap: case Z80:: OR8ao:
  case Z80:: CP8ar: case Z80:: CP8ai: case Z80:: CP8ap: case Z80:: CP8ao:
  case Z80::TST8ag: case Z80::TST8ai: case Z80::TST8ap:
    DstReg = Z80::A;
    switch (Opc) {
    case Z80::SUB8ar:
    case Z80::XOR8ar:
      if (MI.getOperand(0).getReg() != DstReg)
        break;
      DstVal = {0, DstReg, *TRI};
      break;
    }
    break;
  case Z80:: LD8ia: case Z80::LD16ia:
    DstReg = Z80::I;
    break;
  case Z80::LD8ra:
    DstReg = Z80::R;
    break;
  case Z80::LD8mba:
    DstReg = Z80::MB;
    break;
  case Z80::POP16AF: case Z80::POP24AF:
    DstReg = Z80::AF;
    break;
  case Z80::INC16s: case Z80::DEC16s:
    DstReg = Z80::SPS;
    break;
  case Z80::INC24s: case Z80::DEC24s:
    DstReg = Z80::SPL;
    break;
  case Z80::LD8ri:
  case Z80::LD16ri:
  case Z80::LD24ri:
    DstVal = {MI.getOperand(1), DstReg, *TRI};
    break;
  case Z80::LD8r0:
    DstVal = {0, DstReg, *TRI};
    break;
  case Z80::LD24r0:
    DstVal = {0, DstReg, *TRI};
    break;
  case Z80::LD24r_1:
    DstVal = {-1, DstReg, *TRI};
    break;
  case Z80::SExt16: case Z80::Sub16ao:
  case Z80::SBC16aa: case Z80::SBC16ao: case Z80::SBC16as:
  case Z80::ADC16aa: case Z80::ADC16ao: case Z80::ADC16as:
    DstReg = Z80::HL;
    break;
  case Z80::SExt24: case Z80::Sub24ao:
  case Z80::SBC24aa: case Z80::SBC24ao: case Z80::SBC24as:
  case Z80::ADC24aa: case Z80::ADC24ao: case Z80::ADC24as:
    DstReg = Z80::UHL;
    break;
  }
  return {KnownFlagsVal, KnownFlagsMask, DstReg, DstVal};
}

Z80MachineLateOptimization::KnownFlags
Z80MachineLateOptimization::getKnownFlags(const MachineInstr &MI,
                                          uint8_t KnownFlagsVal,
                                          uint8_t KnownFlagsMask) const {
  switch (unsigned Opc = MI.getOpcode()) {
  case Z80::LD8r0:
    if (MI.getOperand(0).getReg() != Z80::A)
      return KnownFlags::PreserveDocumented;
    return {ZeroFlag, SignFlag | HalfCarryFlag | ParityOverflowFlag |
                          SubtractFlag | CarryFlag};
  case Z80::LD24r0:
    if (MI.getOperand(0).getReg() != Z80::UHL)
      return KnownFlags::PreserveDocumented;
    return {ZeroFlag | SubtractFlag,
            SignFlag | HalfCarryFlag | ParityOverflowFlag | CarryFlag};
  case Z80::LD24r_1:
    if (MI.getOperand(0).getReg() != Z80::UHL)
      return KnownFlags::PreserveDocumented;
    return {SignFlag | HalfCarryFlag | SubtractFlag | CarryFlag,
            ZeroFlag | ParityOverflowFlag};
  case Z80::SCF:
    return {CarryFlag, HalfCarryFlag | SubtractFlag,
            SignFlag | ZeroFlag | ParityOverflowFlag};
  case Z80::CCF:
    return {0, SubtractFlag, SignFlag | ZeroFlag | ParityOverflowFlag};
  case Z80::ADD8ar:
  case Z80::ADD8ai:
    if (isKnownSpecificImm(Z80::A, 0) ||
        isKnownSpecificImm(MI.getOperand(0), 0))
      return {0, HalfCarryFlag | ParityOverflowFlag | SubtractFlag | CarryFlag};
    LLVM_FALLTHROUGH;
  case Z80::ADD8ap:
  case Z80::ADD8ao:
  case Z80::ADC8ar:
  case Z80::ADC8ai:
  case Z80::ADC8ap:
  case Z80::ADC8ao:
    return {0, SubtractFlag};
  case Z80::SUB8ar:
  case Z80::SUB8ai:
    if (isKnownSpecificImm(MI.getOperand(0), 0))
      return {SubtractFlag, HalfCarryFlag | ParityOverflowFlag | CarryFlag};
    LLVM_FALLTHROUGH;
  case Z80::SUB8ap:
  case Z80::SUB8ao:
  case Z80::SBC8ar:
  case Z80::SBC8ai:
  case Z80::SBC8ap:
  case Z80::SBC8ao:
    if (Opc != Z80::SBC8ar || MI.getOperand(0).getReg() != Z80::A)
      return {SubtractFlag};
    LLVM_FALLTHROUGH;
  case Z80::SBC8aa:
    if (!(KnownFlagsMask & CarryFlag))
      return {SubtractFlag, ParityOverflowFlag};
    if (KnownFlagsVal & CarryFlag)
      return {SignFlag | HalfCarryFlag | SubtractFlag | CarryFlag,
              ZeroFlag | ParityOverflowFlag};
    return {ZeroFlag | SubtractFlag,
            SignFlag | HalfCarryFlag | ParityOverflowFlag | CarryFlag};
  case Z80::AND8ar:
  case Z80::AND8ai:
  case Z80::AND8ap:
  case Z80::AND8ao:
    return {HalfCarryFlag, SubtractFlag | CarryFlag};
  case Z80::XOR8ar:
    if (MI.getOperand(0).getReg() == Z80::A)
      return {ZeroFlag | ParityOverflowFlag,
              SignFlag | HalfCarryFlag | SubtractFlag | CarryFlag};
    LLVM_FALLTHROUGH;
  case Z80::RCF:
  case Z80::XOR8ai:
  case Z80::XOR8ap:
  case Z80::XOR8ao:
  case Z80::OR8ar:
  case Z80::OR8ai:
  case Z80::OR8ap:
  case Z80::OR8ao:
    return {0, HalfCarryFlag | SubtractFlag | CarryFlag};
  case Z80::ADD16as:
  case Z80::ADD24as:
    if (isKnownSpecificImm(Opc == Z80::ADD16as ? Z80::SPS : Z80::SPL, 0))
      return {0, HalfCarryFlag | SubtractFlag | CarryFlag, SignFlag | ZeroFlag};
    LLVM_FALLTHROUGH;
  case Z80::ADD16aa:
  case Z80::ADD24aa:
  case Z80::ADD16ao:
  case Z80::ADD24ao:
    for (const MachineOperand &MO : MI.explicit_uses())
      if (isKnownSpecificImm(MO, 0))
        return {0, HalfCarryFlag | SubtractFlag | CarryFlag,
                SignFlag | ZeroFlag};
    return {0, SubtractFlag, SignFlag | ZeroFlag};
  case Z80::ADC16aa:
  case Z80::ADC24aa:
    return {0, SubtractFlag};
  case Z80::ADC16ao:
  case Z80::ADC24ao:
  case Z80::ADC16as:
  case Z80::ADC24as:
    return {0, SubtractFlag};
  case Z80::SBC16aa:
  case Z80::SBC24aa:
    if (!(KnownFlagsMask & CarryFlag))
      return {SubtractFlag, ParityOverflowFlag};
    if (KnownFlagsVal & CarryFlag)
      return {SignFlag | HalfCarryFlag | SubtractFlag | CarryFlag,
              ZeroFlag | ParityOverflowFlag};
    return {ZeroFlag | SubtractFlag,
            SignFlag | HalfCarryFlag | ParityOverflowFlag | CarryFlag};
  case Z80::SBC16ao:
  case Z80::SBC24ao:
    if ((~KnownFlagsVal & KnownFlagsMask & CarryFlag) &&
        (isKnownSpecificImm(Opc == Z80::SBC16ao ? Z80::HL : Z80::UHL, 0) ||
         isKnownSpecificImm(MI.getOperand(0), 0)))
      return {SubtractFlag, HalfCarryFlag | ParityOverflowFlag | CarryFlag};
    return {SubtractFlag};
  case Z80::SBC16as:
  case Z80::SBC24as:
    if ((~KnownFlagsVal & KnownFlagsMask & CarryFlag) &&
        (isKnownSpecificImm(Opc == Z80::SBC16as ? Z80::HL : Z80::UHL, 0) ||
         isKnownSpecificImm(Opc == Z80::SBC16as ? Z80::SPS : Z80::SPL, 0)))
      return {SubtractFlag, HalfCarryFlag | ParityOverflowFlag | CarryFlag};
    return {SubtractFlag};
  case Z80::Sub16ao:
  case Z80::Sub24ao:
    return {SubtractFlag};
  }
  return {};
}

/// Share repeated absolute stores through an available, already-clobbered pair.
/// Memory operations retain their order. Address materialization introduces no
/// spills and preserves every byte register the function previously preserved.
static bool shareAbsoluteStoreAddresses(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  const auto &TRI = *ST.getRegisterInfo();
  const auto &TII = *ST.getInstrInfo();
  const auto &MRI = MF.getRegInfo();
  const MCPhysReg Pairs[] = {Z80::BC, Z80::DE, Z80::HL};
  auto Reserved = TRI.getReservedRegs(MF);
  unsigned Clobbered = 0;
  for (unsigned N = 0; N != 3; ++N)
    if (!Reserved.test(Pairs[N]) &&
        MRI.isPhysRegModified(TRI.getSubReg(Pairs[N], Z80::sub_low)) &&
        MRI.isPhysRegModified(TRI.getSubReg(Pairs[N], Z80::sub_high)))
      Clobbered |= 1u << N;
  if (!Clobbered)
    return false;

  // A locally cheap extra pair can force spills at every caller. Make this
  // optional address-sharing choice after allocation, when both the existing
  // clobbers and an actually free pair are known.
  bool Changed = false;
  for (auto &MBB : MF) {
    unsigned AbsoluteStores = 0;
    for (const auto &MI : MBB)
      if (MI.getOpcode() == Z80::LD8ma && ++AbsoluteStores == 2)
        break;
    if (AbsoluteStores < 2)
      continue;
    DenseMap<const MachineInstr *, unsigned> Available;
    LiveRegUnits Live(TRI);
    Live.addLiveOuts(MBB);
    for (const auto &MI : llvm::reverse(MBB)) {
      Live.stepBackward(MI);
      if (MI.getOpcode() != Z80::LD8ma)
        continue;
      unsigned Mask = 0;
      for (unsigned N = 0; N != 3; ++N)
        if ((Clobbered & (1u << N)) && Live.available(Pairs[N]))
          Mask |= 1u << N;
      Available[&MI] = Mask;
    }
    for (auto I = MBB.begin(); I != MBB.end();) {
      MachineInstr &First = *I++;
      unsigned Choices = Available.lookup(&First);
      if (First.getOpcode() != Z80::LD8ma || First.isBundled() || !Choices)
        continue;
      SmallVector<MachineInstr *, 8> Stores{&First};
      unsigned Distance = 0;
      for (auto J = I; J != MBB.end() && ++Distance <= 32; ++J) {
        if (J->isCall() || J->isInlineAsm() || J->isTerminator() ||
            J->isBundled())
          break;
        unsigned Remaining = Choices;
        for (unsigned N = 0; N != 3; ++N)
          if ((Remaining & (1u << N)) && (J->readsRegister(Pairs[N], &TRI) ||
                                          J->modifiesRegister(Pairs[N], &TRI)))
            Remaining &= ~(1u << N);
        if (!Remaining)
          break;
        Choices = Remaining;
        if (J->getOpcode() == Z80::LD8ma &&
            J->getOperand(0).isIdenticalTo(First.getOperand(0)))
          Stores.push_back(&*J);
      }
      if (Stores.size() < 2)
        continue;
      unsigned N = 0;
      while (!(Choices & (1u << N)))
        ++N;
      MCRegister Address = Pairs[N];
      BuildMI(MBB, First, First.getDebugLoc(), TII.get(Z80::LD16ri), Address)
          .add(First.getOperand(0));
      I = std::next(Stores.back()->getIterator());
      for (MachineInstr *Store : Stores) {
        BuildMI(MBB, Store, Store->getDebugLoc(), TII.get(Z80::LD8pa))
            .addReg(Address,
                    Store == Stores.back() ? RegState::Kill : RegState::NoFlags)
            .add(Store->getOperand(1))
            .cloneMemRefs(*Store);
        // The absolute form carries A implicitly, while the register form
        // names it.
        auto New = std::prev(Store->getIterator());
        New->getOperand(1).setImplicit(false);
        New->setFlags(Store->getFlags());
        Store->eraseFromParent();
      }
      Changed = true;
    }
  }
  return Changed;
}

// A register-only call can return through a shared epilogue even when its
// path needs no stack storage. Once frame lowering has chosen the actual
// saves, a private RET can bypass both halves of an IX frame.
static bool deferIndexFrame(MachineFunction &MF,
                            const TargetRegisterInfo &TRI) {
  const auto &MFI = MF.getFrameInfo();
  const auto &F = MF.getFunction();
  auto &Entry = MF.front();
  if (MF.size() < 4 || Entry.empty() ||
      !Entry.front().getFlag(MachineInstr::FrameSetup) ||
      MF.needsFrameMoves() || F.hasPersonalityFn() ||
      F.hasFnAttribute("interrupt") || F.hasFnAttribute(Attribute::Naked) ||
      F.hasOptNone() || MF.disableFramePointerElim() ||
      MFI.hasVarSizedObjects() || MFI.hasOpaqueSPAdjustment() ||
      MFI.isFrameAddressTaken() || MFI.isReturnAddressTaken() ||
      MFI.hasStackMap() || MFI.hasPatchPoint() || !MFI.getSavePoints().empty())
    return false;

  auto End = Entry.begin();
  for (unsigned Opc : {Z80::PUSH16r, Z80::LD16ri, Z80::ADD16as}) {
    if (End == Entry.end() || !End->getFlag(MachineInstr::FrameSetup) ||
        End->getOpcode() != Opc || End->getOperand(0).getReg() != Z80::IX)
      return false;
    ++End;
  }
  while (End != Entry.end() && End->getFlag(MachineInstr::FrameSetup)) {
    if (End->getOpcode() != Z80::DEC16s &&
        (End->getOpcode() != Z80::PUSH16r || !End->getOperand(0).isUndef()))
      return false;
    ++End;
  }

  auto FindFrameEntry = [&](MachineBasicBlock &Fast,
                            MachineBasicBlock &Exit) -> MachineBasicBlock * {
    // Every edge leaving the predecessors of Fast must enter the same
    // framed region, apart from the return we are about to split. Walking
    // backwards also catches backedges that would execute the prologue twice.
    SmallPtrSet<MachineBasicBlock *, 16> Prefix;
    SmallVector<MachineBasicBlock *, 16> Work = {&Fast};
    while (!Work.empty()) {
      auto *BB = Work.pop_back_val();
      if (!Prefix.insert(BB).second)
        continue;
      if (BB == &Exit || BB->isEHPad() || BB->hasAddressTaken())
        return nullptr;
      // CALL16 pushes its own return address and balances SP on return.
      // Any stack arguments or explicit adjustments would also touch SP
      // outside the call.
      for (auto &MI : make_range(BB == &Entry ? End : BB->begin(), BB->end())) {
        if (MI.isInlineAsm() || MI.isCFIInstruction() || MI.isReturn() ||
            MI.getFlag(MachineInstr::FrameSetup) ||
            MI.getFlag(MachineInstr::FrameDestroy) ||
            MI.readsRegister(Z80::IX, &TRI) ||
            MI.modifiesRegister(Z80::IX, &TRI) ||
            (MI.getOpcode() != Z80::CALL16 &&
             (MI.readsRegister(Z80::SPS, &TRI) ||
              MI.modifiesRegister(Z80::SPS, &TRI))))
          return nullptr;
      }
      llvm::append_range(Work, BB->predecessors());
    }
    if (!Prefix.contains(&Entry))
      return nullptr;
    MachineBasicBlock *Start = nullptr;
    for (auto *BB : Prefix)
      for (auto *Succ : BB->successors()) {
        if (Prefix.contains(Succ) || (BB == &Fast && Succ == &Exit))
          continue;
        if (Start || Succ == &Exit || Succ->pred_size() != 1 ||
            Succ->hasAddressTaken() || Succ->isEHPad() ||
            Succ->computeRegisterLiveness(&TRI, Z80::F, Succ->begin(),
                                          UINT_MAX) !=
                MachineBasicBlock::LQR_Dead)
          return nullptr;
        Start = Succ;
      }
    return Start;
  };

  for (auto &Exit : MF) {
    if (Exit.pred_size() < 2 || Exit.size() != 3 ||
        !Exit.front().getFlag(MachineInstr::FrameDestroy) ||
        Exit.back().getOpcode() != Z80::RET16 ||
        Exit.back().readsRegister(Z80::IX, &TRI))
      continue;
    // A two-byte local frame can be discarded by popping a dead pair.
    // Bypassing this pop is safe only when its value is unobservable.
    const auto &Adjust = Exit.front();
    if (Adjust.getOpcode() != Z80::INC16s &&
        !(Adjust.getOpcode() == Z80::LD16sa &&
          Adjust.getOperand(0).getReg() == Z80::IX) &&
        !(Adjust.getOpcode() == Z80::POP16r && !Adjust.isBundled() &&
          Adjust.getNumOperands() == 3 && Adjust.getOperand(0).isDead()))
      continue;
    auto &Pop = *std::next(Exit.begin());
    if (Pop.getOpcode() != Z80::POP16r ||
        Pop.getOperand(0).getReg() != Z80::IX ||
        !Pop.getFlag(MachineInstr::FrameDestroy))
      continue;
    for (auto *Fast : Exit.predecessors()) {
      if (Fast->succ_size() != 1 || Fast->empty() ||
          Fast->back().getOpcode() != Z80::JQ || Fast->back().isBundled() ||
          Fast->getFirstTerminator() != std::prev(Fast->end()) ||
          Fast->back().getOperand(0).getMBB() != &Exit)
        continue;
      auto *Start = FindFrameEntry(*Fast, Exit);
      if (!Start)
        continue;
      Start->splice(Start->begin(), &Entry, Entry.begin(), End);
      Fast->back().eraseFromParent();
      Fast->push_back(MF.CloneMachineInstr(&Exit.back()));
      Fast->removeSuccessor(&Exit);
      return true;
    }
  }
  return false;
}

// XOR undoes a disjoint OR because all the bits set by the mask were
// originally clear. Restoring A this way costs seven cycles instead of
// eight for two copies and leaves the other register bank accessible.
static bool foldAccumulatorSave(MachineInstr &Save, const TargetInstrInfo &TII,
                                const TargetRegisterInfo &TRI) {
  if (!Save.isFullCopy() || Save.isBundled() || Save.getNumOperands() != 2 ||
      Save.getOperand(1).getReg() != Z80::A || Save.getOperand(1).isUndef())
    return false;
  Register Tmp = Save.getOperand(0).getReg();
  auto *BB = Save.getParent();
  auto I = std::next(MachineBasicBlock::iterator(Save));
  if (Tmp == Z80::A || !Z80::G8RegClass.contains(Tmp) || I == BB->end() ||
      BB->isSuccessor(BB) || I->isBundled() || !I->getNumOperands() ||
      !I->getOperand(0).isImm() ||
      (I->getOpcode() != Z80::XOR8ai &&
       !(I->getOpcode() == Z80::OR8ai && I->getFlag(MachineInstr::Disjoint))))
    return false;

  auto &Update = *I++;
  SmallVector<MachineBasicBlock *, 4> Path;
  SmallVector<MachineInstr *, 4> Uses;
  for (;;) {
    for (; I != BB->end(); ++I) {
      auto &MI = *I;
      if (MI.isBundled() || MI.isCall() || MI.isInlineAsm())
        return false;
      if (MI.isFullCopy() && MI.getNumOperands() == 2 &&
          MI.getOperand(0).getReg() == Z80::A &&
          MI.getOperand(1).getReg() == Tmp && !MI.getOperand(1).isUndef()) {
        if (BB->isSuccessor(BB) ||
            BB->computeRegisterLiveness(&TRI, Tmp, std::next(I), UINT_MAX) !=
                MachineBasicBlock::LQR_Dead ||
            BB->computeRegisterLiveness(&TRI, Z80::F, std::next(I), UINT_MAX) !=
                MachineBasicBlock::LQR_Dead)
          return false;
        BuildMI(*BB, I, MI.getDebugLoc(), TII.get(Z80::XOR8ai))
            .addImm(Update.getOperand(0).getImm())
            ->addRegisterDead(Z80::F, &TRI);
        Update.clearRegisterDeads(Z80::A);
        for (auto *Use : Uses)
          Use->clearRegisterKills(Z80::A, &TRI);
        MI.eraseFromParent();
        Save.eraseFromParent();
        for (auto *P : Path)
          P->clearLiveIns();
        fullyRecomputeLiveIns(Path);
        return true;
      }
      if (MI.modifiesRegister(Z80::A, &TRI) || MI.modifiesRegister(Tmp, &TRI) ||
          MI.readsRegister(Tmp, &TRI))
        return false;
      if (MI.readsRegister(Z80::A, &TRI))
        Uses.push_back(&MI);
    }

    // A self-loop can carry the updated value unchanged. The inverse must
    // execute exactly once, after the loop and on a path with no other entry.
    if (BB->succ_size() != 1u + BB->isSuccessor(BB))
      return false;
    auto *Next =
        *llvm::find_if(BB->successors(), [&](auto *B) { return B != BB; });
    if (Next == Save.getParent() || Next->isEntryBlock() ||
        Next->hasAddressTaken() || Next->isEHPad() ||
        Next->isInlineAsmBrIndirectTarget() ||
        Next->pred_size() != 1u + Next->isPredecessor(Next))
      return false;
    Path.push_back(Next);
    BB = Next;
    I = BB->begin();
  }
}

// Each absolute word transfer through HL saves a prefix and four cycles.
// Splitting a constant HL live range costs three bytes and ten cycles, so
// two or more consecutive copies pay for restoring it after the last store.
static bool splitConstantHL(MachineFunction &MF,
                            const TargetRegisterInfo &TRI) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!MF.getRegInfo().tracksLiveness() || !ST.is16Bit() ||
      ST.getTuneCPU() != "z80" || MF.getRegInfo().isReserved(Z80::HL))
    return false;

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    MachineInstr *Constant = nullptr;
    for (auto I = MBB.begin(); I != MBB.end();) {
      MachineInstr &MI = *I;
      if (MI.modifiesRegister(Z80::HL, &TRI)) {
        Constant = MI.getOpcode() == Z80::LD16ri &&
                           MI.getOperand(0).getReg() == Z80::HL &&
                           !MI.getOperand(0).isDead() &&
                           MI.getNumOperands() == 2 &&
                           MI.getOperand(1).isImm() && !MI.isBundled() &&
                           !MI.getFlag(MachineInstr::FrameSetup) &&
                           !MI.getFlag(MachineInstr::FrameDestroy)
                       ? &MI
                       : nullptr;
      }
      if (!Constant || MI.getOpcode() != Z80::LD16rm) {
        ++I;
        continue;
      }
      auto End = I;
      unsigned BytesSaved = 0;
      while (End != MBB.end() && End->getOpcode() == Z80::LD16rm &&
             !End->isBundled() && End->getNumOperands() == 2) {
        Register Pair = End->getOperand(0).getReg();
        auto Store = std::next(End);
        if ((Pair != Z80::BC && Pair != Z80::DE) || Store == MBB.end() ||
            Store->getOpcode() != Z80::LD16mr || Store->isBundled() ||
            Store->getNumOperands() != 2 ||
            Store->getOperand(1).getReg() != Pair ||
            !Store->getOperand(1).isKill())
          break;
        BytesSaved += 2;
        End = std::next(Store);
      }
      if (BytesSaved <= 3) {
        ++I;
        continue;
      }
      while (I != End) {
        I->getOperand(0).setReg(Z80::HL);
        ++I;
        I->getOperand(1).setReg(Z80::HL);
        ++I;
      }
      auto *Restore = MF.CloneMachineInstr(Constant);
      Restore->setDebugLoc(std::prev(I)->getDebugLoc());
      MBB.insert(I, Restore);
      Constant = Restore;
      Changed = true;
    }
  }
  return Changed;
}

bool Z80MachineLateOptimization::runOnMachineFunction(MachineFunction &MF) {
  bool Changed = false;
  TRI = MF.getSubtarget().getRegisterInfo();
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  LiveRegUnits LiveUnits(*TRI);
  for (MachineBasicBlock &MBB : MF) {
    LiveUnits.clear();
    LiveUnits.addLiveIns(MBB);
    clobberAll();
    for (MachineBasicBlock::iterator I = MBB.begin(), E = MBB.end(); I != E;) {
      MachineInstrBuilder MIB(MF, I);
      if (I->getOpcode() == Z80::LD8r0 &&
          I->getOperand(0).getReg() == Z80::A) {
        // Resolve the flag-neutral zero pseudo before reasoning about flags.
        // XOR can supply carry to a later subtraction only when its physical
        // flag definition is represented, and incoming flags are dead.
        if (LiveUnits.available(Z80::F)) {
          I->setDesc(TII.get(Z80::XOR8ar));
          I->getOperand(0).setIsUse();
          I->getOperand(0).setIsUndef();
          MIB.addReg(Z80::A, RegState::ImplicitDefine)
              .addReg(Z80::F, RegState::ImplicitDefine | RegState::Dead)
              .addReg(Z80::A, RegState::Implicit | RegState::Undef);
        } else {
          I->setDesc(TII.get(Z80::LD8ri));
          MIB.addImm(0);
        }
        Changed = true;
      }
      advanceLiveRegUnitsForward(LiveUnits, *I);
      ++I;

      uint8_t KnownFlagsVal, KnownFlagsMask;
      MCRegister DstReg;
      RegVal DstVal;
      std::tie(KnownFlagsVal, KnownFlagsMask, DstReg, DstVal) =
          getKnownVal(*MIB);

      switch (unsigned Opc = MIB->getOpcode()) {
      case Z80::ADD16ao: {
        // Replace small additions and subtractions with pair increments or
        // decrements when flags are dead. Accept immediate operands and
        // registers with known constant values.
        if (!LiveUnits.available(Z80::F)) break; // can't change flags semantics
        MachineOperand &SrcMO = MIB->getOperand(2);

        auto getSmallImm = [&](int &Out) -> bool {
          // Consider |imm| up to 3 (non-index) or 2 (index) as profitable.
          int val = 0;
          if (SrcMO.isImm()) {
            val = SrcMO.getImm();
          } else if (SrcMO.isReg()) {
            MCRegister R = SrcMO.getReg();
            // Match only the few profitable constants to bound value-tracking
            // work.
            for (int k = 1; k <= 3; ++k) {
              if (isKnownSpecificImm(R, k)) { val = k; break; }
              if (isKnownSpecificImm(R, -k)) { val = -k; break; }
            }
          }
          Out = val;
          return val != 0;
        };

        int Imm;
        if (!getSmallImm(Imm)) break;

        MCRegister Dst = MIB->getOperand(0).getReg();
        bool IsIndex = Z80::I16RegClass.contains(Dst);
        int limit = IsIndex ? 2 : 3;
        int k = std::abs(Imm);
        if (k > limit) break; // not profitable

        unsigned StepOpcode = (Imm > 0) ? Z80::INC16r : Z80::DEC16r;
        unsigned OppOpcode  = (Imm > 0) ? Z80::DEC16r : Z80::INC16r;

        // Try canceling up to k preceding opposite steps on the same Dst.
        int canceled = 0;
        auto It = MIB->getIterator();
        auto B = MBB.begin();
        if (It != B) {
          auto Look = std::prev(It);
          while (canceled < k) {
            MachineInstr &Prev = *Look;
            if (Prev.getOpcode() == OppOpcode &&
                Prev.getNumExplicitOperands() >= 2 &&
                Prev.getOperand(0).isReg() && Prev.getOperand(1).isReg() &&
                Prev.getOperand(0).getReg() == Dst &&
                Prev.getOperand(1).getReg() == Dst) {
              if (Look == B) {
                Prev.eraseFromParent();
                ++canceled;
                break;
              }
              Prev.eraseFromParent();
              --Look;
              ++canceled;
              continue;
            }
            // Stop if Prev touches Dst in any way.
            bool Touches = false;
            for (const MachineOperand &MO : Prev.operands())
              if (MO.isReg() && MO.getReg() == Dst) { Touches = true; break; }
            if (Touches) break;
            if (Look == B) break;
            --Look;
          }
        }

        int kEff = k - canceled;
        if (kEff == 0) {
          MIB->eraseFromParent();
          Changed = true;
          continue;
        }

        DebugLoc DL = MIB->getDebugLoc();
        for (int i = 0; i < kEff; ++i)
          BuildMI(MBB, MIB->getIterator(), DL, TII.get(StepOpcode), Dst)
              .addReg(Dst);

        LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                   dbgs() << "     With: " << kEff
                          << (StepOpcode == Z80::INC16r ? " * INC16r " : " * DEC16r ")
                          << TRI->getName(Dst) << " (canceled " << canceled << ")\n");

        MIB->eraseFromParent();
        Changed = true;
        continue;
      }
      case Z80::LD8r0:
      case Z80::LD8ri:
      case Z80::LD8pi:
      case Z80::LD8oi:
      case Z80::ADD8ai:
      case Z80::ADC8ai:
      case Z80::SUB8ai:
      case Z80::SBC8ai:
      case Z80::AND8ai:
      case Z80::XOR8ai:
      case Z80::OR8ai:
      case Z80::CP8ai:
      case Z80::TST8ai: {
        MachineOperand *ImmMO;
        RegVal ImmVal;
        if (Opc == Z80::LD8r0) {
          if (DstReg == Z80::A)
            break;
          ImmMO = nullptr;
          ImmVal = {0, DstReg, *TRI};
        } else {
          ImmMO = &MIB->getOperand(MIB->getNumExplicitOperands() - 1);
          ImmVal = {*ImmMO, Z80::A, *TRI};
        }
        for (MCRegister SrcReg = Z80::NoRegister + 1;
             SrcReg != Z80::NUM_TARGET_REGS; SrcReg = SrcReg + 1) {
          if (!RegVals[SrcReg].matches(ImmVal))
            continue;
          unsigned NewOpc = Z80::INSTRUCTION_LIST_END;
          switch (Opc) {
          default:
            llvm_unreachable("Unexpected opcode");
          case Z80::LD8r0:
          case Z80::LD8ri:
            if (Z80::G8RegClass.contains(DstReg) &&
                Z80::G8RegClass.contains(SrcReg))
              NewOpc = Z80::LD8gg;
            else if (Z80::X8RegClass.contains(DstReg) &&
                     Z80::X8RegClass.contains(SrcReg))
              NewOpc = Z80::LD8xx;
            else if (Z80::Y8RegClass.contains(DstReg) &&
                     Z80::Y8RegClass.contains(SrcReg))
              NewOpc = Z80::LD8yy;
            break;
          case Z80::LD8pi:
            if (Z80::G8RegClass.contains(SrcReg))
              NewOpc = Z80::LD8pg;
            break;
          case Z80::LD8oi:
            if (Z80::G8RegClass.contains(SrcReg))
              NewOpc = Z80::LD8og;
            break;
          case Z80::ADD8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::ADD8ar;
            break;
          case Z80::ADC8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::ADC8ar;
            break;
          case Z80::SUB8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::SUB8ar;
            break;
          case Z80::SBC8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::SBC8ar;
            break;
          case Z80::AND8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::AND8ar;
            break;
          case Z80::XOR8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80::XOR8ar;
            break;
          case Z80:: OR8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80:: OR8ar;
            break;
          case Z80:: CP8ai:
            if (Z80::R8RegClass.contains(SrcReg))
              NewOpc = Z80:: CP8ar;
            break;
          case Z80::TST8ai:
            if (Z80::G8RegClass.contains(SrcReg))
              NewOpc = Z80::TST8ag;
            break;
          }
          if (NewOpc == Z80::INSTRUCTION_LIST_END)
            continue;
          MIB->setDesc(TII.get(NewOpc));
          if (ImmMO) {
            ImmMO->ChangeToRegister(SrcReg, /*isDef=*/false, /*isImp=*/false,
                                    /*isKill=*/reuse(SrcReg));
            break;
          }
          assert(Opc == Z80::LD8r0);
          MIB.addReg(SrcReg, getKillRegState(reuse(SrcReg)));
          int ImpDefIdx = MIB->findRegisterDefOperandIdx(Z80::F, TRI, true);
          if (ImpDefIdx >= 0)
            MIB->removeOperand(ImpDefIdx);
          break;
        }
        break;
      }
      case Z80::LD24r0:
      case Z80::LD24r_1:
        if (DstReg != Z80::UHL)
          break;
        if (!LiveUnits.available(Z80::F)) {
          MIB->setDesc(TII.get(Z80::LD24ri));
          MIB.addImm(Opc == Z80::LD24r0 ? 0 : -1);
          Changed = true;
          break;
        }
        if (!(KnownFlagsMask & CarryFlag) ||
            ((Opc == Z80::LD24r0) ^ !(KnownFlagsVal & CarryFlag))) {
          // Expansion sets carry before subtracting UHL from itself. A later
          // subtraction can reuse the resulting carry definition.
          MIB.addReg(Z80::F, RegState::ImplicitDefine | RegState::Dead);
          Changed = true;
          break;
        }
        LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                   dbgs() << "     With: ");
        MIB->setDesc(TII.get(Z80::SBC24aa));
        MIB->getOperand(0).setImplicit();
        // Constant loads have only a destination operand. The subtraction
        // introduces a flag definition and consumes the known carry.
        MIB.addReg(Z80::F, RegState::ImplicitDefine | RegState::Dead);
        MIB.addReg(DstReg, RegState::Implicit | RegState::Undef);
        MIB.addReg(Z80::F, RegState::Implicit | getKillRegState(reuse(Z80::F)));
        break;
      case Z80::SLA8g:
        if (DstReg != Z80::A || !LiveUnits.available(Z80::F))
          break;
        LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                   dbgs() << "     With: ");
        MIB->setDesc(TII.get(Z80::ADD8ar));
        MIB->untieRegOperand(1);
        MIB->getOperand(0).setImplicit();
        MIB->getOperand(1).setImplicit();
        MIB.addReg(DstReg, getKillRegState(MIB->getOperand(1).isKill()));
        break;
      case Z80::RLC8g:
      case Z80::RRC8g:
      case Z80:: RL8g:
      case Z80:: RR8g:
        if (DstReg != Z80::A || !LiveUnits.available(Z80::F))
          break;
        switch (Opc) {
        case Z80::RLC8g: Opc = Z80::RLCA; break;
        case Z80::RRC8g: Opc = Z80::RRCA; break;
        case Z80:: RL8g: Opc = Z80:: RLA; break;
        case Z80:: RR8g: Opc = Z80:: RRA; break;
        }
        LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                   dbgs() << "     With: ");
        MIB->setDesc(TII.get(Opc));
        MIB->getOperand(0).setImplicit();
        MIB->getOperand(1).setImplicit();
        break;
      case Z80::Sub16ao:
      case Z80::Sub24ao:
      case Z80::Cmp16ao:
      case Z80::Cmp24ao: {
        if (!(~KnownFlagsVal & KnownFlagsMask & CarryFlag))
          break;
        unsigned SubOpc, AddOpc;
        switch (Opc) {
        case Z80::Sub16ao:
        case Z80::Cmp16ao:
          SubOpc = Z80::SBC16ao;
          AddOpc = Z80::ADD16ao;
          break;
        case Z80::Sub24ao:
        case Z80::Cmp24ao:
          SubOpc = Z80::SBC24ao;
          AddOpc = Z80::ADD24ao;
          break;
        }
        LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                   dbgs() << "     With: ");
        MIB->setDesc(TII.get(SubOpc));
        MIB.addReg(Z80::F, RegState::Implicit | getKillRegState(reuse(Z80::F)));
        switch (Opc) {
        case Z80::Cmp16ao:
        case Z80::Cmp24ao:
          MIB.addReg(DstReg, RegState::ImplicitDefine);
          if (LiveUnits.available(DstReg))
            break;
          MachineOperand &SrcMO = MIB->getOperand(0);
          MIB = BuildMI(MBB, I, MIB->getDebugLoc(), TII.get(AddOpc), DstReg)
                    .addReg(DstReg).add(SrcMO);
          SrcMO.setIsKill(false);
          break;
        }
        break;
      }
      }

      if (RegVals[DstReg].matches(DstVal)) {
        LLVM_DEBUG(dbgs() << "Erasing redundant: "; MIB->dump());
        MIB->eraseFromParent();
        reuse(DstReg);
        Changed = true;
        continue;
      }

      bool NeedInc = RegVals[DstReg].matches(DstVal, -1);
      if (NeedInc || RegVals[DstReg].matches(DstVal, +1)) {
        unsigned NewOpc = Z80::INSTRUCTION_LIST_END;
        switch (TRI->getRegSizeInBits(*TRI->getMinimalPhysRegClass(DstReg))) {
        default:
          llvm_unreachable("Unknown register width");
        case 8:
          if (!LiveUnits.available(Z80::F))
            break;
          NewOpc = NeedInc ? Z80::INC8r : Z80::DEC8r;
          break;
        case 16:
          NewOpc = NeedInc ? Z80::INC16r : Z80::DEC16r;
          break;
        case 24:
          NewOpc = NeedInc ? Z80::INC24r : Z80::DEC24r;
          break;
        }
        if (NewOpc != Z80::INSTRUCTION_LIST_END) {
          LLVM_DEBUG(dbgs() << "Replacing: "; MIB->dump();
                     dbgs() << "     With: ");
          // Constant-producing pseudos can have no source operand after dead
          // flag removal. Build the tied instruction with its own operands.
          auto Step = BuildMI(MBB, MIB->getIterator(), MIB->getDebugLoc(),
                              TII.get(NewOpc), DstReg)
                          .addReg(DstReg, getKillRegState(reuse(DstReg)));
          Step->setFlags(MIB->getFlags());
          MIB->eraseFromParent();
          MIB = Step;
          Changed = true;
        }
      }

      // Update killed uses after reuse and before clobbering defs.
      updateDeadOrKilledBy(MIB, &MachineOperand::isKill);

      // Get KnownFlags before clobbering defs.
      KnownFlags KnownFlags =
          getKnownFlags(*MIB, KnownFlagsVal, KnownFlagsMask);

      for (MachineOperand &MO : MIB->operands()) {
        if (MO.isReg() && MO.isDef() &&
            !(DstReg.isValid() && MO.isImplicit() &&
              TRI->isSuperRegister(DstReg, MO.getReg())))
          clobber<MCRegAliasIterator>(MO.getReg(), true);
        else if (MO.isRegMask())
          for (MCRegister Reg = Z80::NoRegister + 1;
               Reg != Z80::NUM_TARGET_REGS; Reg = Reg + 1)
            if (MO.clobbersPhysReg(Reg))
              assign(Reg);
      }

      if (KnownFlags)
        assign(Z80::F, KnownFlags.getKnownVal(KnownFlagsVal),
               KnownFlags.getKnownMask(KnownFlagsMask));

      if (DstVal.valid()) {
        clobber<MCSuperRegIterator>(DstReg, false);
        RegVals[DstReg] = DstVal;
        for (MCSubRegIndexIterator SRII(DstReg, TRI); SRII.isValid(); ++SRII)
          assign(SRII.getSubReg(), DstVal, SRII.getSubRegIndex());
      }

      // Update Dead Defs after reuse and after clobbering defs.
      updateDeadOrKilledBy(MIB, &MachineOperand::isDead);

      debug(*MIB);
    }
  }
  for (auto &BB : MF)
    for (auto &MI : llvm::make_early_inc_range(BB))
      Changed |= foldAccumulatorSave(MI, TII, *TRI);
  Changed |= splitConstantHL(MF, *TRI);
  Changed |= shareAbsoluteStoreAddresses(MF);
  return deferIndexFrame(MF, *TRI) || Changed;
}

char Z80MachineLateOptimization::ID = 0;
INITIALIZE_PASS(Z80MachineLateOptimization, DEBUG_TYPE,
                "Optimize Z80 machine instrs after regselect", false, false)

FunctionPass *llvm::createZ80MachineLateOptimizationPass() {
  return new Z80MachineLateOptimization();
}
