//=== lib/CodeGen/GlobalISel/Z80PostLegalizerCombiner.cpp -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass does combining of machine instructions at the generic MI level,
// after the legalizer.
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/CodeGen/GlobalISel/CSEInfo.h"
#include "llvm/CodeGen/GlobalISel/Combiner.h"
#include "llvm/CodeGen/GlobalISel/CombinerHelper.h"
#include "llvm/CodeGen/GlobalISel/CombinerInfo.h"
#include "llvm/CodeGen/GlobalISel/GIMatchTableExecutorImpl.h"
#include "llvm/CodeGen/GlobalISel/GISelValueTracking.h"
#include "llvm/CodeGen/GlobalISel/MachineIRBuilder.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Target/TargetMachine.h"

#define DEBUG_TYPE "z80-postlegalizer-combiner"

using namespace llvm;

static cl::opt<bool> ReuseByteOffsets(
    "z80-reuse-byte-offsets", cl::Hidden, cl::init(true),
    cl::desc("Reuse advanced byte offsets for address construction and PHIs"));

#define GET_GICOMBINER_DEPS
#include "Z80GenPostLegalizeGICombiner.inc"
#undef GET_GICOMBINER_DEPS

namespace {

#define GET_GICOMBINER_TYPES
#include "Z80GenPostLegalizeGICombiner.inc"
#undef GET_GICOMBINER_TYPES

class Z80PostLegalizerCombinerImpl : public Combiner {
protected:
  const CombinerHelper Helper;
  const Z80PostLegalizerCombinerImplRuleConfig &RuleConfig;
  const Z80Subtarget &STI;
  GISelValueTracking &ValueTracking;

public:
  Z80PostLegalizerCombinerImpl(
      MachineFunction &MF, CombinerInfo &CInfo, const TargetPassConfig *TPC,
      GISelValueTracking &VT, GISelCSEInfo *CSEInfo,
      const Z80PostLegalizerCombinerImplRuleConfig &RuleConfig,
      const Z80Subtarget &STI, MachineDominatorTree *MDT,
      const LegalizerInfo *LI);

  static const char *getName() { return "Z80PostLegalizerCombiner"; }

