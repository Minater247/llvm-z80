
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "Z80.h"
#include "Z80InstrInfo.h"
#include "Z80LegalizerInfo.h"
#include "Z80Subtarget.h"
#include "Z80Timing.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/SlotIndexes.h"

#define DEBUG_TYPE "z80-post-rewrite"

using namespace llvm;

namespace {
// Track widths explicitly when matching complete, zero-offset frame accesses.
// Register aliases alone cannot prove that a store covered every loaded byte.
static unsigned spillAccessWidth(unsigned Opc) {
  switch (Opc) {
  case Z80::LD8ro:
  case Z80::LD8go:
  case Z80::LD8or:
  case Z80::LD8og:
    return 1;
  case Z80::LD88ro:
  case Z80::LD88or:
  case Z80::LD16ro:
  case Z80::LD16or:
    return 2;
  case Z80::LD24ro:
  case Z80::LD24or:
    return 3;
  default:
    return 0;
  }
}

class Z80PostRewritePass : public MachineFunctionPass {
public:
  static char ID;

  Z80PostRewritePass();
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addRequired<MachineLoopInfoWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  StringRef getPassName() const override { return "Z80 post rewrite pass"; }

  bool runOnMachineFunction(MachineFunction &MF) override;

  bool matchOptimizeLoadAddCopy(MachineBasicBlock &MBB, MachineInstr &MI,
                                bool BCDead, int64_t &NN);
};

} // end anonymous namespace

/// Remove writes of values already held in private spill slots. Follow
/// physical copies and unchanged register lanes within a bounded local window.
/// Calls, unknown side effects and potentially aliasing writes end the proof.
/// Preserve memory-operation order.
static bool removeUnchangedSpills(MachineFunction &MF, SlotIndexes *Indexes) {
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  const auto &MFI = MF.getFrameInfo();
  if (!MFI.getObjectIndexEnd())
    return false;
  bool Changed = false;
  for (auto &MBB : MF)
    for (auto &MI : make_early_inc_range(MBB)) {
      int FI;
      unsigned Width = spillAccessWidth(MI.getOpcode());
      Register Value = TII.isStoreToStackSlot(MI, FI);
      if (!Width || !Value.isPhysical() || FI < 0 ||
          !MFI.isSpillSlotObjectIndex(FI) || MI.isBundled() ||
          (!MI.memoperands_empty() && MI.hasOrderedMemoryRef()) ||
          MI.getOperand(2).isUndef())
        continue;
      auto Scan = MI.getIterator();
      for (unsigned N = 0; Scan != MBB.begin() && N != 32; ++N) {
        auto &Prev = *--Scan;
        if (Prev.isCall() || Prev.isInlineAsm() || Prev.isTerminator() ||
            Prev.isBundled() || Prev.hasUnmodeledSideEffects())
          break;
        int PrevFI;
        Register Loaded = TII.isLoadFromStackSlot(Prev, PrevFI);
        bool Same = Loaded == Value && PrevFI == FI;
        if (!Loaded) {
          Register Stored = TII.isStoreToStackSlot(Prev, PrevFI);
          Same = Stored == Value && PrevFI == FI &&
                 !Prev.getOperand(2).isUndef();
        }
        if (Same && spillAccessWidth(Prev.getOpcode()) == Width &&
            (Prev.memoperands_empty() || !Prev.hasOrderedMemoryRef())) {
          if (Indexes)
            Indexes->removeMachineInstrFromMaps(MI);
          MI.eraseFromParent();
          Changed = true;
          break;
        }
        if (Prev.mayStore() &&
            MI.mayAlias(static_cast<AAResults *>(nullptr), Prev, false))
          break;
        if (Prev.isCopy() && !Prev.getOperand(1).isUndef() &&
            !Prev.getOperand(0).getSubReg() &&
            !Prev.getOperand(1).getSubReg()) {
          Register Dst = Prev.getOperand(0).getReg();
          Register Src = Prev.getOperand(1).getReg();
          if (Dst == Value) {
            Value = Src;
            continue;
          }
          // A pair copy also preserves its individual byte lanes. Following
          // the lane avoids treating an unrelated high-byte update as a
          // change to the byte being written back.
          if (unsigned Lane = TRI.getSubRegIndex(Dst, Value))
            if (Register Part = TRI.getSubReg(Src, Lane)) {
              Value = Part;
              continue;
            }
        }
        if (Prev.modifiesRegister(Value, &TRI))
          break;
      }
    }
  return Changed;
}

bool Z80PostRewritePass::matchOptimizeLoadAddCopy(MachineBasicBlock &MBB,
                                                  MachineInstr &MI, bool BCDead,
                                                  int64_t &NN) {
  // make sure BC is not in use
  if (!BCDead)
    return false;

  // Look for
  //     $iy = COPY $de
  //     $de = LD16ri NN
  //     $iy = ADD16ao killed $iy(tied-def 0), killed $de, implicit-def dead $f
  //     $de = COPY killed $iy

  auto getNextInstr = [&MBB](MachineInstr &MI) -> MachineInstr * {
    auto It = MI.getIterator();
    ++It;
    if (It == MBB.end())
      return nullptr;
    else
      return &*It;
  };

  // $iy = COPY $de
  if (MI.getOpcode() != Z80::COPY || MI.getOperand(0).getReg() != Z80::IY ||
      MI.getOperand(1).getReg() != Z80::DE)
    return false;

  // $de = LD16ri NN
  MachineInstr *LDInst = getNextInstr(MI);
  if (!LDInst || LDInst->getOpcode() != Z80::LD16ri ||
      LDInst->getOperand(0).getReg() != Z80::DE)
    return false;
  if (!LDInst->getOperand(1).isImm())
    return false;
  NN = LDInst->getOperand(1).getImm();

  // $iy = ADD16ao killed $iy(tied-def 0), killed $de, implicit-def dead $f
  MachineInstr *ADDInst = getNextInstr(*LDInst);
  if (!ADDInst || ADDInst->getOpcode() != Z80::ADD16ao ||
      ADDInst->getOperand(1).getReg() != Z80::IY ||
      ADDInst->getOperand(2).getReg() != Z80::DE)
    return false;

  // $de = COPY killed $iy
  MachineInstr *FinalCopy = getNextInstr(*ADDInst);
  if (!FinalCopy || FinalCopy->getOpcode() != Z80::COPY ||
      FinalCopy->getOperand(0).getReg() != Z80::DE ||
      FinalCopy->getOperand(1).getReg() != Z80::IY ||
      !FinalCopy->getOperand(1).isKill())
    return false;

  return true;
}

