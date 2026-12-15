//=== lib/Target/Z80/Z80MachineEarlyOptimization.cpp ----------------------===//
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
#include "Z80InstrInfo.h"
#include "Z80Subtarget.h"
#include "Z80Timing.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/Support/Debug.h"

#define DEBUG_TYPE "z80-machine-early-opt"

using namespace llvm;

namespace {
cl::opt<unsigned> CondCallThreshold("z80-cond-call-threshold", cl::Hidden,
                                    cl::init(10));

class Z80MachineEarlyOptimization : public MachineFunctionPass {
public:
  static char ID;

  Z80MachineEarlyOptimization() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override {
    return "Z80 Machine Early Optimization";
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // end anonymous namespace

static bool isPlainCopy(const MachineInstr *MI) {
  return MI && MI->isFullCopy() && !MI->isBundled() &&
         MI->getNumOperands() == 2 && !MI->getOperand(1).isUndef();
}

static Register accumulatorInput(const MachineInstr *MI) {
  if (isPlainCopy(MI) && MI->getOperand(0).getReg() == Z80::A &&
      MI->getOperand(1).getReg().isVirtual())
    return MI->getOperand(1).getReg();
  return Register();
}

static Register accumulatorResult(const MachineInstr *MI) {
  if (isPlainCopy(MI) && MI->getOperand(1).getReg() == Z80::A &&
      MI->getOperand(0).getReg().isVirtual())
    return MI->getOperand(0).getReg();
  return Register();
}

static uint8_t getByteMask(Register R, MachineRegisterInfo &MRI,
                           Register *Src = nullptr) {
  auto *Def = R ? MRI.getVRegDef(R) : nullptr;
  if (!accumulatorResult(Def))
    return 0xff;
  auto *And = Def->getPrevNode();
  if (!And || And->isBundled() || And->getOpcode() != Z80::AND8ai ||
      !And->getOperand(0).isImm())
    return 0xff;
  if (Src)
    *Src = accumulatorInput(And->getPrevNode());
  return And->getOperand(0).getImm();
}

// Both masks can be reconstructed from the same surviving byte. Combining
// them at their use avoids carrying two partial values through a call.
static bool foldMaskedMerge(MachineInstr &MI, MachineDominatorTree &DT,
                            const Z80Subtarget &ST) {
  if (MI.getOpcode() != Z80::OR8ar || MI.isBundled() ||
      MI.getNumOperands() != 4 || MI.getOperand(0).getSubReg() ||
      MI.getOperand(0).isUndef() ||
      !MI.registerDefIsDead(Z80::F, ST.getRegisterInfo()))
    return false;
  auto *Input = MI.getPrevNode();
  Register L = accumulatorInput(Input);
  Register R = MI.getOperand(0).getReg();
  if (!L || !R.isVirtual())
    return false;
  auto &MRI = MI.getMF()->getRegInfo();
  auto *Left = MRI.getVRegDef(L);
  auto *Right = MRI.getVRegDef(R);
  if (!Left || !Right || Left->getParent() != Right->getParent() ||
      Left->getParent() == MI.getParent())
    return false;
  Register Src, Other;
  unsigned Mask = getByteMask(L, MRI, &Src) | getByteMask(R, MRI, &Other);
  if (Mask == 255 || !Src || Src != Other ||
      !llvm::any_of(MRI.use_nodbg_instructions(Src), [&](MachineInstr &Use) {
        return !Use.isPHI() && DT.dominates(&MI, &Use);
      }))
    return false;
  auto *Last = DT.dominates(Left, Right) ? Right : Left;
  if (llvm::none_of(make_range(std::next(Last->getIterator()),
                               Last->getParent()->instr_end()),
                    [](const MachineInstr &I) { return I.isCall(); }))
    return false;
  Input->getOperand(1).setReg(Src);
  MRI.clearKillFlags(Src);
  MI.setDesc(ST.getInstrInfo()->get(Z80::AND8ai));
  MI.getOperand(0).ChangeToImmediate(Mask);
  MI.clearFlag(MachineInstr::Disjoint);
  return true;
}

// When a packed byte survives a call, a bit it inherited from a masked
// input can be tested directly. The other input must be zero at that bit
// even when the tested input is zero.
static bool reusePackedBit(MachineBasicBlock &MBB, MachineDominatorTree &DT,
                           const Z80Subtarget &ST) {
  auto Branch = MBB.getFirstTerminator();
  if (Branch == MBB.end() || Branch->getOpcode() != Z80::JQCC ||
      Branch->isBundled() ||
      (Branch->getOperand(1).getImm() != Z80::COND_Z &&
       Branch->getOperand(1).getImm() != Z80::COND_NZ))
    return false;
  auto *Test = Branch->getPrevNode();
  if (!Test || Test->getOpcode() != Z80::OR8aa || Test->isBundled() ||
      Test->getNumOperands() != 2)
    return false;
  auto *Transfer = Test->getPrevNode();
  Register Masked = accumulatorInput(Transfer);
  if (!Masked)
    return false;
  auto &MRI = MBB.getParent()->getRegInfo();
  auto *Copy = MRI.getVRegDef(Masked);
  if (isPlainCopy(Copy) && Copy->getOperand(1).getReg().isVirtual() &&
      MRI.hasOneNonDBGUse(Masked))
    Masked = Copy->getOperand(1).getReg();
  else
    Copy = nullptr;
  uint8_t Mask = getByteMask(Masked, MRI);
  if (!isPowerOf2_32(Mask))
    return false;
  for (MCRegister R : {Z80::A, Z80::F})
    if (MBB.computeRegisterLiveness(ST.getRegisterInfo(), R,
                                    std::next(Branch)) !=
        MachineBasicBlock::LQR_Dead)
      return false;

  for (auto &Merge : MRI.use_nodbg_instructions(Masked)) {
    if (Merge.getOpcode() != Z80::OR8ar || Merge.isBundled() ||
        Merge.getNumOperands() != 4 || Merge.getOperand(0).getSubReg() ||
        Merge.getOperand(0).isUndef() ||
        (getByteMask(accumulatorInput(Merge.getPrevNode()), MRI) & Mask))
      continue;
    auto *Save = Merge.getNextNode();
    Register Packed = accumulatorResult(Save);
    if (!Packed || !DT.dominates(Save, Transfer))
      continue;
    auto End = Save->getParent() == &MBB ? MachineBasicBlock::iterator(Transfer)
                                         : Save->getParent()->end();
    auto Call =
        std::find_if(std::next(MachineBasicBlock::iterator(Save)), End,
                     [](const MachineInstr &MI) { return MI.isCall(); });
    if (Call == End)
      continue;
    auto LivesAcrossCall = [&](MachineInstr &Use) {
      return !Use.isPHI() && &Use != &*Call && DT.dominates(&*Call, &Use) &&
             (Use.getParent() == &MBB || DT.dominates(&*Branch, &Use));
    };
    if (!llvm::any_of(MRI.use_nodbg_instructions(Packed), LivesAcrossCall) ||
        !MRI.constrainRegClass(Packed, &Z80::G8RegClass))
      continue;
    BuildMI(MBB, Test, Test->getDebugLoc(), ST.getInstrInfo()->get(Z80::BIT8gb))
        .addReg(Packed)
        .addImm(Log2_32(Mask));
    MRI.clearKillFlags(Packed);
    Test->eraseFromParent();
    Transfer->eraseFromParent();
    if (Copy) {
      MRI.markUsesInDebugValueAsUndef(Copy->getOperand(0).getReg());
      Copy->eraseFromParent();
    }
    return true;
  }
  return false;
}

// Calls divide local scheduling regions. Delay an accumulator
// expression until its consumer when the input already spans that interval.
static bool sinkAcrossCalls(MachineBasicBlock &MBB, MachineDominatorTree &DT,
                            MachineLoopInfo &Loops,
                            const TargetRegisterInfo &TRI) {
  auto &MRI = MBB.getParent()->getRegInfo();
  bool Changed = false;
  MachineInstr *NextCall = nullptr;
  SmallVector<std::pair<MachineInstr *, MachineInstr *>, 8> Candidates;
  for (auto &MI : llvm::reverse(MBB)) {
    if (MI.isCall())
      NextCall = &MI;
    if (NextCall && accumulatorResult(&MI))
      Candidates.emplace_back(&MI, NextCall);
  }
  for (auto [Out, Call] : Candidates) {
    Register R = Out->getOperand(0).getReg();
    auto *Op = Out->getPrevNode();
    if (!Op || Op->isBundled() || Op->getNumOperands() != 4 ||
        !Op->getOperand(0).isImm() || !Op->registerDefIsDead(Z80::F, &TRI))
      continue;
    switch (Op->getOpcode()) {
    default:
      continue;
    case Z80::AND8ai:
    case Z80::OR8ai:
    case Z80::XOR8ai:
    case Z80::ADD8ai:
    case Z80::SUB8ai:
      break;
    }
    auto *In = Op->getPrevNode();
    Register Src = accumulatorInput(In);
    if (!Src)
      continue;
    // A shared result may move once if its first consumer dominates
    // every other use, including those in successor blocks.
    MachineInstr *Use = nullptr;
    for (auto &U : MRI.use_nodbg_instructions(R)) {
      if (U.isPHI()) {
        Use = nullptr;
        break;
      }
      if (!Use || DT.dominates(&U, Use))
        Use = &U;
      else if (!DT.dominates(Use, &U)) {
        Use = nullptr;
        break;
      }
    }
    if (!Use)
      continue;
    auto *Dst = Use->getParent();
    if (!DT.dominates(Call, Use) || Dst->isEHPad() || Use->isBundled() ||
        Use->isTerminator() || Use->isCall() || Use->isInlineAsm() ||
        Z80::followsEI(*In) || Z80::followsEI(*Use) ||
        Loops.getLoopFor(Dst) != Loops.getLoopFor(&MBB))
      continue;
    if (!llvm::any_of(MRI.use_nodbg_instructions(Src),
                      [&](MachineInstr &Other) {
                        return !Other.isPHI() && DT.dominates(Use, &Other);
                      }))
      continue;
    auto End = std::next(MachineBasicBlock::iterator(Out));
    if (MBB.computeRegisterLiveness(&TRI, Z80::A, End) !=
            MachineBasicBlock::LQR_Dead ||
        Dst->computeRegisterLiveness(&TRI, Z80::A, Use) !=
            MachineBasicBlock::LQR_Dead ||
        Dst->computeRegisterLiveness(&TRI, Z80::F, Use) !=
            MachineBasicBlock::LQR_Dead)
      continue;
    MRI.markUsesInDebugValueAsUndef(R);
    MRI.clearKillFlags(Src);
    Dst->splice(Use, &MBB, In->getIterator(), End);
    Changed = true;
  }
  return Changed;
}

bool Z80MachineEarlyOptimization::runOnMachineFunction(MachineFunction &MF) {
  bool Changed = false;
  const TargetRegisterInfo &TRI = *MF.getSubtarget().getRegisterInfo();
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();

  DenseMap<std::pair<Register, MachineBasicBlock *>, Register> EdgeConstants;
  SmallPtrSet<MachineInstr *, 16> Constants;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &Phi : MBB.phis())
      for (unsigned N = 1; N < Phi.getNumOperands(); N += 2) {
        auto &Op = Phi.getOperand(N);
        Register R = Op.getReg();
        if (!R.isVirtual() || Op.getSubReg() || Op.isUndef())
          continue;
        auto *Def = MRI.getVRegDef(R);
        auto *Pred = Phi.getOperand(N + 1).getMBB();
        if (!Def || Def->getParent() == Pred || Pred->succ_size() != 1 ||
            Def->isBundled() || Def->getNumOperands() != 2 ||
            !Def->getOperand(1).isImm() ||
            (Def->getOpcode() != Z80::LD8ri &&
             Def->getOpcode() != Z80::LD16ri &&
             Def->getOpcode() != Z80::LD24ri))
          continue;
        Register &Local = EdgeConstants[{R, Pred}];
        if (!Local) {
          Local = MRI.createVirtualRegister(MRI.getRegClass(R));
          auto *Copy = MF.CloneMachineInstr(Def);
          Copy->getOperand(0).setReg(Local);
          Copy->getOperand(0).setIsDead(false);
          Pred->insert(Pred->getFirstTerminator(), Copy);
        }
        Op.setReg(Local);
        Op.setIsKill(false);
        Constants.insert(Def);
        Changed = true;
      }
  for (auto *Def : Constants)
    if (MRI.use_nodbg_empty(Def->getOperand(0).getReg())) {
      MRI.markUsesInDebugValueAsUndef(Def->getOperand(0).getReg());
      Def->eraseFromParent();
    }

  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  Z80::Timing Time(ST);
  bool PriceCalls = ST.enableMachineScheduler() && Time.available() &&
                    !MF.getFunction().hasOptSize();
  auto CopyCost = [&](Register R) {
    return TRI.getRegSizeInBits(R, MRI).getFixedValue() / 8 *
           Time.cycles(Z80::LD8gg);
  };
  for (MachineBasicBlock &MBB : MF) {
    MachineBasicBlock *TrueMBB = nullptr, *FalseMBB = nullptr;
    SmallVector<MachineOperand, 1> Cond;
    if (TII.analyzeBranch(MBB, TrueMBB, FalseMBB, Cond, false) || Cond.empty())
      continue;
    if (!FalseMBB)
      FalseMBB = MBB.getNextNode();
    if (!TrueMBB || !FalseMBB || TrueMBB == FalseMBB || MBB.succ_size() != 2 ||
        !MBB.isSuccessor(TrueMBB) || !MBB.isSuccessor(FalseMBB))
      continue;
    for (int I = 0; I != 2; ++I) {
      if (TrueMBB->pred_size() == 1 && TrueMBB->succ_size() == 1 &&
          TrueMBB->isSuccessor(FalseMBB)) {
        MachineBasicBlock::iterator I = TrueMBB->begin();
        MachineBasicBlock::iterator E = TrueMBB->getFirstTerminator();
        if (I != E && TII.isFrameSetup(*I) &&
            (--E)->getOpcode() == TII.getCallFrameDestroyOpcode() && I != E &&
            !TII.getFrameTotalSize(*I) && !TII.getFrameSize(*E) &&
            !TrueMBB->hasAddressTaken() && !TrueMBB->isEHPad()) {
          unsigned Cost = 0, Setup = 0, Preload = 0;
          MachineInstr *CallMI = nullptr;
          struct Result {
            Register PhysReg, TrueReg, FalseReg;
          };
          SmallVector<Result, 4> Results;
          while (++I != E) {
            if (I->isDebugInstr())
              continue;
            ++Cost;
            unsigned Opc = I->getOpcode();
            if (I->isBundled()) {
              CallMI = nullptr;
              break;
            }
            if (!CallMI && (Opc == Z80::CALL16 || Opc == Z80::CALL24) &&
                I->getNumOperands() >= 2 && I->getOperand(1).isRegMask()) {
              CallMI = &*I;
              continue;
            }
            // The bypass path executes argument setup too. Only register
            // moves that preserve the condition can run on both paths.
            if (!CallMI) {
              if ((!I->isCopy() && !I->isMoveImmediate()) ||
                  I->modifiesRegister(Z80::F, &TRI))
                break;
              if (PriceCalls)
                Setup += I->isCopy() ? CopyCost(I->getOperand(0).getReg())
                                     : Time.cycles(*I);
              continue;
            }
            if (!isPlainCopy(&*I) || !I->getOperand(0).getReg().isVirtual() ||
                !I->getOperand(1).getReg().isPhysical()) {
              CallMI = nullptr;
              break;
            }
            Result &Res = Results.emplace_back();
            Res.TrueReg = I->getOperand(0).getReg();
            Res.PhysReg = I->getOperand(1).getReg();
            if (PriceCalls)
              Preload += CopyCost(Res.PhysReg);
          }
          for (I = FalseMBB->begin(), E = FalseMBB->end(); CallMI && I != E && I->isPHI();
               ++I) {
            if (I->getNumOperands() != 5) {
              CallMI = nullptr;
              break;
            }
            Register FalseReg, TrueReg;
            for (unsigned OpNo = 1; CallMI && OpNo != 5; OpNo += 2) {
              Register Reg = I->getOperand(OpNo).getReg();
              MachineBasicBlock &PredMBB = *I->getOperand(OpNo + 1).getMBB();
              if (&PredMBB == &MBB)
                FalseReg = Reg;
              else if (&PredMBB == TrueMBB)
                TrueReg = Reg;
              else
                CallMI = nullptr;
            }
            bool Found = false;
            for (Result &Res : Results) {
              if (Res.TrueReg != TrueReg)
                continue;
              if (Res.FalseReg.isValid())
                break;
              Res.FalseReg = FalseReg;
              Found = true;
              break;
            }
            if (!Found)
              CallMI = nullptr;
          }
          if (CallMI) {
            for (Result &Res : Results) {
              if (!Res.FalseReg.isValid() ||
                  CallMI->readsRegister(Res.PhysReg, &TRI)) {
                CallMI = nullptr;
                break;
              }
            }
          }
          if (CallMI && PriceCalls) {
            double P = Time.probability(MBB, *TrueMBB);
            double Branch = Time.conditionalJump(1 - P);
            if (Cond[0].getImm() <= Z80::LAST_SIMPLE_COND)
              Branch = std::min(Branch, Time.conditional(Z80::JRCC, 1 - P));
            // Predication adds argument moves on a skipped call and a
            // fallback value on a taken call. The other moves are common.
            double Extra = (1 - P) * Setup + P * Preload;
            if (Time.conditional(ST.is24Bit() ? Z80::CALL24CC : Z80::CALL16CC,
                                 P) +
                    Extra >=
                Branch + P * Time.cycles(CallMI->getOpcode()))
              CallMI = nullptr;
          }
          if (CallMI && Cost < CondCallThreshold) {
            Register TempReg = MRI.createVirtualRegister(&Z80::F8RegClass);
            DebugLoc DL = MBB.findBranchDebugLoc();
            // Both outcomes now pass through the conditional call block. Its
            // result copy supplies either the return value or the preloaded
            // false value, so the old bypass input no longer reaches the PHI.
            FalseMBB->removePHIsIncomingValuesForPredecessor(MBB);
            MBB.removeSuccessor(FalseMBB, true);
            TII.removeBranch(MBB);
            BuildMI(&MBB, DL, TII.get(TargetOpcode::COPY), TempReg)
                .addReg(Z80::F);
            if (!MBB.isLayoutSuccessor(TrueMBB))
              TII.insertUnconditionalBranch(MBB, TrueMBB, DL);
            BuildMI(*TrueMBB, TrueMBB->begin(), DL, TII.get(TargetOpcode::COPY),
                    Z80::F).addReg(TempReg);
            CallMI->setDesc(TII.get(CallMI->getOpcode() == Z80::CALL24
                                    ? Z80::CALL24CC : Z80::CALL16CC));
            auto RegMask = CallMI->getOperand(1).getRegMask();
            CallMI->removeOperand(1);
            MachineInstrBuilder(MF, CallMI)
                .add(Cond[0]).addRegMask(RegMask)
                .addReg(Z80::F, RegState::Implicit);
            for (Result &Res : Results) {
              BuildMI(*TrueMBB, CallMI, CallMI->getDebugLoc(),
                      TII.get(TargetOpcode::COPY), Res.PhysReg)
                  .addReg(Res.FalseReg);
              CallMI->addRegisterKilled(Res.PhysReg, &TRI, true);
            }
            Changed = true;
            break;
          }
        }
      }
      if (TII.reverseBranchCondition(Cond))
        break;
      std::swap(TrueMBB, FalseMBB);
    }
  }

  // Independent loops need independent initialization lifetimes. PHI
  // elimination otherwise places both sets of copies before their shared
  // branch, making mutually exclusive counters and cursors interfere. Give
  // sibling loop entries their own blocks before those copies are formed.
  SmallVector<MachineBasicBlock *, 8> Candidates;
  for (auto &MBB : MF)
    if (llvm::count_if(MBB.successors(), [](const auto *Succ) {
          return !Succ->empty() && Succ->front().isPHI();
        }) > 1)
      Candidates.push_back(&MBB);
  bool CheckCalls = MF.getFrameInfo().hasCalls() && MF.getRegInfo().isSSA() &&
                    ST.enableMachineScheduler();
  if (Candidates.empty() && !CheckCalls)
    return Changed;
  MachineDominatorTree DomTree(MF);
  MachineLoopInfo Loops(DomTree);
  if (CheckCalls) {
    for (auto &MBB : MF)
      for (auto &MI : MBB)
        Changed |= foldMaskedMerge(MI, DomTree, ST);
    for (auto &MBB : MF) {
      Changed |= sinkAcrossCalls(MBB, DomTree, Loops, TRI);
      Changed |= reusePackedBit(MBB, DomTree, ST);
    }
  }
  SmallVector<std::pair<MachineBasicBlock *, MachineBasicBlock *>, 16> Entries;
  for (auto *Entry : Candidates) {
    auto &MBB = *Entry;
    SmallVector<MachineBasicBlock *, 4> Headers;
    for (auto *Succ : MBB.successors()) {
      auto *Loop = Loops.getLoopFor(Succ);
      if (Loop && Loop->getHeader() == Succ && !Loop->contains(&MBB) &&
          !Succ->empty() && Succ->front().isPHI())
        Headers.push_back(Succ);
    }
    if (Headers.size() > 1 && Entries.size() + Headers.size() <= 16)
      for (auto *Header : Headers)
        Entries.emplace_back(&MBB, Header);
  }
  for (auto [Entry, Header] : Entries)
    Changed |= Entry->SplitCriticalEdge(Header, *this) != nullptr;
  return Changed;
}

char Z80MachineEarlyOptimization::ID = 0;
INITIALIZE_PASS(Z80MachineEarlyOptimization, DEBUG_TYPE,
                "Optimize Z80 machine instrs before regselect", false, false)

FunctionPass *llvm::createZ80MachineEarlyOptimizationPass() {
  return new Z80MachineEarlyOptimization();
}