  bool tryCombineAll(MachineInstr &I) const override;

private:
  bool tryCombineAllImpl(MachineInstr &I) const;
#define GET_GICOMBINER_CLASS_MEMBERS
#include "Z80GenPostLegalizeGICombiner.inc"
#undef GET_GICOMBINER_CLASS_MEMBERS
};

#define GET_GICOMBINER_IMPL
#include "Z80GenPostLegalizeGICombiner.inc"
#undef GET_GICOMBINER_IMPL

bool Z80PostLegalizerCombinerImpl::tryCombineAll(MachineInstr &I) const {
  unsigned Opc = I.getOpcode();
  if (Opc == TargetOpcode::G_UNMERGE_VALUES &&
      (I.getNumExplicitDefs() == 2 || I.getNumExplicitDefs() == 3) &&
      MRI.getType(I.getOperand(0).getReg()) == LLT::scalar(8) &&
      MRI.getType(I.getOperand(I.getNumExplicitDefs()).getReg()) ==
          LLT::scalar(I.getNumExplicitDefs() * 8)) {
    unsigned Bytes = I.getNumExplicitDefs();
    auto *Shift = getDefIgnoringCopies(I.getOperand(Bytes).getReg(), MRI);
    if (Shift && (Shift->getOpcode() == TargetOpcode::G_SHL ||
                  Shift->getOpcode() == TargetOpcode::G_LSHR ||
                  Shift->getOpcode() == TargetOpcode::G_ASHR)) {
      auto Amount = getIConstantVRegValWithLookThrough(
          Shift->getOperand(2).getReg(), MRI);
      if (Amount && !Amount->Value.isZero() &&
          Amount->Value.ult(Bytes * 8) && Amount->Value.urem(8) == 0) {
        B.setInstrAndDebugLoc(I);
        LLT Byte = LLT::scalar(8);
        auto Parts = B.buildUnmerge(Byte, Shift->getOperand(1).getReg());
        unsigned Offset = Amount->Value.getZExtValue() / 8;
        Register Fill =
            Shift->getOpcode() == TargetOpcode::G_ASHR
                ? B.buildAShr(Byte, Parts.getReg(Bytes - 1),
                              B.buildConstant(Byte, 7)).getReg(0)
                : B.buildConstant(Byte, 0).getReg(0);
        for (unsigned N = 0; N != Bytes; ++N) {
          int From = Shift->getOpcode() == TargetOpcode::G_SHL
                         ? int(N) - int(Offset)
                         : int(N + Offset);
          B.buildCopy(I.getOperand(N).getReg(),
                      From >= 0 && unsigned(From) < Bytes ? Parts.getReg(From)
                                                        : Fill);
        }
        Observer.erasingInstr(I);
        I.eraseFromParent();
        return true;
      }
    }
  }
  if (Opc == TargetOpcode::G_ASHR &&
      MRI.getType(I.getOperand(0).getReg()) == LLT::scalar(8)) {
    Register Src = I.getOperand(1).getReg();
    auto *Left = getOpcodeDef(TargetOpcode::G_SHL, Src, MRI);
    if (Left && MRI.hasOneNonDBGUse(Src)) {
      auto Count = getIConstantVRegVal(I.getOperand(2).getReg(), MRI);
      auto LCount = getIConstantVRegVal(Left->getOperand(2).getReg(), MRI);
      if (Count && LCount && Count->uge(3) && Count->ult(7) &&
          *LCount == Count->getZExtValue()) {
        // Flipping the sign bit biases the field into unsigned order.
        // Subtracting that bias recovers the signed byte in three ALU
        // operations including the mask, independent of the field width.
        unsigned Sign = 0x80 >> Count->getZExtValue();
        LLT Byte = LLT::scalar(8);
        B.setInstrAndDebugLoc(I);
        auto Bias = B.buildConstant(Byte, Sign);
        auto Field = B.buildAnd(Byte, Left->getOperand(1).getReg(),
                                B.buildConstant(Byte, 2 * Sign - 1));
        auto Biased = B.buildXor(Byte, Field, Bias);
        B.buildSub(I.getOperand(0).getReg(), Biased, Bias);
        Observer.erasingInstr(I);
        I.eraseFromParent();
        return true;
      }
    }
  }
  if ((Opc == TargetOpcode::G_FSHL || Opc == TargetOpcode::G_FSHR) &&
      I.getOperand(1).getReg() == I.getOperand(2).getReg()) {
    B.setInstrAndDebugLoc(I);
    B.buildInstr(Opc == TargetOpcode::G_FSHL ? TargetOpcode::G_ROTL
                                             : TargetOpcode::G_ROTR,
                 {I.getOperand(0).getReg()},
                 {I.getOperand(1).getReg(), I.getOperand(3).getReg()});
    Observer.erasingInstr(I);
    I.eraseFromParent();
    return true;
  }
  bool Rotate = Opc == TargetOpcode::G_ROTL || Opc == TargetOpcode::G_ROTR;
  if ((Opc == TargetOpcode::G_SHL || Opc == TargetOpcode::G_LSHR ||
       Opc == TargetOpcode::G_ASHR || Rotate) &&
      MRI.getType(I.getOperand(0).getReg()) == LLT::scalar(8) &&
      !I.getMF()->getFunction().hasMinSize() &&
      !getIConstantVRegValWithLookThrough(I.getOperand(2).getReg(), MRI)) {
    // Byte shifts are legal, including the counted loop used for size.
    // For speed, test each count bit once instead of looping per shifted bit.
    // Keeping this choice out of legalization lets generic combines narrow
    // word operations to byte shifts after the unused lanes are exposed.
    B.setInstrAndDebugLoc(I);
    LLT Byte = LLT::scalar(8);
    Register Value = I.getOperand(1).getReg();
    Register Amount = I.getOperand(2).getReg();
    auto One = B.buildConstant(Byte, 1);
    auto Zero = B.buildConstant(Byte, 0);
    for (unsigned Step : {4u, 2u, 1u}) {
      Register Shifted = Value;
      if (Rotate)
        Shifted =
            B.buildInstr(Opc, {Byte}, {Value, B.buildConstant(Byte, Step)})
                .getReg(0);
      else
        for (unsigned N = 0; N != Step; ++N)
          Shifted = B.buildInstr(Opc, {Byte}, {Shifted, One}).getReg(0);
      auto Bit = B.buildAnd(Byte, Amount, B.buildConstant(Byte, Step));
      auto Test = B.buildICmp(CmpInst::ICMP_NE, LLT::scalar(1), Bit, Zero);
      Value = B.buildSelect(Byte, Test, Shifted, Value).getReg(0);
    }
    B.buildCopy(I.getOperand(0).getReg(), Value);
    Observer.erasingInstr(I);
    I.eraseFromParent();
    return true;
  }
  if (I.getOpcode() == TargetOpcode::G_ICMP &&
      MRI.getType(I.getOperand(2).getReg()) == LLT::scalar(16) &&
      ValueTracking.getKnownBits(I.getOperand(2).getReg())
              .countMinLeadingZeros() >= 8 &&
      ValueTracking.getKnownBits(I.getOperand(3).getReg())
              .countMinLeadingZeros() >= 8) {
    // Both words hold unsigned bytes, so their low lanes determine the result.
    // Signed word ordering also matches unsigned byte ordering in this range.
    B.setInstrAndDebugLoc(I);
    auto Left = B.buildTrunc(LLT::scalar(8), I.getOperand(2).getReg());
    auto Right = B.buildTrunc(LLT::scalar(8), I.getOperand(3).getReg());
    auto Pred = ICmpInst::getUnsignedPredicate(
        static_cast<CmpInst::Predicate>(I.getOperand(1).getPredicate()));
    B.buildICmp(Pred, I.getOperand(0).getReg(), Left, Right);
    Observer.erasingInstr(I);
    I.eraseFromParent();
    return true;
  }
  if (I.getOpcode() == TargetOpcode::G_SELECT && !STI.hasEZ80Ops() &&
      MRI.getType(I.getOperand(0).getReg()) == LLT::scalar(16)) {
    auto True = getIConstantVRegVal(I.getOperand(2).getReg(), MRI);
    auto False = getIConstantVRegVal(I.getOperand(3).getReg(), MRI);
    if (True && False) {
      APInt Difference = *True ^ *False;
      if (!Difference.isZero() &&
          (Difference.isIntN(8) || Difference.getLoBits(8).isZero())) {
        // Keep the common byte outside the select. Only the changing byte
        // needs conditional definitions, releasing the other lane of both
        // input pairs before register allocation.
        unsigned Shift = Difference.isIntN(8) ? 0 : 8;
        B.setInstrAndDebugLoc(I);
        LLT Byte = LLT::scalar(8);
        auto T = B.buildConstant(Byte, True->lshr(Shift).trunc(8));
        auto F = B.buildConstant(Byte, False->lshr(Shift).trunc(8));
        auto Selected = B.buildSelect(Byte, I.getOperand(1).getReg(), T, F);
        auto Common = B.buildConstant(Byte, True->lshr(8 - Shift).trunc(8));
        Register Low = Shift ? Common.getReg(0) : Selected.getReg(0);
        Register High = Shift ? Selected.getReg(0) : Common.getReg(0);
        B.buildMergeValues(I.getOperand(0).getReg(), {Low, High});
        Observer.erasingInstr(I);
        I.eraseFromParent();
        return true;
      }
    }
  }
  return tryCombineAllImpl(I);
}

Z80PostLegalizerCombinerImpl::Z80PostLegalizerCombinerImpl(
    MachineFunction &MF, CombinerInfo &CInfo, const TargetPassConfig *TPC,
    GISelValueTracking &VT, GISelCSEInfo *CSEInfo,
    const Z80PostLegalizerCombinerImplRuleConfig &RuleConfig,
    const Z80Subtarget &STI, MachineDominatorTree *MDT, const LegalizerInfo *LI)
    : Combiner(MF, CInfo, &VT, CSEInfo),
      Helper(Observer, B, /*IsPreLegalize*/ false, &VT, MDT, LI),
      RuleConfig(RuleConfig), STI(STI), ValueTracking(VT),
#define GET_GICOMBINER_CONSTRUCTOR_INITS
#include "Z80GenPostLegalizeGICombiner.inc"
#undef GET_GICOMBINER_CONSTRUCTOR_INITS
{
}

class Z80PostLegalizerCombiner : public MachineFunctionPass {
public:
  static char ID;