bool llvm::reuseZ80SpillLoads(MachineFunction &MF, SlotIndexes *Indexes) {
  bool changed = removeUnchangedSpills(MF, Indexes);
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  const auto &MFI = MF.getFrameInfo();
  // Splitting may reload a private spill while the value remains in a
  // register after an earlier load or store. Reuse it over a bounded local
  // window, copying it if necessary. This also avoids the scratch saves
  // needed to reload an index register on the original Z80.
  for (auto &MBB : MF) {
    for (auto I = MBB.begin(); I != MBB.end();) {
      auto &MI = *I++;
      int FI;
      Register Dst = TII.isLoadFromStackSlot(MI, FI);
      if (!Dst || FI < 0 || !MFI.isSpillSlotObjectIndex(FI) || MI.isBundled() ||
          (!MI.memoperands_empty() && MI.hasOrderedMemoryRef()))
        continue;
      auto Scan = MI.getIterator();
      for (unsigned N = 0; Scan != MBB.begin() && N != 32; ++N) {
        auto &Prev = *--Scan;
        if (Prev.isCall() || Prev.isInlineAsm() || Prev.isTerminator() ||
            Prev.isBundled() || Prev.hasUnmodeledSideEffects())
          break;
        int PrevFI;
        Register Loaded = TII.isLoadFromStackSlot(Prev, PrevFI);
        bool SameLoad = Prev.getOpcode() == MI.getOpcode() && Loaded &&
                        PrevFI == FI &&
                        (Loaded == Dst || MI.getOpcode() == Z80::LD88ro ||
                         Z80::G8RegClass.contains(Loaded, Dst));
        Register Stored = TII.isStoreToStackSlot(Prev, PrevFI);
        bool SameStore = Stored && PrevFI == FI &&
                         spillAccessWidth(MI.getOpcode()) &&
                         spillAccessWidth(Prev.getOpcode()) ==
                             spillAccessWidth(MI.getOpcode()) &&
                         !Prev.getOperand(2).isUndef();
        Register Source = SameLoad ? Loaded : SameStore ? Stored : Register();
        if (Source && Source != Dst)
          for (auto J = std::next(Scan); J != MI.getIterator(); ++J)
            if (J->modifiesRegister(Source, &TRI)) {
              SameLoad = SameStore = false;
              break;
            }
        if ((SameLoad || SameStore) &&
            (Prev.memoperands_empty() || !Prev.hasOrderedMemoryRef())) {
          // The retained value now reaches beyond the earlier last use.
          if (SameLoad)
            Prev.getOperand(0).setIsDead(false);
          for (auto J = Scan; J != MI.getIterator(); ++J)
            J->clearRegisterKills(Source, &TRI);
          if (Source != Dst) {
            auto Copy =
                BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(TargetOpcode::COPY))
                    .add(MI.getOperand(0))
                    .addReg(Source);
            if (Indexes)
              Indexes->replaceMachineInstrInMaps(MI, *Copy);
          } else if (Indexes) {
            Indexes->removeMachineInstrFromMaps(MI);
          }
          MI.eraseFromParent();
          changed = true;
          break;
        }
        if (Prev.mayStore()) {
          bool OtherSpill = Stored && PrevFI != FI && PrevFI >= 0 &&
                            MFI.isSpillSlotObjectIndex(PrevFI);
          if ((!Prev.memoperands_empty() && Prev.hasOrderedMemoryRef()) ||
              (!OtherSpill &&
               MI.mayAlias(static_cast<AAResults *>(nullptr), Prev, false)))
            break;
        }
        if (Prev.modifiesRegister(Dst, &TRI))
          break;
      }
    }
  }
  // Forwarding can expose overwritten spills. Private spill objects cannot be
  // observed asynchronously or alias LLVM IR memory references. Restrict
  // elimination to a local region bounded by potentially aliasing accesses,
  // calls and control flow.
  for (auto &MBB : MF) {
    for (auto &MI : MBB) {
      int FI;
      unsigned Width = spillAccessWidth(MI.getOpcode());
      if (!Width || !TII.isStoreToStackSlot(MI, FI) || FI < 0 ||
          !MFI.isSpillSlotObjectIndex(FI) || MI.isBundled() ||
          (!MI.memoperands_empty() && MI.hasOrderedMemoryRef()))
        continue;
      auto Scan = MI.getIterator();
      for (unsigned N = 0; Scan != MBB.begin() && N != 32; ++N) {
        auto &Prev = *--Scan;
        if (Prev.isCall() || Prev.isInlineAsm() || Prev.isTerminator() ||
            Prev.isBundled() || Prev.hasUnmodeledSideEffects() ||
            (!Prev.memoperands_empty() && Prev.hasOrderedMemoryRef()))
          break;
        int PrevFI;
        if (spillAccessWidth(Prev.getOpcode()) == Width &&
            TII.isStoreToStackSlot(Prev, PrevFI) && PrevFI == FI) {
          if (Indexes)
            Indexes->removeMachineInstrFromMaps(Prev);
          Prev.eraseFromParent();
          changed = true;
          break;
        }
        if (Prev.mayLoadOrStore()) {
          if ((!TII.isLoadFromStackSlot(Prev, PrevFI) &&
               !TII.isStoreToStackSlot(Prev, PrevFI)) ||
              PrevFI == FI || PrevFI < 0 || !MFI.isSpillSlotObjectIndex(PrevFI))
            if (MI.mayAlias(static_cast<AAResults *>(nullptr), Prev, false))
              break;
        }
      }
    }
  }
  if (!MFI.getObjectIndexEnd())
    return changed;

  // A reload observes the last full store on each incoming path. A slot
  // whose address escapes or whose accesses overlap only partially needs
  // byte-level alias information, so keep all its stores.
  using Access = std::pair<MachineBasicBlock *, int>;
  SmallDenseMap<Access, MachineInstr *, 16> LastStore;
  SmallDenseMap<int, unsigned, 8> Widths;
  SmallDenseSet<int, 8> Opaque;
  SmallPtrSet<MachineInstr *, 16> Live;
  SmallVector<MachineInstr *, 16> Stores;
  SmallVector<Access, 16> Work;
  for (auto &MBB : MF)
    for (auto &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      for (const auto &MO : MI.operands()) {
        if (!MO.isFI() || MO.getIndex() < 0 ||
            !MFI.isSpillSlotObjectIndex(MO.getIndex()))
          continue;
        int FI = MO.getIndex(), Slot;
        Access Key{&MBB, FI};
        unsigned Width = spillAccessWidth(MI.getOpcode());
        if (!Width || Widths.try_emplace(FI, Width).first->second != Width ||
            MI.isBundled() || MI.hasUnmodeledSideEffects() ||
            (!MI.memoperands_empty() && MI.hasOrderedMemoryRef())) {
          Opaque.insert(FI);
        } else if (TII.isStoreToStackSlot(MI, Slot) && Slot == FI) {
          Stores.push_back(&MI);
          LastStore[Key] = &MI;
        } else if (TII.isLoadFromStackSlot(MI, Slot) && Slot == FI) {
          if (auto *Store = LastStore.lookup(Key))
            Live.insert(Store);
          else
            Work.push_back(Key);
        } else {
          Opaque.insert(FI);
        }
      }
    }

  SmallDenseSet<Access, 16> Visited;
  while (!Work.empty()) {
    auto Key = Work.pop_back_val();
    if (Opaque.contains(Key.second) || !Visited.insert(Key).second)
      continue;
    if (Key.first->pred_empty())
      Opaque.insert(Key.second);
    for (auto *Pred : Key.first->predecessors()) {
      Access Incoming{Pred, Key.second};
      if (auto *Store = LastStore.lookup(Incoming))
        Live.insert(Store);
      else
        Work.push_back(Incoming);
    }
  }
  for (auto *MI : Stores) {
    int FI;
    TII.isStoreToStackSlot(*MI, FI);
    if (Opaque.contains(FI) || Live.contains(MI))
      continue;
    if (Indexes)
      Indexes->removeMachineInstrFromMaps(*MI);
    MI->eraseFromParent();
    changed = true;
  }
  return changed;
}

