
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

#define DEBUG_TYPE "z80-register-opt"

using namespace llvm;

namespace {
class Z80RegisterOptPass : public MachineFunctionPass {
public:
  static char ID;

  Z80RegisterOptPass();

  StringRef getPassName() const override { return "Z80 register optimization"; }

  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // end anonymous namespace

Z80RegisterOptPass::Z80RegisterOptPass() : MachineFunctionPass(ID) {}

/// Fuse a byte load with a unit cursor update when they are the pointer's only
/// uses in one block. The updated pointer may be used after the load or in
/// successor blocks. Preserve memory-operation order.
static bool combinePostIncrementLoads(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops())
    return false;
  auto &MRI = MF.getRegInfo();
  const auto &TII = *ST.getInstrInfo();
  bool Changed = false;
  for (auto &MBB : MF) {
    for (auto It = MBB.begin(); It != MBB.end();) {
      MachineInstr &Load = *It++;
      unsigned Opc = Load.getOpcode();
      if ((Opc != Z80::LD8gp && Opc != Z80::LD8rp && Opc != Z80::LD8ap) ||
          Load.isBundled())
        continue;
      Register Ptr = Load.getOperand(1).getReg();
      if (!Ptr.isVirtual() || Load.getOperand(1).getSubReg())
        continue;
      MachineInstr *AddressCopy = MRI.getVRegDef(Ptr);
      if (AddressCopy && AddressCopy->isCopy() &&
          !AddressCopy->getOperand(1).getSubReg() &&
          AddressCopy->getOperand(1).getReg().isVirtual() &&
          AddressCopy->getParent() == &MBB && MRI.hasOneNonDBGUse(Ptr))
        Ptr = AddressCopy->getOperand(1).getReg();
      else
        AddressCopy = nullptr;
      MachineInstr *Inc = nullptr;
      bool Eligible = true;
      for (auto &Use : MRI.use_nodbg_operands(Ptr)) {
        auto *MI = Use.getParent();
        if (MI == (AddressCopy ? AddressCopy : &Load))
          continue;
        if (Inc || MI->getOpcode() != Z80::INC16r || Use.getSubReg() ||
            MI->getParent() != &MBB || MI->isBundled()) {
          Eligible = false;
          break;
        }
        Inc = MI;
      }
      if (!Eligible || !Inc)
        continue;
      bool Accumulator = Opc == Z80::LD8ap;
      if (ST.useAlternateRegs() && !Accumulator) {
        // Copies, PHIs and rotates can retain the loaded byte in A. Binary
        // source operands compete with the accumulator's other input, so
        // preserving their independent load placement is usually cheaper.
        unsigned Uses = 0;
        if (llvm::any_of(MRI.use_nodbg_instructions(Load.getOperand(0).getReg()),
                         [&](const MachineInstr &Use) {
                           return ++Uses > 16 ||
                                  (!Use.isCopy() && !Use.isPHI() &&
                                   Use.getOpcode() != Z80::RLC8g &&
                                   Use.getOpcode() != Z80::RRC8g);
                         }))
          continue;
        // Alternate pairs address bytes through A. Introduce that bridge only
        // when it replaces a dead accumulator value at the original read.
        if (MBB.computeRegisterLiveness(ST.getRegisterInfo(), Z80::A,
                                       MachineBasicBlock::const_iterator(Load),
                                       48) !=
            MachineBasicBlock::LQR_Dead)
          continue;
        Accumulator = true;
      }
      Register Next = Inc->getOperand(0).getReg();
      if (!Next.isVirtual() || Inc->getOperand(0).getSubReg() ||
          MRI.use_nodbg_empty(Next))
        continue;
      if (ST.useAlternateRegs()) {
        // A cursor carried through PHIs can repay the tied bank choice over
        // repeated reads. A one-shot address stored back to memory needs
        // freedom to choose its load and update placements independently.
        SmallVector<Register, 8> Work{Next};
        SmallSet<Register, 16> Seen;
        bool Recurs = false;
        unsigned RemainingUses = 64;
        for (unsigned I = 0;
             I < Work.size() && I < 16 && !Recurs && RemainingUses; ++I) {
          Register R = Work[I];
          if (!Seen.insert(R).second)
            continue;
          for (const MachineInstr &Use : MRI.use_nodbg_instructions(R)) {
            if (!RemainingUses)
              break;
            --RemainingUses;
            Recurs |= Use.isPHI();
            if (Recurs)
              break;
            if (Use.isCopy() && Use.getOperand(0).getReg().isVirtual() &&
                !Use.getOperand(0).getSubReg() && !Use.getOperand(1).getSubReg() &&
                Work.size() < 16)
              Work.push_back(Use.getOperand(0).getReg());
          }
        }
        if (!Recurs)
          continue;
      }
      const auto *PtrRC =
          Accumulator ? &Z80::R16RegClass : &Z80::A16RegClass;
      // Keep the load and update separate when either cursor's uses require
      // registers outside the fused instruction's class. A failed constraint
      // must leave the original instructions intact.
      if (!ST.getRegisterInfo()->getCommonSubClass(MRI.getRegClass(Ptr), PtrRC) ||
          !ST.getRegisterInfo()->getCommonSubClass(MRI.getRegClass(Next), PtrRC))
        continue;
      // Moving a pure update after the read is legal only when none of its
      // consumers precedes that read. Limit the scan to a small local region.
      auto Scan = Inc->getIterator();
      bool Found = false;
      unsigned Distance = 0;
      for (++Scan; Scan != MBB.end() && Distance++ != 32; ++Scan) {
        if (&*Scan == &Load) {
          Found = true;
          break;
        }
        if (Scan->readsRegister(Next, ST.getRegisterInfo()))
          break;
      }
      if (!Found) {
        Scan = Load.getIterator();
        Distance = 0;
        for (++Scan; Scan != MBB.end() && Distance++ != 32; ++Scan)
          if (&*Scan == Inc) {
            Found = true;
            break;
          }
      }
      if (!Found)
        continue;
      Register Value = Load.getOperand(0).getReg();
      BuildMI(MBB, Load, Load.getDebugLoc(),
              TII.get(Accumulator ? Z80::LD8A_POST16 : Z80::LD8_POST16))
          .addDef(Accumulator ? Register(Z80::A) : Value)
          .addDef(Next)
          .addReg(Ptr)
          .cloneMemRefs(Load);
      if (Accumulator && Value != Z80::A)
        BuildMI(MBB, Load, Load.getDebugLoc(), TII.get(TargetOpcode::COPY), Value)
            .addReg(Z80::A);
      if (It != MBB.end() && &*It == Inc)
        ++It;
      Load.eraseFromParent();
      Inc->eraseFromParent();
      if (AddressCopy)
        AddressCopy->eraseFromParent();
      MRI.recomputeRegClass(Ptr);
      MRI.recomputeRegClass(Next);
      MRI.constrainRegClass(Ptr, PtrRC);
      MRI.constrainRegClass(Next, PtrRC);
      Changed = true;
    }
  }
  return Changed;
}

// Two-address rewriting can tie a chain of sums to one register. Follow
// the single-use chain because coalescing its final copy can constrain
// the first addition to BC or DE.
static const TargetRegisterClass *
getAddDestinationClass(Register Dst, const MachineRegisterInfo &MRI,
                       const TargetRegisterInfo *TRI) {
  const TargetRegisterClass *DestRC = &Z80::A16RegClass;
  while (true) {
    DestRC = TRI->getCommonSubClass(DestRC, MRI.getRegClass(Dst));
    if (!DestRC || !MRI.hasOneNonDBGUse(Dst))
      return DestRC;
    const auto &Use = *MRI.use_nodbg_instructions(Dst).begin();
    if (!Use.isFullCopy() &&
        (Use.getOpcode() != Z80::ADD16rr || Use.getOperand(1).getReg() != Dst))
      return DestRC;
    Dst = Use.getOperand(0).getReg();
    if (!Dst.isVirtual())
      return DestRC->contains(Dst) ? DestRC : nullptr;
  }
}

// ADD16rr ties its first input to the result and restricts the second
// to BC or DE. Choose the order while both inputs still have distinct
// definitions, before two-address rewriting inserts the tied copy.
static bool chooseAddDestination(MachineInstr &MI, MachineRegisterInfo &MRI,
                                 const TargetInstrInfo *TII,
                                 const TargetRegisterInfo *TRI) {
  MachineOperand &LHS = MI.getOperand(1), &RHS = MI.getOperand(2);
  Register Dst = MI.getOperand(0).getReg();
  Register X = LHS.getReg(), Y = RHS.getReg();
  if (!MRI.isSSA() || !Dst.isVirtual() || !X.isVirtual() || !Y.isVirtual() ||
      X == Y || LHS.getSubReg() || RHS.getSubReg() || LHS.isUndef() ||
      RHS.isUndef() || !MRI.hasOneNonDBGUse(Y))
    return false;

  auto *Left = MRI.getUniqueVRegDef(X);
  auto *Right = MRI.getUniqueVRegDef(Y);
  if (!Left || !Right || (Left->isPHI() && Left->readsRegister(Dst, TRI)))
    return false;

  // A single use of a register sequence can still leave its lanes live.
  // Overwriting them would require another copy of the assembled pair.
  if (Right->isRegSequence())
    for (unsigned I = 1; I < Right->getNumExplicitOperands(); I += 2) {
      Register Lane = Right->getOperand(I).getReg();
      if (!Lane.isVirtual() || !MRI.hasOneNonDBGUse(Lane))
        return false;
    }

  // A fixed input can avoid a pair transfer. Among flexible inputs,
  // prefer HL for its shorter absolute loads and native word adds.
  enum Preference { Source, Either, PreferHL, Destination };
  auto PreferredRole = [](const MachineInstr &Def) {
    if (Def.isFullCopy()) {
      Register Src = Def.getOperand(1).getReg();
      if (Src.isPhysical() && Z80::A16RegClass.contains(Src))
        return Destination;
      if (Src.isPhysical() && Z80::O16RegClass.contains(Src))
        return Source;
    }
    switch (Def.getOpcode()) {
    case Z80::LD16rm:
    case Z80::ADD16rr:
    case Z80::ADD16aa:
      return PreferHL;
    default:
      return Either;
    }
  };

  // Narrowing a shared input to BC or DE can force transfers at other
  // uses. Keep that choice open unless the input already arrives there.
  Preference L = PreferredRole(*Left);
  if (PreferredRole(*Right) <= L || (L != Source && !MRI.hasOneNonDBGUse(X)))
    return false;

  auto *DestRC = getAddDestinationClass(Dst, MRI, TRI);
  if (!DestRC ||
      !Right->getRegClassConstraintEffectForVReg(Y, DestRC, TII, TRI) ||
      !MRI.constrainRegClass(X, &Z80::O16RegClass))
    return false;

  LHS.setReg(Y);
  RHS.setReg(X);
  LHS.setIsKill(false);
  RHS.setIsKill(false);
  MRI.recomputeRegClass(Y);
  return true;
}

bool Z80RegisterOptPass::runOnMachineFunction(MachineFunction &MF) {
  bool changed = false;
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const TargetInstrInfo *TII = MF.getSubtarget().getInstrInfo();
  const TargetRegisterInfo *TRI = MF.getSubtarget().getRegisterInfo();
  SmallSet<Register, 16> Addresses;
  SmallVector<MachineInstr *, 8> Adds;

  for (auto &MBB : MF) {
    // Fixed accumulator values cannot be spilled by assigning a virtual byte
    // elsewhere. Track them backwards and conservatively preserve A across
    // outgoing edges until an explicit definition proves it is available.
    bool LiveA = !MBB.succ_empty();
    for (auto &MI : llvm::reverse(MBB)) {
      if (MI.isDebugInstr())
        continue;
      MachineInstr *Previous = MI.getPrevNode();
      while (Previous && Previous->isDebugInstr())
        Previous = Previous->getPrevNode();
      auto Opc = MI.getOpcode();
      if (Opc == Z80::ADD16ao && MF.getSubtarget<Z80Subtarget>().is16Bit() &&
          !MF.getSubtarget<Z80Subtarget>().hasEZ80Ops() && !MI.isBundled()) {
        MI.setDesc(TII->get(Z80::ADD16rr));
        Adds.push_back(&MI);
        for (unsigned Op : {0u, 1u}) {
          Register R = MI.getOperand(Op).getReg();
          if (R.isVirtual())
            Addresses.insert(R);
        }
        changed = true;
      }
      bool Load = Opc == Z80::LD8rp || Opc == Z80::LD8gp;
      bool Store = Opc == Z80::LD8pr || Opc == Z80::LD8pg;
      if (Store && Previous && !MI.isBundled() && !Previous->isBundled()) {
        unsigned LoadOpc = Previous->getOpcode();
        Register Value = MI.getOperand(1).getReg();
        // A byte transferred directly between memory locations can use A,
        // exposing BC/DE addressing before allocation. Preserve both access
        // positions, including for volatile accesses.
        if ((LoadOpc == Z80::LD8rp || LoadOpc == Z80::LD8gp ||
             LoadOpc == Z80::LD8ro || LoadOpc == Z80::LD8go) &&
            Value.isVirtual() && !MI.getOperand(1).getSubReg() &&
            !MI.getOperand(1).isUndef() &&
            Previous->getOperand(0).getReg() == Value &&
            !Previous->getOperand(0).getSubReg() &&
            MRI.hasOneNonDBGUse(Value) &&
            MRI.getRegClass(Value)->contains(Z80::A) && !LiveA) {
          MRI.setRegClass(Value, &Z80::A8RegClass);
          if (LoadOpc == Z80::LD8rp || LoadOpc == Z80::LD8gp) {
            Previous->setDesc(TII->get(Z80::LD8ap));
            Register Address = Previous->getOperand(1).getReg();
            if (Address.isVirtual())
              Addresses.insert(Address);
          }
          changed = true;
        }
      }
      if ((Load || Store) && !MI.isBundled()) {
        Register Value = MI.getOperand(Load ? 0 : 1).getReg();
        if (Value == Z80::A ||
            (Value.isVirtual() && MRI.getRegClass(Value) == &Z80::A8RegClass)) {
          MI.setDesc(TII->get(Load ? Z80::LD8ap : Z80::LD8pa));
          Register Address = MI.getOperand(Load ? 1 : 0).getReg();
          if (Address.isVirtual())
            Addresses.insert(Address);
          changed = true;
        }
      }
      if (MI.modifiesRegister(Z80::A, TRI))
        LiveA = false;
      if (MI.readsRegister(Z80::A, TRI))
        LiveA = true;
    }
  }
  // Recompute constraints from every remaining use because arithmetic may
  // require HL or an index pair even when accumulator accesses also admit BC
  // and DE.
  for (Register Address : Addresses)
    MRI.recomputeRegClass(Address);
  for (auto *MI : Adds)
    changed |= chooseAddDestination(*MI, MRI, TII, TRI);
  return combinePostIncrementLoads(MF) || changed;
}

char Z80RegisterOptPass::ID = 0;

FunctionPass *llvm::createZ80RegisterOptPass() {
  return new Z80RegisterOptPass();
}

static RegisterPass<Z80RegisterOptPass> X("z80-register-opt",
                                          "Z80 register optimization",
                                          false /* Only looks at CFG */,
                                          false /* Analysis Pass */);