  Z80PostLegalizerCombiner(bool IsOptNone = false);

  StringRef getPassName() const override {
    return "Z80 Post-Legalizer Combiner";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;

  void getAnalysisUsage(AnalysisUsage &AU) const override;

private:
  bool IsOptNone;
  Z80PostLegalizerCombinerImplRuleConfig RuleConfig;
};
} // end anonymous namespace

void Z80PostLegalizerCombiner::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<TargetPassConfig>();
  AU.setPreservesCFG();
  getSelectionDAGFallbackAnalysisUsage(AU);
  AU.addRequired<GISelValueTrackingAnalysisLegacy>();
  AU.addPreserved<GISelValueTrackingAnalysisLegacy>();
  if (!IsOptNone) {
    AU.addRequired<MachineDominatorTreeWrapperPass>();
    AU.addPreserved<MachineDominatorTreeWrapperPass>();
  }
  MachineFunctionPass::getAnalysisUsage(AU);
}

Z80PostLegalizerCombiner::Z80PostLegalizerCombiner(bool IsOptNone)
    : MachineFunctionPass(ID), IsOptNone(IsOptNone) {
  if (!RuleConfig.parseCommandLineOption())
    report_fatal_error("Invalid rule identifier");
  initializeZ80PostLegalizerCombinerPass(*PassRegistry::getPassRegistry());
}