Z80PostRewritePass::Z80PostRewritePass() : MachineFunctionPass(ID) {}

/// Place bank reloads on the edge that consumes their destination. A transfer
/// with one live successor can bypass other paths when its source and
/// destination remain unchanged through the predecessor's terminators.
static bool sinkBankReloads(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (!ST.is16Bit() || ST.hasEZ80Ops() ||
      !MF.getProperties().hasTracksLiveness())
    return false;
  const auto &TRI = *ST.getRegisterInfo();
  bool Changed = false;
  for (auto &MBB : llvm::make_early_inc_range(MF)) {
    if (MBB.succ_size() != 2)
      continue;
    for (auto &MI : llvm::make_early_inc_range(MBB)) {
      if (MI.getOpcode() != Z80::ALT_LOAD16 || MI.isBundled())
        continue;
      Register Dst = MI.getOperand(0).getReg();
      Register Src = MI.getOperand(1).getReg();
      bool Safe = true;
      unsigned Budget = 32;
      for (auto It = std::next(MI.getIterator()); It != MBB.end(); ++It)
        if (!Budget-- || It->isCall() || It->isInlineAsm() || It->isBundled() ||
            It->readsRegister(Dst, &TRI) || It->modifiesRegister(Dst, &TRI) ||
            It->modifiesRegister(Src, &TRI)) {
          Safe = false;
          break;
        }
      if (!Safe)
        continue;
      MachineBasicBlock *Target = nullptr;
      for (auto *Succ : MBB.successors()) {
        LiveRegUnits Live(TRI);
        Live.addLiveIns(*Succ);
        if (!Live.available(Dst)) {
          if (Target) {
            Safe = false;
            break;
          }
          Target = Succ;
        }
      }
      if (!Safe || !Target || Target == &MBB)
        continue;
      // A loop header can have a backedge as well as this incoming edge.
      // Splitting the entry keeps the transfer outside the loop, unlike
      // sinking it directly into the header on every iteration.
      auto *Edge = MBB.SplitCriticalEdge(
          Target, MachineBasicBlock::SplitCriticalEdgeAnalyses{});
      if (!Edge)
        continue;
      SmallVector<MCPhysReg, 4> Replaced;
      for (const auto &LI : Edge->liveins())
        if (TRI.regsOverlap(LI.PhysReg, Dst))
          Replaced.push_back(LI.PhysReg);
      for (MCPhysReg R : Replaced)
        Edge->removeLiveIn(R);
      Edge->addLiveIn(Src);
      Edge->sortUniqueLiveIns();
      for (auto It = std::next(MI.getIterator()); It != MBB.end(); ++It)
        It->clearRegisterKills(Src, &TRI);
      MI.getOperand(1).setIsKill(false);
      Edge->splice(Edge->begin(), &MBB, MI.getIterator());
      Changed = true;
      break;
    }
  }
  return Changed;
}

