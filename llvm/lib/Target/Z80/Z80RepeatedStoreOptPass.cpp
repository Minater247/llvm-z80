//===-- Z80RepeatedStoreOptPass.cpp - Share store constants ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80RepeatedImmediate.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

using namespace llvm;

namespace llvm {
void initializeZ80RepeatedStoreOptPassPass(PassRegistry &);
}

namespace {
class Z80RepeatedStoreOptPass : public MachineFunctionPass {
public:
  static char ID;
  Z80RepeatedStoreOptPass() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "Z80 Repeated Store Optimization";
  }
  MachineFunctionProperties getClearedProperties() const override {
    return MachineFunctionProperties().setNoVRegs();
  }
  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // namespace

char Z80RepeatedStoreOptPass::ID = 0;
INITIALIZE_PASS(Z80RepeatedStoreOptPass, "z80-repeated-store-opt",
                "Z80 Repeated Store Optimization", false, false)

FunctionPass *llvm::createZ80RepeatedStoreOptPass() {
  return new Z80RepeatedStoreOptPass();
}

void llvm::initializeZ80RepeatedStoreOptPass(PassRegistry &Registry) {
  initializeZ80RepeatedStoreOptPassPass(Registry);
}

static bool shareImmediate(MachineBasicBlock &BB, MachineRegisterInfo &MRI,
                           const TargetInstrInfo &TII,
                           const TargetRegisterInfo &TRI) {
  MachineBasicBlock *Pre = nullptr;
  if (BB.pred_size() == 2 && BB.isSuccessor(&BB) && !BB.isEntryBlock() &&
      !BB.hasAddressTaken() && !BB.isEHPad() &&
      !BB.isInlineAsmBrIndirectTarget()) {
    Pre = *BB.pred_begin();
    if (Pre == &BB)
      Pre = *std::next(BB.pred_begin());
    if (Pre->succ_size() != 1)
      Pre = nullptr;
  }
  auto Uses = Z80::repeatedImmediate(BB);
  if (Uses.empty())
    return false;

  // Allocation can move a value live across these operations to an index
  // register. A fixed physical use cannot be displaced this way.
  LiveRegUnits Live(TRI);
  Live.addLiveOuts(BB);
  const BitVector Reserved = TRI.getReservedRegs(*BB.getParent());
  auto Next = Uses.rbegin();
  for (auto &MI : reverse(BB)) {
    Live.stepBackward(MI);
    if (&MI != *Next)
      continue;
    if (llvm::none_of(Z80::G8RegClass, [&](MCRegister R) {
          return R != Z80::A && Live.available(R) && !Reserved.test(R);
        }))
      return false;
    if (++Next == Uses.rend())
      break;
  }

  Register K = MRI.createVirtualRegister(&Z80::G8RegClass);
  BuildMI(Pre ? *Pre : BB,
          Pre ? Pre->getFirstTerminator()
              : MachineBasicBlock::iterator(Uses.front()),
          DebugLoc(), TII.get(Z80::LD8ri), K)
      .add(Uses.front()->getOperand(0));
  Z80::useRegisterOperand(Uses, K, TII);
  return true;
}

bool Z80RepeatedStoreOptPass::runOnMachineFunction(MachineFunction &MF) {
  if (!MF.getSubtarget<Z80Subtarget>().is16Bit())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  bool Changed = false;
  for (auto &MBB : MF) {
    if (MF.getSubtarget<Z80Subtarget>().getTuneCPU() == "z80")
      Changed |= shareImmediate(MBB, MRI, TII, TRI);
    SmallPtrSet<const MachineInstr *, 8> NeedsImmediate;
    if (llvm::count_if(MBB, [](const MachineInstr &MI) {
          return MI.getOpcode() == Z80::LD8pi;
        }) >= 3) {
      // A fixed live byte cannot be evicted by allocation. Keep immediate
      // stores when every legal value register is occupied so splitting cannot
      // create an unallocatable interval.
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(MBB);
      for (const auto &MI : llvm::reverse(MBB)) {
        Live.stepBackward(MI);
        if (MI.getOpcode() == Z80::LD8pi &&
            llvm::none_of(Z80::G8RegClass, [&](MCRegister R) {
              return Live.available(R);
            }))
          NeedsImmediate.insert(&MI);
      }
    }
    // Repeated immediate stores cost three extra T-states and one extra
    // byte each. Three uses repay a seven-T-state, two-byte materialization.
    // Keep the shared value local so a call or a distant store does not
    // extend its lifetime through unrelated register pressure.
    for (auto I = MBB.begin(); I != MBB.end(); ++I) {
      auto &First = *I;
      if (First.getOpcode() != Z80::LD8pi || First.isBundled() ||
          NeedsImmediate.contains(&First))
        continue;
      SmallVector<MachineInstr *, 8> Stores{&First};
      unsigned Distance = 0;
      for (auto J = std::next(I); J != MBB.end() && ++Distance <= 64; ++J) {
        if (J->isCall() || J->isInlineAsm() || J->isTerminator() ||
            J->isBundled())
          break;
        if (J->getOpcode() == Z80::LD8pi &&
            !NeedsImmediate.contains(&*J) &&
            J->getOperand(1).isIdenticalTo(First.getOperand(1)))
          Stores.push_back(&*J);
      }
      if (Stores.size() < 3)
        continue;
      Register Value = MRI.createVirtualRegister(&Z80::G8RegClass);
      const auto &Byte = First.getOperand(1);
      if (Byte.isImm() && !Byte.getImm())
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(Z80::LD8r0), Value);
      else
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(Z80::LD8ri), Value)
            .add(Byte);
      for (auto *Store : Stores) {
        Store->setDesc(TII.get(Z80::LD8pg));
        Store->getOperand(1).ChangeToRegister(Value, false);
      }
      Changed = true;
    }
    // Z80 chooses optional absolute-store address sharing after allocation,
    // where it can retain the function's existing register clobbers. Keep
    // eZ80's existing virtual-address selection and folding behavior.
    if (MF.getSubtarget<Z80Subtarget>().hasEZ80Ops()) {
      for (auto I = MBB.begin(); I != MBB.end();) {
        auto &First = *I++;
        if (First.getOpcode() != Z80::LD8ma || First.isBundled())
          continue;
        SmallVector<MachineInstr *, 8> Stores{&First};
        unsigned Distance = 0;
        for (auto J = I; J != MBB.end() && ++Distance <= 32; ++J) {
          if (J->isCall() || J->isInlineAsm() || J->isTerminator() ||
              J->isBundled())
            break;
          if (J->getOpcode() == Z80::LD8ma &&
              J->getOperand(0).isIdenticalTo(First.getOperand(0)))
            Stores.push_back(&*J);
        }
        if (Stores.size() < 2)
          continue;

        // Allocation chooses BC, DE or HL and can fold the constant back into
        // an absolute store when all pairs are occupied. No memory access
        // moves.
        Register Address = MRI.createVirtualRegister(&Z80::G16RegClass);
        BuildMI(MBB, First, First.getDebugLoc(), TII.get(Z80::LD16ri), Address)
            .add(First.getOperand(0));
        I = std::next(Stores.back()->getIterator());
        for (MachineInstr *Store : Stores) {
          auto New =
              BuildMI(MBB, Store, Store->getDebugLoc(), TII.get(Z80::LD8pa))
                  .addReg(Address)
                  .addReg(Z80::A)
                  .cloneMemRefs(*Store);
          New->setFlags(Store->getFlags());
          Store->eraseFromParent();
        }
        Changed = true;
      }
    }
  }
  return Changed;
}