// Complementary shifts of the same byte put the retained fields in
// disjoint positions of one rotation. Each field must either mask off
// the wrapped bits or contribute directly to the combined mask.
static bool shareByteFields(MachineFunction &MF) {
  struct Field {
    MachineInstr *Shift;
    MachineInstr *User;
    unsigned Mask;
    bool Masked;
  };
  auto &MRI = MF.getRegInfo();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  bool Changed = false;
  SmallDenseMap<std::pair<Register, unsigned>, Field, 4> Fields;
  for (auto &MBB : MF) {
    Fields.clear();
    for (auto &MI : make_early_inc_range(MBB)) {
      if (MI.isCall() || MI.isInlineAsm()) {
        Fields.clear();
        continue;
      }
      unsigned Opc = MI.getOpcode();
      if (Opc != TargetOpcode::G_SHL && Opc != TargetOpcode::G_LSHR)
        continue;
      Register Dst = MI.getOperand(0).getReg();
      if (MRI.getType(Dst) != LLT::scalar(8))
        continue;
      auto *User = MRI.getOneNonDBGUser(Dst);
      auto C = getIConstantVRegVal(MI.getOperand(2).getReg(), MRI);
      if (!User || !C || C->isZero() || C->uge(8))
        continue;

      bool Left = Opc == TargetOpcode::G_SHL;
      unsigned Count = C->getZExtValue();
      unsigned Mask = Left ? (0xff << Count) & 255 : 0xff >> Count;
      bool Masked = false;
      if (User->getOpcode() == TargetOpcode::G_AND &&
          User->getOperand(1).getReg() == Dst) {
        auto M = getIConstantVRegVal(User->getOperand(2).getReg(), MRI);
        if (!M)
          continue;
        Masked = (M->getZExtValue() & ~Mask) == 0;
        Mask &= M->getZExtValue();
        User = MRI.getOneNonDBGUser(User->getOperand(0).getReg());
      }
      if (!Masked && (!User || User->getOpcode() != TargetOpcode::G_OR))
        continue;

      auto Key =
          std::make_pair(MI.getOperand(1).getReg(), Left ? Count : 8 - Count);
      auto [It, Inserted] =
          Fields.try_emplace(Key, Field{&MI, User, Mask, Masked});
      if (Inserted || It->second.Shift->getOpcode() == Opc)
        continue;
      Field Other = It->second;
      bool Join =
          User && User == Other.User && User->getOpcode() == TargetOpcode::G_OR;
      if (!Join && !(Masked && Other.Masked))
        continue;

      Register Rotated = Other.Shift->getOperand(0).getReg();
      Other.Shift->setDesc(
          TII.get(Left ? TargetOpcode::G_ROTR : TargetOpcode::G_ROTL));
      Other.Shift->clearFlags(MachineInstr::NoUWrap | MachineInstr::NoSWrap |
                              MachineInstr::IsExact);
      MRI.markUsesInDebugValueAsUndef(Rotated);
      MRI.markUsesInDebugValueAsUndef(Dst);
      if (Join) {
        MachineIRBuilder B(*User);
        auto Bits = B.buildConstant(LLT::scalar(8), Mask | Other.Mask);
        User->setDesc(TII.get(TargetOpcode::G_AND));
        User->clearFlags(MachineInstr::Disjoint);
        User->getOperand(1).setReg(Rotated);
        User->getOperand(2).setReg(Bits.getReg(0));
      }
      MRI.replaceRegWith(Dst, Rotated);
      Fields.erase(It);
      MI.eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

// A byte rotate costs one instruction per bit. Consecutive rotations of
// the same input can often advance one bit at a time, even when the shortest
// direction from the original value changes halfway through the byte.
static bool reuseByteRotates(MachineFunction &MF) {
  auto &MRI = MF.getRegInfo();
  bool Changed = false;
  for (auto &MBB : MF) {
    Register Base, Previous;
    unsigned Last = 0;
    for (auto &MI : MBB) {
      if (MI.isCall() || MI.isInlineAsm()) {
        Base = Register();
        continue;
      }
      unsigned Opc = MI.getOpcode();
      if ((Opc != TargetOpcode::G_ROTL && Opc != TargetOpcode::G_ROTR) ||
          MRI.getType(MI.getOperand(0).getReg()) != LLT::scalar(8))
        continue;
      auto C = getIConstantVRegVal(MI.getOperand(2).getReg(), MRI);
      if (!C)
        continue;
      Register Src = MI.getOperand(1).getReg();
      unsigned Count = C->getZExtValue() & 7;
      if (Opc == TargetOpcode::G_ROTR)
        Count = -Count & 7;
      unsigned Step = (Count - Last) & 7;
      if (Src == Base && Count > 1 && Count < 7 && (Step == 1 || Step == 7)) {
        MachineIRBuilder B(MI);
        auto Amount = B.buildConstant(
            LLT::scalar(8), Opc == TargetOpcode::G_ROTR ? 8 - Step : Step);
        MI.getOperand(1).setReg(Previous);
        MI.getOperand(2).setReg(Amount.getReg(0));
        Changed = true;
      }
      Base = Src;
      Previous = MI.getOperand(0).getReg();
      Last = Count;
    }
  }
  return Changed;
}

// Legalization can expose a word PHI whose incoming values are extended
// bytes and whose users only read the low byte. Keep the recurrence at byte
// width so that address updates can feed the next iteration directly.
static bool narrowBytePhi(MachineInstr &MI, MachineRegisterInfo &MRI) {
  Register Dst = MI.getOperand(0).getReg();
  if (MRI.getType(Dst) != LLT::scalar(16) || MRI.use_nodbg_empty(Dst))
    return false;
  SmallVector<MachineInstr *, 4> Truncs;
  for (MachineInstr &Use : MRI.use_nodbg_instructions(Dst)) {
    if (Use.getOpcode() != TargetOpcode::G_TRUNC ||
        MRI.getType(Use.getOperand(0).getReg()) != LLT::scalar(8))
      return false;
    Truncs.push_back(&Use);
  }

  SmallVector<MachineInstr *, 4> Exts;
  for (unsigned I = 1, E = MI.getNumExplicitOperands(); I < E; I += 2) {
    auto *Def = MRI.getVRegDef(MI.getOperand(I).getReg());
    if (!Def ||
        (Def->getOpcode() != TargetOpcode::G_ZEXT &&
         Def->getOpcode() != TargetOpcode::G_SEXT &&
         Def->getOpcode() != TargetOpcode::G_ANYEXT) ||
        MRI.getType(Def->getOperand(1).getReg()) != LLT::scalar(8))
      return false;
    Exts.push_back(Def);
  }

  MRI.markUsesInDebugValueAsUndef(Dst);
  MRI.setType(Dst, LLT::scalar(8));
  for (auto [I, Ext] : enumerate(Exts)) {
    MI.getOperand(2 * I + 1).setReg(Ext->getOperand(1).getReg());
    if (MRI.use_empty(Ext->getOperand(0).getReg()))
      Ext->eraseFromParent();
  }
  for (auto *Trunc : Truncs) {
    MRI.replaceRegWith(Trunc->getOperand(0).getReg(), Dst);
    Trunc->eraseFromParent();
  }
  return true;
}

/// Reuse preceding byte updates in address construction and PHI inputs.
/// Equivalent truncations share a base, and additions wrap at byte width.
/// Address uses require local single-use values. PHI inputs can also use
/// values from dominating blocks. Preserve memory-operation order.
static bool reuseByteOffsets(MachineFunction &MF, MachineDominatorTree &MDT) {
  auto &MRI = MF.getRegInfo();
  struct Offset {
    MachineInstr *MI;
    int64_t Amount;
    bool SingleUse;
    unsigned Order;
  };
  DenseMap<Register, SmallVector<Offset, 8>> Offsets;
  SmallVector<std::pair<Register, Offset>, 16> Inputs;
  bool Changed = false;
  // Removing a truncation can invalidate the end of MBB.phis().
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (MI.getOpcode() != TargetOpcode::G_PHI)
        break;
      Changed |= narrowBytePhi(MI, MRI);
    }
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (MI.getOpcode() != TargetOpcode::G_ADD ||
          MRI.getType(MI.getOperand(0).getReg()) != LLT::scalar(8))
        continue;
      auto C = getIConstantVRegValWithLookThrough(MI.getOperand(2).getReg(), MRI);
      if (!C || C->Value.isZero() || !C->Value.isSignedIntN(6))
        continue;
      Register Base = getSrcRegIgnoringCopies(MI.getOperand(1).getReg(), MRI);
      auto *Def = MRI.getVRegDef(Base);
      if (Def && Def->getOpcode() == TargetOpcode::G_TRUNC)
        Base = getSrcRegIgnoringCopies(Def->getOperand(1).getReg(), MRI);
      auto &Choices = Offsets[Base];
      Offset Item{&MI, C->Value.getSExtValue(),
                  MRI.hasOneNonDBGUse(MI.getOperand(0).getReg()),
                  unsigned(Choices.size())};
      Choices.push_back(Item);
      Register Result = MI.getOperand(0).getReg();
      if (Inputs.size() < 128 &&
          llvm::any_of(MRI.use_nodbg_instructions(Result), [](const auto &Use) {
            return Use.getOpcode() == TargetOpcode::G_PHI ||
                   Use.getOpcode() == TargetOpcode::G_MERGE_VALUES;
          }))
        Inputs.emplace_back(Base, Item);
    }
  SmallVector<MachineInstr *, 16> Updated;
  for (auto [Base, Input] : Inputs) {
    auto &MI = *Input.MI;
    Register Result = MI.getOperand(0).getReg();
    bool PhiInput = llvm::all_of(
        MRI.use_nodbg_instructions(Result), [](const MachineInstr &Use) {
          return Use.getOpcode() == TargetOpcode::G_PHI;
        });
    if (!PhiInput && !MRI.hasOneNonDBGUse(Result))
      continue;
    MachineInstr *Best = nullptr;
    int64_t Delta = Input.Amount;
    // A large dispatch can exhaust the search budget in unrelated handlers.
    // Include recent updates next to the use as well as the early dominators.
    ArrayRef<Offset> Choices = Offsets.find(Base)->second;
    auto Early = Choices.take_front(32);
    auto Recent = Choices.take_front(Input.Order)
                      .drop_front(std::min<unsigned>(Input.Order, Early.size()))
                      .take_back(32);
    for (const auto &Candidate : llvm::concat<const Offset>(Early, Recent)) {
      // Positions remain stable until the later sinking walk. Same-block
      // dominance can use their order instead of scanning the block again
      // for every pair of candidate additions.
      if (Candidate.MI->getParent() == MI.getParent()) {
        if (Candidate.Order >= Input.Order)
          continue;
      } else if (!PhiInput ||
                 !MDT.dominates(Candidate.MI->getParent(), MI.getParent()))
        continue;
      if (!PhiInput && !Candidate.SingleUse)
        continue;
      int64_t Distance = Input.Amount - Candidate.Amount;
      if (std::abs(Distance) < std::abs(Delta)) {
        Best = Candidate.MI;
        Delta = Distance;
      }
    }
    if (!Best)
      continue;
    // Byte legalization flattens offsets through wider additions. Restore
    // the useful dependency after combining, so an exit no longer keeps
    // the original address alive throughout a partially consumed group.
    Best->clearFlags(MachineInstr::NoUWrap | MachineInstr::NoSWrap);
    MI.clearFlags(MachineInstr::NoUWrap | MachineInstr::NoSWrap);
    MachineIRBuilder B(MI);
    auto Amount = B.buildConstant(LLT::scalar(8), Delta);
    MI.getOperand(1).setReg(Best->getOperand(0).getReg());
    MI.getOperand(2).setReg(Amount.getReg(0));
    Updated.push_back(&MI);
    Changed = true;
  }
  // Place chained updates after accesses to their preceding values to avoid
  // overlapping cursor lifetimes. Sink pure byte arithmetic to its first local
  // observer, stopping at calls and control flow.
  for (auto *MI : llvm::reverse(Updated)) {
    auto &MBB = *MI->getParent();
    auto Stop = std::next(MI->getIterator());
    Register Result = MI->getOperand(0).getReg();
    unsigned Budget = 32;
    while (Stop != MBB.end() && Budget--) {
      if (Stop->isCall() || Stop->isInlineAsm() || Stop->isTerminator() ||
          Stop->readsRegister(Result, nullptr))
        break;
      ++Stop;
    }
    if (Stop != std::next(MI->getIterator()))
      MBB.splice(Stop, &MBB, MI->getIterator());
  }
  return Changed;
}

bool Z80PostLegalizerCombiner::runOnMachineFunction(MachineFunction &MF) {
  if (MF.getProperties().hasFailedISel())
    return false;

  auto &TPC = getAnalysis<TargetPassConfig>();
  const Function &F = MF.getFunction();
  bool EnableOpt =
      MF.getTarget().getOptLevel() != CodeGenOptLevel::None && !skipFunction(F);

  GISelValueTracking *VT =
      &getAnalysis<GISelValueTrackingAnalysisLegacy>().get(MF);
  MachineDominatorTree *MDT = nullptr;
  if (!IsOptNone)
    MDT = &getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();

  const Z80Subtarget &ST = MF.getSubtarget<Z80Subtarget>();
  const auto *LI = ST.getLegalizerInfo();

  CombinerInfo CInfo(/*AllowIllegalOps*/ true, /*ShouldLegalizeIllegal*/ false,
                     /*LegalizerInfo*/ nullptr, EnableOpt, F.hasOptSize(),
                     F.hasMinSize());

  Z80PostLegalizerCombinerImpl Impl(MF, CInfo, &TPC, *VT,
                                    /*CSEInfo*/ nullptr, RuleConfig, ST, MDT,
                                    LI);
  bool Changed = Impl.combineMachineInstrs();
  if (EnableOpt) {
    Changed |= shareByteFields(MF);
    Changed |= reuseByteRotates(MF);
  }
  if (ReuseByteOffsets && EnableOpt && MDT && ST.is16Bit() && !ST.hasEZ80Ops())
    Changed |= reuseByteOffsets(MF, *MDT);
  return Changed;
}

char Z80PostLegalizerCombiner::ID = 0;
INITIALIZE_PASS_BEGIN(Z80PostLegalizerCombiner, DEBUG_TYPE,
                      "Combine Z80 machine instrs after legalization", false,
                      false)
INITIALIZE_PASS_DEPENDENCY(TargetPassConfig)
INITIALIZE_PASS_DEPENDENCY(GISelValueTrackingAnalysisLegacy)
INITIALIZE_PASS_END(Z80PostLegalizerCombiner, DEBUG_TYPE,
                    "Combine Z80 machine instrs after legalization", false,
                    false)

FunctionPass *llvm::createZ80PostLegalizeCombiner(bool IsOptNone) {
  return new Z80PostLegalizerCombiner(IsOptNone);
}
