//===- Z80InlineLeaf.cpp - Inline timed loop calls -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace {
class Z80InlineLeaf final : public ModulePass {
public:
  static char ID;
  Z80InlineLeaf() : ModulePass(ID) {}
  StringRef getPassName() const override { return "Z80 loop leaf inlining"; }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<MachineModuleInfoWrapperPass>();
    AU.setPreservesAll();
  }
  bool runOnModule(Module &M) override;
};
char Z80InlineLeaf::ID = 0;

static bool marker(const MachineInstr &MI) {
  return MI.getOpcode() == TargetOpcode::CYCLE_LABEL ||
         MI.getOpcode() == TargetOpcode::CYCLE_AT;
}

static bool barrier(const MachineInstr &MI) {
  return MI.getOpcode() == TargetOpcode::INLINEASM &&
         !MI.getOperand(0).getSymbolName()[0] &&
         llvm::all_of(drop_begin(MI.operands(), 2),
                      [](const MachineOperand &MO) { return MO.isMetadata(); });
}

static bool eligible(const Function &F) {
  return !F.hasOptNone() && !F.hasFnAttribute(Attribute::Cold) &&
         !F.hasFnAttribute(Attribute::Naked) &&
         !F.hasFnAttribute("interrupt") &&
         !F.hasFnAttribute("cycle-duration") && !F.hasPersonalityFn();
}

static unsigned leafSize(MachineFunction &MF) {
  auto &F = MF.getFunction();
  if (MF.size() != 1 || MF.front().empty() ||
      MF.front().back().getOpcode() != Z80::RET16 || !F.hasLocalLinkage() ||
      !eligible(F) || F.hasFnAttribute(Attribute::NoInline) ||
      F.hasFnAttribute(Attribute::NoDuplicate) || F.isVarArg() ||
      F.hasFnAttribute(Attribute::Convergent) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) ||
      MF.getFrameInfo().hasStackObjects() ||
      MF.getFrameInfo().isReturnAddressTaken())
    return 0;
  for (auto *U : F.users()) {
    auto *C = dyn_cast<CallInst>(U);
    if (!C || C->getCalledFunction() != &F || C->hasOperandBundles() ||
        C->isConvergent() || C->cannotDuplicate() ||
        C->hasFnAttr(Attribute::NoInline) || C->hasFnAttr(Attribute::Cold))
      return 0;
  }

  auto &ST = MF.getSubtarget<Z80Subtarget>();
  auto &TRI = *ST.getRegisterInfo();
  bool Timed = false, Swapped = false, Enable = false;
  unsigned Size = 0;
  for (auto &MI : drop_end(MF.front())) {
    if (MI.isBundled() || MI.getPreInstrSymbol() || MI.getPostInstrSymbol())
      return 0;
    if (marker(MI)) {
      if (!MI.getNumOperands() || !MI.getOperand(0).isMetadata())
        return 0;
      Timed |= MI.getOpcode() == TargetOpcode::CYCLE_AT;
      continue;
    }
    if (MI.isDebugInstr() || barrier(MI))
      continue;
    // Removing CALL changes SP throughout the leaf. The body must also
    // be independent of its original code location and frame layout.
    if (MI.isCall() || MI.isTerminator() || MI.isInlineAsm() || MI.isPseudo() ||
        MI.isNotDuplicable() || MI.isConvergent() ||
        MI.getOpcode() == Z80::EXAF || MI.isPosition() ||
        MI.isMetaInstruction() || MI.getFlag(MachineInstr::FrameSetup) ||
        MI.getFlag(MachineInstr::FrameDestroy))
      return 0;
    for (auto &MO : MI.operands()) {
      if (MO.isReg()) {
        if (TRI.regsOverlap(MO.getReg(), Z80::SPS) ||
            TRI.regsOverlap(MO.getReg(), Z80::SPL) ||
            TRI.regsOverlap(MO.getReg(), Z80::PC))
          return 0;
      } else if (!MO.isImm() && !MO.isGlobal())
        return 0;
    }
    Enable = MI.getOpcode() == Z80::EI;
    Swapped ^= MI.getOpcode() == Z80::EXX16;
    Size += ST.getInstrInfo()->getInstSizeInBytes(MI);
  }
  // If RET occupies the delay slot after EI, removing it changes the
  // first instruction that can be interrupted.
  return Timed && !Swapped && !Enable ? Size : 0;
}

static bool inDelaySlot(const MachineInstr &Call) {
  auto I = Call.getIterator();
  while (I != Call.getParent()->instr_begin()) {
    --I;
    if (!I->isDebugInstr() && !marker(*I) && !barrier(*I))
      return I->getOpcode() == Z80::EI;
  }
  for (auto *Pred : Call.getParent()->predecessors()) {
    auto P = llvm::find_if(reverse(*Pred), [](const MachineInstr &MI) {
      return !MI.isDebugInstr() && !marker(MI) && !barrier(MI);
    });
    if (P == Pred->rend() || P->getOpcode() == Z80::EI)
      return true;
  }
  return false;
}