static bool foldImmediateSpill(MachineInstr &Store,
                               const TargetInstrInfo &TII) {
  if (Store.isBundled() || Store.getIterator() == Store.getParent()->begin() ||
      !Store.getOperand(0).isFI() || !Store.getOperand(2).isKill())
    return false;
  auto &Def = *std::prev(Store.getIterator());
  if (Def.isBundled() || Def.getFlags() ||
      (Def.getOpcode() != Z80::LD8r0 && Def.getOpcode() != Z80::LD8ri) ||
      Def.getOperand(0).getReg() != Store.getOperand(2).getReg())
    return false;
  MachineInstr *Copy;
  if (!TII.foldMemoryOperand(Store, {2}, Def, Copy))
    return false;
  Def.eraseFromParent();
  Store.eraseFromParent();
  return true;
}

// A spill that remains on the stack after bank allocation can be updated in
// place when the store consumes the last use of the updated register.
static bool foldSpilledByteUpdate(MachineInstr &Store,
                                  const TargetInstrInfo &TII,
                                  const MachineFrameInfo &MFI) {
  auto &MBB = *Store.getParent();
  auto It = Store.getIterator();
  if (It == MBB.begin() || !Store.getOperand(2).isKill() ||
      Store.getOperand(2).isUndef())
    return false;
  auto &Step = *--It;
  if (It == MBB.begin() ||
      (Step.getOpcode() != Z80::INC8r && Step.getOpcode() != Z80::DEC8r))
    return false;
  auto &Load = *--It;
  int FI, OtherFI;
  Register R = TII.isStoreToStackSlot(Store, FI);
  if (!R || FI < 0 || !MFI.isSpillSlotObjectIndex(FI) ||
      MFI.getObjectSize(FI) != 1 ||
      TII.isLoadFromStackSlot(Load, OtherFI) != R || FI != OtherFI ||
      Step.getOperand(0).getReg() != R || Step.getOperand(1).getReg() != R ||
      Step.getOperand(1).isUndef())
    return false;
  for (auto *MI : {&Load, &Step, &Store})
    if (MI->isBundled() || MI->getNumOperands() != 3 ||
        (!MI->memoperands_empty() && MI->hasOrderedMemoryRef()))
      return false;

  unsigned Opc = Step.getOpcode() == Z80::INC8r ? Z80::INC8o : Z80::DEC8o;
  auto Update = BuildMI(MBB, Step, Step.getDebugLoc(), TII.get(Opc))
                    .addFrameIndex(FI)
                    .addImm(0)
                    .cloneMergedMemRefs({&Load, &Store});
  Update->getOperand(2).setIsDead(Step.getOperand(2).isDead());
  Load.eraseFromParent();
  Step.eraseFromParent();
  Store.eraseFromParent();
  return true;
}

// Selection allows BC and DE by routing the byte through A. Once allocation
// chooses HL the memory instruction can name any general byte directly.
static bool foldAccumulatorCopy(MachineInstr &Last,
                                const TargetInstrInfo &TII) {
  if (Last.getIterator() == Last.getParent()->begin() || Last.isBundled())
    return false;
  auto &First = *std::prev(Last.getIterator());
  if (First.isBundled() || First.getNumOperands() != 2 ||
      Last.getNumOperands() != 2)
    return false;
  bool Load = First.getOpcode() == Z80::LD8ap;
  auto &Copy = Load ? Last : First;
  auto &Mem = Load ? First : Last;
  if (!Copy.isFullCopy() || Copy.getOperand(1).isUndef() ||
      (!Load && Mem.getOpcode() != Z80::LD8pa))
    return false;
  unsigned Addr = Load ? 1 : 0;
  auto &Byte = Mem.getOperand(1 - Addr);
  Register Reg = Copy.getOperand(Load ? 0 : 1).getReg();
  if (Mem.getOperand(Addr).getReg() != Z80::HL || Byte.getReg() != Z80::A ||
      Copy.getOperand(Load ? 1 : 0).getReg() != Z80::A || Reg == Z80::A ||
      !Z80::G8RegClass.contains(Reg))
    return false;
  Mem.setDesc(TII.get(Load ? Z80::LD8gp : Z80::LD8pg));
  Byte.setReg(Reg);
  if (Load)
    Byte.setIsDead(Copy.getOperand(0).isDead());
  else {
    Byte.setIsKill(false);
    Mem.getOperand(0).setIsKill(false);
  }
  Copy.eraseFromParent();
  return true;
}

// The preheader can copy a loop-carried value to another byte while the
// original register stays untouched through the inner loop. Keep both live
// until the exit so the next update can use the original register directly.
static bool reuseLoopInput(MachineBasicBlock &Loop,
                           const TargetRegisterInfo &TRI) {
  if (Loop.pred_size() != 2 || Loop.succ_size() != 2 ||
      !Loop.isSuccessor(&Loop) || Loop.isEntryBlock() ||
      Loop.hasAddressTaken() || Loop.isEHPad() ||
      Loop.isInlineAsmBrIndirectTarget())
    return false;
  auto *Pre = *llvm::find_if(Loop.predecessors(),
                             [&](auto *BB) { return BB != &Loop; });
  auto *Exit =
      *llvm::find_if(Loop.successors(), [&](auto *BB) { return BB != &Loop; });
  if (Pre == Exit || Pre->succ_size() != 1 || Exit->pred_size() != 1 ||
      Exit->isEntryBlock() || Exit->hasAddressTaken() || Exit->isEHPad() ||
      Exit->isInlineAsmBrIndirectTarget())
    return false;
  auto End = Pre->getFirstTerminator();
  if (End == Pre->begin() ||
      (End != Pre->end() &&
       (End->getOpcode() != Z80::JQ || End->isBundled() ||
        End->getNumOperands() != 1 || std::next(End) != Pre->end())))
    return false;
  auto &Copy = *std::prev(End);
  if (!Copy.isFullCopy() || Copy.isBundled() || Copy.getNumOperands() != 2 ||
      Copy.getOperand(1).isUndef())
    return false;
  Register Src = Copy.getOperand(1).getReg(), Dst = Copy.getOperand(0).getReg();
  if (Src == Dst || !Z80::G8RegClass.contains(Src, Dst))
    return false;
  auto Clobbers = [&](MachineInstr &MI) {
    return MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
           MI.modifiesRegister(Src, &TRI) || MI.modifiesRegister(Dst, &TRI);
  };
  if (llvm::any_of(Loop, Clobbers))
    return false;
  for (auto &MI : *Exit) {
    if (MI.isTerminator())
      return false;
    if (MI.isFullCopy() && !MI.isBundled() && MI.getNumOperands() == 2 &&
        MI.getOperand(0).getReg() == Src && MI.getOperand(1).getReg() == Dst &&
        !MI.getOperand(1).isUndef()) {
      Copy.getOperand(1).setIsKill(false);
      for (auto &I : Loop)
        I.clearRegisterKills(Src, &TRI);
      for (auto &I : make_range(Exit->begin(), MachineBasicBlock::iterator(MI)))
        I.clearRegisterKills(Src, &TRI);
      for (auto *BB : {&Loop, Exit})
        if (!BB->isLiveIn(Src)) {
          BB->addLiveIn(Src);
          BB->sortUniqueLiveIns();
        }
      MI.eraseFromParent();
      return true;
    }
    if (Clobbers(MI))
      return false;
  }
  return false;
}

// Keeping the address in its original pair can also preserve a constant
// in R. The preheader must supply it and every other definition inside
// the loop must reproduce it.
static MachineInstr *reusableLoad(const MachineLoop &Loop, MCRegister R,
                                  const MachineInstr &First,
                                  const MachineInstr &Last,
                                  const TargetRegisterInfo &TRI) {
  auto *Entry = Loop.getLoopPredecessor();
  if (!Entry)
    return nullptr;
  unsigned Budget = 256;
  MachineInstr *Init = nullptr;
  for (auto &MI : reverse(*Entry)) {
    if (!Budget--)
      return nullptr;
    if (!MI.modifiesRegister(R, &TRI))
      continue;
    if (MI.getOpcode() == Z80::LD16ri && MI.getOperand(1).isImm() &&
        MI.getOperand(0).getReg() == R && !MI.isBundled())
      Init = &MI;
    break;
  }
  if (!Init)
    return nullptr;
  MachineInstr *Load = nullptr;
  for (auto *BB : Loop.blocks()) {
    bool Inside = false;
    for (auto &MI : *BB) {
      if (!Budget-- || MI.isInlineAsm() || MI.isCall())
        return nullptr;
      if (&MI == &First)
        Inside = true;
      if (!Inside && MI.modifiesRegister(R, &TRI)) {
        if (MI.getOpcode() != Z80::LD16ri || MI.getOperand(0).getReg() != R ||
            !MI.getOperand(1).isIdenticalTo(Init->getOperand(1)) ||
            MI.isBundled() || MI.getNumOperands() != 2)
          return nullptr;
        Load = &MI;
      }
      if (&MI == &Last)
        Inside = false;
    }
  }
  return Load;
}