static void expand(MachineInstr &Call, const MachineFunction &Leaf) {
  auto &BB = *Call.getParent();
  auto &MF = *BB.getParent();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  LivePhysRegs Live(TRI);
  Live.addLiveOuts(BB);
  for (auto I = BB.end(); I != Call.getIterator();)
    Live.stepBackward(*--I);
  bool Swapped = false;
  DenseMap<const MDNode *, MDNode *> Refs, Locations;
  for (auto &MI : drop_end(Leaf.front())) {
    if (MI.isDebugInstr())
      continue;
    auto DL = Call.getDebugLoc();
    if (DL && MI.getDebugLoc())
      DL = DebugLoc::appendInlinedAt(MI.getDebugLoc(), DL.get(),
                                     MF.getFunction().getContext(), Locations);
    auto *Copy = MF.CreateMachineInstr(MI.getDesc(), DL, /*NoImplicit=*/true);
    for (auto &MO : MI.operands())
      Copy->addOperand(MF, MO.isSymbol() ? MachineOperand::CreateES("") : MO);
    Copy->setFlags(MI.getFlags());
    if (MI.getOpcode() == Z80::EXX16) {
      // The callee's exchange operands describe only its own live bytes.
      // Values carried through the call now cross both exchanges explicitly.
      for (auto [Primary, Alternate] :
           {std::pair{Z80::B, Z80::B_ALT}, std::pair{Z80::C, Z80::C_ALT},
            std::pair{Z80::D, Z80::D_ALT}, std::pair{Z80::E, Z80::E_ALT},
            std::pair{Z80::H, Z80::H_ALT}, std::pair{Z80::L, Z80::L_ALT}})
        for (auto R : {Primary, Alternate})
          if (Live.contains(R)) {
            MCRegister Src = Swapped ? (R == Primary ? Alternate : Primary) : R;
            if (!Copy->readsRegister(Src, &TRI))
              Copy->addOperand(MF, MachineOperand::CreateReg(Src, false, true));
          }
      Swapped = !Swapped;
    }
    if (marker(MI)) {
      auto *Ref = MI.getOperand(0).getMetadata();
      auto *&New = Refs[Ref];
      if (!New) {
        SmallVector<Metadata *, 2> Ops(Ref->op_begin(), Ref->op_end());
        New = MDNode::getDistinct(MF.getFunction().getContext(), Ops);
      }
      Copy->getOperand(0).setMetadata(New);
    }
    for (auto *MMO : MI.memoperands())
      Copy->addMemOperand(MF, MF.getMachineMemOperand(
                                  MMO, MachinePointerInfo(MMO->getAddrSpace()),
                                  MMO->getSize()));
    BB.insert(Call, Copy);
  }
  Call.eraseFromParent();
}

bool Z80InlineLeaf::runOnModule(Module &M) {
  auto &MMI = getAnalysis<MachineModuleInfoWrapperPass>().getMMI();
  DenseMap<MachineFunction *, unsigned> Sizes;
  for (auto &F : M)
    if (auto *MF = MMI.getMachineFunction(F))
      if (unsigned Size = leafSize(*MF))
        Sizes[MF] = Size;
  if (Sizes.empty())
    return false;

  bool Changed = false;
  for (auto &F : M) {
    auto *MF = MMI.getMachineFunction(F);
    if (!MF || MF->size() < 2 || !eligible(F) ||
        !MF->getRegInfo().tracksLiveness() ||
        !MF->getSubtarget<Z80Subtarget>().is16Bit())
      continue;
    MachineBranchProbabilityInfo BPI;
    MachineDominatorTree DT(*MF);
    MachineLoopInfo Loops(DT);
    // Only expand short, timed leaves on the repeated path. Limit growth
    // to a fraction of the caller, charging one byte for a possible RST.
    unsigned Budget = 0;
    auto &TII = *MF->getSubtarget<Z80Subtarget>().getInstrInfo();
    for (auto &BB : *MF)
      for (auto &MI : BB)
        if (!MI.isInlineAsm() && !MI.isMetaInstruction() && !marker(MI))
          Budget += TII.getInstSizeInBytes(MI);
    Budget /= F.hasOptSize() ? 8 : 4;
    bool Expanded = false;
    for (auto *L : Loops.getLoopsInPreorder()) {
      auto *Latch = L->getLoopLatch();
      if (!L->isInnermost() || !Latch || !BPI.isEdgeHot(Latch, L->getHeader()))
        continue;
      for (auto *BB : L->blocks()) {
        if (!DT.dominates(BB, Latch))
          continue;
        for (auto &Call : make_early_inc_range(*BB)) {
          if (Call.getOpcode() != Z80::CALL16 || Call.isBundled() ||
              !Call.getOperand(0).isGlobal() ||
              Call.getOperand(0).getOffset() || Call.getPreInstrSymbol() ||
              Call.getPostInstrSymbol())
            continue;
          auto *G = dyn_cast<Function>(Call.getOperand(0).getGlobal());
          auto *Leaf = G ? MMI.getMachineFunction(*G) : nullptr;
          if (!Leaf || &Leaf->getSubtarget() != &MF->getSubtarget())
            continue;
          unsigned Bytes = Sizes.lookup(Leaf);
          if (!Bytes || Bytes > 16 || Bytes - 1 > Budget || inDelaySlot(Call))
            continue;
          expand(Call, *Leaf);
          Budget -= Bytes - 1;
          Expanded = true;
        }
      }
    }
    if (Expanded) {
      SmallVector<MachineBasicBlock *, 16> Blocks;
      for (auto &BB : *MF)
        Blocks.push_back(&BB);
      fullyRecomputeLiveIns(Blocks);
      Changed = true;
    }
  }
  return Changed;
}
} // namespace

ModulePass *llvm::createZ80InlineLeaf() { return new Z80InlineLeaf(); }