static bool selectBlockCopy(MachineInstr &Last, LiveRegUnits &Live,
                            const LiveRegUnits &AfterCopy,
                            MachineBasicBlock::iterator &Resume,
                            const Z80InstrInfo &TII, const Z80::Timing &Time,
                            const MachineLoop *Loop) {
  auto &MBB = *Last.getParent();
  auto &MF = *MBB.getParent();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  auto Eligible = [](const MachineInstr &MI) {
    return !MI.isBundled() && !MI.hasOrderedMemoryRef() &&
           MI.getNumOperands() == MI.getDesc().implicit_defs().size() +
                                      MI.getDesc().implicit_uses().size();
  };
  bool ADL = MF.getSubtarget<Z80Subtarget>().is24Bit();
  unsigned RepeatOp = ADL ? Z80::LDIR24 : Z80::LDIR16;
  unsigned StepOp = ADL ? Z80::LDI24 : Z80::LDI16;
  unsigned LoadOp = ADL ? Z80::LD24ri : Z80::LD16ri;
  MCRegister Counter = ADL ? Z80::UBC : Z80::BC;
  bool Repeat = Last.getOpcode() == RepeatOp;
  if (!Live.available(Z80::F) || !Live.available(Counter) || !Eligible(Last))
    return false;

  // An LDI with an undefined count starts a new copy. The counter and
  // flags differ between implementations and must be dead at the end.
  MachineInstr *First = &Last;
  unsigned Count = 1;
  if (Repeat) {
    First = Last.getPrevNode();
    if (!First || First->getOpcode() != LoadOp || First->isBundled() ||
        First->getNumOperands() != 2 ||
        First->getOperand(0).getReg() != Counter ||
        !First->getOperand(1).isImm())
      return false;
    int64_t N = First->getOperand(1).getImm();
    if (N <= 0 || N > Z80LegalizerInfo::MaxUnrolledCopy)
      return false;
    Count = N;
  } else {
    while (!First->findRegisterUseOperand(Counter, nullptr)->isUndef()) {
      First = First->getPrevNode();
      if (!First || First->getOpcode() != StepOp || !Eligible(*First) ||
          First->memoperands() != Last.memoperands() ||
          ++Count > Z80LegalizerInfo::MaxUnrolledCopy)
        return false;
    }
  }
  bool Size = MF.getFunction().hasOptSize();
  auto Cost = [&](unsigned Bytes, unsigned Cycles) {
    return Size ? std::make_pair(Bytes, Cycles) : std::make_pair(Cycles, Bytes);
  };
  unsigned RepeatTime = Time.loadPairImmediate() + Time.repeat(Count);
  unsigned StepTime = Count * Time.cycles(StepOp);
  auto Repeated = Cost(ADL ? 6 : 5, RepeatTime);
  auto Unrolled = Cost(2 * Count, StepTime);
  // Inside a loop the count setup recurs on every iteration. The eZ80
  // can recover it because a repeated step is faster than a single LDI.
  bool UseRepeat =
      Repeated < Unrolled && (Repeat || !Loop || RepeatTime <= StepTime);
  auto Best = UseRepeat ? Repeated : Unrolled;
  auto *Setup = First->getPrevNode();
  MCRegister Src = Z80::HL, Dst = Z80::DE;
  bool IncSrc = !Live.available(Src), IncDst = !Live.available(Dst);
  bool Scalar = false;
  MachineInstr *End = &Last, *Load = nullptr;
  if (!ADL && Live.available(Z80::A) && Setup && Setup->isFullCopy() &&
      !Setup->isBundled() && Setup->getNumOperands() == 2 &&
      Setup->getOperand(1).getReg() == Z80::BC &&
      !Setup->getOperand(1).isUndef()) {
    MCRegister R = Setup->getOperand(0).getReg().asMCReg();
    MachineInstr *Next = Last.getNextNode();
    bool Return = Next && Next->isFullCopy() && !Next->isBundled() &&
                  Next->getNumOperands() == 2 &&
                  Next->getOperand(0).getReg() == Z80::BC &&
                  Next->getOperand(1).getReg() == R &&
                  !Next->getOperand(1).isUndef();
    if ((R == Src || R == Dst) &&
        (Return ? AfterCopy.available(R) : Live.available(R))) {
      unsigned Increments = 2 * (Count - 1) + IncSrc + IncDst;
      unsigned Bytes = 2 * Count + Increments;
      unsigned Cycles = Time.scalarCopy(Count, Increments);
      auto Moves = Cost(2, 2 * Time.cycles(Z80::LD8gg));
      Best.first += Moves.first * (1 + Return);
      Best.second += Moves.second * (1 + Return);
      if (Loop && Size && Bytes <= Best.first + 3)
        Load = reusableLoad(*Loop, R, *Setup, Last, TRI);
      if (Load)
        Best.first += 3;
      Scalar = Cost(Bytes, Cycles) < Best;
      if (Scalar) {
        (R == Src ? Src : Dst) = Z80::BC;
        First = Setup;
        if (Return) {
          End = Next;
          Live = AfterCopy;
          Resume = std::next(Next->getIterator());
        }
      }
    }
  }
  if (!Scalar && Repeat == UseRepeat)
    return false;
  auto DL = Last.getDebugLoc();
  auto At = First->getIterator();
  if (Scalar) {
    for (unsigned I = 0; I != Count; ++I) {
      auto Read = BuildMI(MBB, At, DL, TII.get(Z80::LD8ap), Z80::A).addReg(Src);
      auto Write =
          BuildMI(MBB, At, DL, TII.get(Z80::LD8pa)).addReg(Dst).addReg(Z80::A);
      for (auto *MMO : Last.memoperands()) {
        auto *Byte = MF.getMachineMemOperand(MMO, I, LLT::scalar(8));
        if (MMO->isLoad())
          Read.addMemOperand(Byte);
        if (MMO->isStore())
          Write.addMemOperand(Byte);
      }
      if (IncSrc || I + 1 != Count)
        BuildMI(MBB, At, DL, TII.get(Z80::INC16r), Src).addReg(Src);
      if (IncDst || I + 1 != Count)
        BuildMI(MBB, At, DL, TII.get(Z80::INC16r), Dst).addReg(Dst);
    }
  } else if (UseRepeat) {
    BuildMI(MBB, At, DL, TII.get(LoadOp), Counter).addImm(Count);
    BuildMI(MBB, At, DL, TII.get(RepeatOp)).cloneMemRefs(Last);
  } else {
    for (unsigned I = 0; I != Count; ++I) {
      auto Step = BuildMI(MBB, At, DL, TII.get(StepOp)).cloneMemRefs(Last);
      if (!I)
        Step->findRegisterUseOperand(Counter, nullptr)->setIsUndef();
    }
  }
  MBB.erase(First->getIterator(), std::next(End->getIterator()));
  if (Scalar && Load) {
    if (Resume != MBB.end() && &*Resume == Load)
      ++Resume;
    Load->eraseFromParent();
    fullyRecomputeLiveIns(Loop->getBlocks());
    Live.clear();
    Live.addLiveOuts(MBB);
    for (auto It = MBB.end(); It != Resume;)
      Live.stepBackward(*--It);
    for (auto *BB : Loop->blocks())
      recomputeLivenessFlags(*BB);
    recomputeLivenessFlags(*Loop->getLoopPredecessor());
  }
  return true;
}

bool Z80PostRewritePass::runOnMachineFunction(MachineFunction &MF) {
  bool changed = false;

  const auto &TII = *MF.getSubtarget().getInstrInfo();
  const auto &TRI = *MF.getSubtarget().getRegisterInfo();
  const auto &MFI = MF.getFrameInfo();
  const auto &ST = MF.getSubtarget<Z80Subtarget>();
  if (ST.enableMachineScheduler() && !MF.getFunction().hasOptNone() &&
      MF.getProperties().hasTracksLiveness()) {
    std::optional<Z80::Timing> Time;
    auto &Loops = getAnalysis<MachineLoopInfoWrapperPass>().getLI();
    auto IsBlockCopy = [&](const MachineInstr &MI) {
      return ST.is24Bit()
                 ? MI.getOpcode() == Z80::LDI24 || MI.getOpcode() == Z80::LDIR24
                 : MI.getOpcode() == Z80::LDI16 ||
                       MI.getOpcode() == Z80::LDIR16;
    };
    for (auto &MBB : MF) {
      if (llvm::none_of(MBB, IsBlockCopy))
        continue;
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(MBB);
      if (!Time) {
        Time.emplace(ST);
        if (!Time->available())
          break;
      }
      LiveRegUnits AfterCopy(TRI);
      bool Replaced = false;
      for (auto It = MBB.end(); It != MBB.begin();) {
        auto &MI = *std::prev(It);
        if (IsBlockCopy(MI) &&
            selectBlockCopy(MI, Live, AfterCopy, It, *ST.getInstrInfo(), *Time,
                            Loops.getLoopFor(&MBB))) {
          Replaced = true;
          continue;
        }
        if (MI.isFullCopy())
          AfterCopy = Live;
        Live.stepBackward(MI);
        --It;
      }
      if (Replaced) {
        recomputeLivenessFlags(MBB);
        changed = true;
      }
    }
  }
  // Resolve transfers before frame lowering counts physical definitions.
  // A coalesced known-value copy emits nothing and needs no callee save.
  for (auto &MBB : MF) {
    for (auto &MI : llvm::make_early_inc_range(MBB)) {
      if (MI.getOpcode() == Z80::ADD16rr || MI.getOpcode() == Z80::BANK_ADD16 ||
          MI.getOpcode() == Z80::BANK_LD16ro ||
          MI.getOpcode() == Z80::BANK_LD16or ||
          MI.getOpcode() == Z80::BANK_KNOWN16) {
        changed |= TII.expandPostRAPseudo(MI);
      } else if (MI.getOpcode() == Z80::JP16_TABLE &&
                 MF.getProperties().hasTracksLiveness() && !MI.isBundled()) {
        // A live index can stay in C or E. Only its high byte needs to be
        // available on every outgoing edge for the zero extension.
        Register Index = MI.getOperand(1).getReg();
        if (Index != Z80::C && Index != Z80::E)
          continue;
        Register High = Index == Z80::C ? Z80::B : Z80::D;
        LiveRegUnits Live(TRI);
        Live.addLiveOuts(MBB);
        if (&MI != &MBB.back() || !Live.available(High) ||
            TRI.getReservedRegs(MF).test(High))
          continue;
        MI.setDesc(TII.get(Z80::JP16_TABLE_LOW));
        MI.getOperand(0).setReg(High);
        changed = true;
      }
    }
  }
  changed |= reuseZ80SpillLoads(MF);
  if (MF.getProperties().hasTracksLiveness())
    for (auto &MBB : MF)
      changed |= reuseLoopInput(MBB, TRI);
  // When both a primary pair and an index need the same bank value, load the
  // primary pair first. The bank transfer then saves an index prefix, while
  // the remaining primary-to-index copy has the same cost as the reverse.
  if (MF.getSubtarget<Z80Subtarget>().is16Bit() &&
      !MF.getSubtarget<Z80Subtarget>().hasEZ80Ops())
    for (auto &MBB : MF)
      for (auto &MI : MBB) {
        if (MI.getOpcode() != Z80::ALT_LOAD16 || MI.isBundled() ||
            !Z80::I16RegClass.contains(MI.getOperand(0).getReg()))
          continue;
        auto Next = std::next(MI.getIterator());
        if (Next == MBB.end() || !Next->isCopy() || Next->isBundled() ||
            Next->getOperand(0).getSubReg() ||
            Next->getOperand(1).getSubReg() ||
            Next->getOperand(1).getReg() != MI.getOperand(0).getReg() ||
            !Z80::G16RegClass.contains(Next->getOperand(0).getReg()))
          continue;
        Register Index = MI.getOperand(0).getReg();
        Register Main = Next->getOperand(0).getReg();
        MI.getOperand(0).setReg(Main);
        Next->getOperand(0).setReg(Index);
        Next->getOperand(0).setIsDead(false);
        Next->getOperand(1).setReg(Main);
        Next->getOperand(1).setIsKill(false);
        changed = true;
      }
  // Splitting can also reload a private byte spill into two registers at a
  // loop edge. A byte copy is cheaper than the second stack load.
  for (auto &MBB : MF) {
    for (auto I = MBB.begin(); I != MBB.end();) {
      auto &MI = *I++;
      if (MI.getOpcode() == Z80::LD8or || MI.getOpcode() == Z80::LD8og) {
        if (MF.getProperties().hasTracksLiveness())
          changed |= foldImmediateSpill(MI, TII) ||
                     foldSpilledByteUpdate(MI, TII, MFI);
        continue;
      }
      if (MI.getIterator() == MBB.begin() ||
          (MI.getOpcode() != Z80::LD8ro && MI.getOpcode() != Z80::LD8go) ||
          !MI.getOperand(1).isFI())
        continue;
      int FI = MI.getOperand(1).getIndex();
      auto &Prev = *std::prev(MI.getIterator());
      if (FI < 0 || !MFI.isSpillSlotObjectIndex(FI) ||
          (Prev.getOpcode() != Z80::LD8ro && Prev.getOpcode() != Z80::LD8go) ||
          !Prev.getOperand(1).isIdenticalTo(MI.getOperand(1)) ||
          !Prev.getOperand(2).isIdenticalTo(MI.getOperand(2)) ||
          !Z80::G8RegClass.contains(Prev.getOperand(0).getReg(),
                                    MI.getOperand(0).getReg()) ||
          (!MI.memoperands_empty() && MI.hasOrderedMemoryRef()) ||
          (!Prev.memoperands_empty() && Prev.hasOrderedMemoryRef()))
        continue;
      Prev.getOperand(0).setIsDead(false);
      BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(TargetOpcode::COPY))
          .add(MI.getOperand(0))
          .addReg(Prev.getOperand(0).getReg());
      MI.eraseFromParent();
      changed = true;
    }
  }

  SmallVector<MachineInstr *, 8> Direct;
  SmallPtrSet<const MachineInstr *, 8> BCDead, HLive, LLive;
  if (MF.getProperties().hasTracksLiveness()) {
    for (auto &MBB : MF) {
      if (llvm::none_of(MBB, [](const MachineInstr &MI) {
            if (MI.getOpcode() == Z80::LD8ap)
              return MI.getOperand(1).getReg() == Z80::HL;
            if (MI.getOpcode() == Z80::LD8pa)
              return MI.getOperand(0).getReg() == Z80::HL;
            return MI.isCopy() && MI.getOperand(0).getReg() == Z80::IY &&
                   MI.getOperand(1).getReg() == Z80::DE;
          }))
        continue;
      LiveRegUnits Live(TRI);
      Live.addLiveOuts(MBB);
      for (auto &MI : reverse(MBB)) {
        if ((MI.getOpcode() == Z80::LD8pa ||
             (MI.isCopy() && MI.getOperand(1).getReg() == Z80::A)) &&
            Live.available(Z80::A))
          Direct.push_back(&MI);
        if (MI.isCopy() && MI.getOperand(0).getReg() == Z80::IY &&
            MI.getOperand(1).getReg() == Z80::DE && Live.available(Z80::BC)) {
          BCDead.insert(&MI);
          if (!Live.available(Z80::H))
            HLive.insert(&MI);
          if (!Live.available(Z80::L))
            LLive.insert(&MI);
        }
        Live.stepBackward(MI);
      }
    }
  }

  for (auto *MI : Direct)
    changed |= foldAccumulatorCopy(*MI, TII);

  for (auto &MBB : MF) {
    for (auto MI = MBB.begin(), End = MBB.end(); MI != End;) {
      int64_t NN;
      if (matchOptimizeLoadAddCopy(MBB, *MI, BCDead.contains(&*MI), NN)) {
        // Exchange DE into HL, add the constant through dead BC and restore
        // live halves of the old HL. Use ADD16ao for the two distinct inputs
        // because ADD16aa doubles HL.
        auto Exchange = [&](bool Restore) {
          auto Ex = BuildMI(MBB, MI, MI->getDebugLoc(), TII.get(Z80::EX16DE));
          Register Saved = Restore ? Z80::DE : Z80::HL;
          for (auto &MO : Ex->operands())
            if (MO.isReg() && MO.isUse() && MO.getReg() == Saved)
              MO.setIsUndef(true);
          if (HLive.contains(&*MI))
            Ex.addReg(Restore ? Z80::D : Z80::H, RegState::Implicit);
          if (LLive.contains(&*MI))
            Ex.addReg(Restore ? Z80::E : Z80::L, RegState::Implicit);
        };
        Exchange(false);
        BuildMI(MBB, MI, MI->getDebugLoc(), TII.get(Z80::LD16ri), Z80::BC)
            .addImm(NN);
        BuildMI(MBB, MI, MI->getDebugLoc(), TII.get(Z80::ADD16ao), Z80::HL)
            .addReg(Z80::HL)
            .addReg(Z80::BC, RegState::Kill);
        Exchange(true);
        MI = MBB.erase(MI, std::next(MI, 4));
        changed = true;
        continue;
      }
      ++MI;
    }
  }

  changed |= sinkBankReloads(MF);
  return changed;
}

char Z80PostRewritePass::ID = 0;

FunctionPass *llvm::createZ80PostRewritePass() {
  return new Z80PostRewritePass();
}

static RegisterPass<Z80PostRewritePass> X("z80-post-rewrite",
                                          "Z80 post rewrite",
                                          false /* Only looks at CFG */,
                                          false /* Analysis Pass */);
