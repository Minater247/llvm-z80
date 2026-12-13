//===- Z80PrivateMemory.cpp - Cache private byte state ===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Z80.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/BranchProbabilityInfo.h"
#include "llvm/Analysis/CycleAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"
#include <memory>

using namespace llvm;
using namespace llvm::PatternMatch;

static cl::opt<bool> CachePrivateMemory(
    "z80-cache-private-memory", cl::Hidden, cl::init(true),
    cl::desc("Keep private byte state across unrelated calls"));

static cl::opt<bool> CachePrivateLeafLoops(
    "z80-cache-private-leaf-loops", cl::Hidden, cl::init(true),
    cl::desc("Keep private byte state in unconditional leaf loops"));

namespace {
/// Cache private globals across loops and synchronize them at observing calls.
class Z80PrivateMemory : public ModulePass {
public:
  static char ID;
  Z80PrivateMemory() : ModulePass(ID) {}
  StringRef getPassName() const override {
    return "Z80 private memory caching";
  }
  bool runOnModule(Module &M) override;
};
} // namespace

/// Store only the changed byte of a private word update. The preserved byte
/// must come from a same-block load of that word, with no intervening write
/// to it or opaque operation. Volatile, atomic and escaping objects retain
/// their full accesses.
static bool narrowPrivateWordStores(Module &M) {
  bool Changed = false;
  for (GlobalVariable &G : M.globals()) {
    if (!G.hasLocalLinkage() || G.isConstant() || G.isThreadLocal() ||
        G.getAddressSpace() || !G.getValueType()->isIntegerTy(16))
      continue;
    SmallVector<StoreInst *, 8> Stores;
    bool Private = true;
    for (User *U : G.users()) {
      if (auto *L = dyn_cast<LoadInst>(U))
        Private &= L->isSimple() && L->getType()->isIntegerTy(16);
      else if (auto *S = dyn_cast<StoreInst>(U)) {
        Private &= S->isSimple() && S->getPointerOperand() == &G &&
                   S->getValueOperand()->getType()->isIntegerTy(16);
        Stores.push_back(S);
      } else
        Private = false;
    }
    if (!Private)
      continue;
    for (StoreInst *S : Stores) {
      if (S->getFunction()->hasOptNone() ||
          S->getFunction()->hasFnAttribute(Attribute::Naked))
        continue;
      Value *Old = nullptr, *New = nullptr;
      ConstantInt *Keep = nullptr, *Replace = nullptr;
      if (!match(S->getValueOperand(),
                 m_c_Or(m_c_And(m_CombineAnd(m_Value(Old),
                                            m_Load(m_Specific(&G))),
                                 m_ConstantInt(Keep)),
                        m_c_And(m_Value(New), m_ConstantInt(Replace)))))
        continue;
      auto *L = dyn_cast<LoadInst>(Old);
      if (!L || L->getPointerOperand() != &G ||
          L->getParent() != S->getParent() || !L->comesBefore(S) ||
          (Keep->getZExtValue() != 0xff00 && Keep->getZExtValue() != 0xff) ||
          (Keep->getValue() ^ Replace->getValue()) != 0xffff)
        continue;
      bool Safe = true;
      unsigned Budget = 64;
      for (auto I = std::next(L->getIterator()); I != S->getIterator(); ++I) {
        if (!Budget-- || isa<CallBase, FenceInst, AtomicRMWInst,
                             AtomicCmpXchgInst>(*I) ||
            (isa<LoadInst>(*I) && cast<LoadInst>(*I).isAtomic()) ||
            (isa<StoreInst>(*I) &&
             (cast<StoreInst>(*I).isAtomic() ||
              getUnderlyingObject(cast<StoreInst>(*I).getPointerOperand()) == &G))) {
          Safe = false;
          break;
        }
      }
      if (!Safe)
        continue;
      IRBuilder<> B(S);
      bool High = Keep->getZExtValue() == 0xff;
      Value *Pointer = &G;
      unsigned Offset = High == M.getDataLayout().isLittleEndian();
      if (Offset)
        Pointer = B.CreateConstGEP1_32(B.getInt8Ty(), Pointer, Offset);
      if (High)
        New = B.CreateLShr(New, 8);
      auto *Narrow = B.CreateStore(B.CreateTrunc(New, B.getInt8Ty()), Pointer);
      Narrow->setAlignment(commonAlignment(S->getAlign(), Offset));
      S->eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

/// Cache nonescaping byte globals across loop iterations. Synchronize cached
/// values around calls that may read or write them. Unknown calls synchronize
/// every cached value. Preserve volatile and atomic accesses.
bool Z80PrivateMemory::runOnModule(Module &M) {
  if (!CachePrivateMemory)
    return false;
  bool Changed = narrowPrivateWordStores(M);
  DenseMap<Function *, SmallVector<CallInst *, 8>> Calls;
  SmallPtrSet<Function *, 16> Unsupported;
  for (Function &F : M)
    for (Instruction &I : instructions(F)) {
      if (isa<FenceInst, AtomicRMWInst, AtomicCmpXchgInst>(I) ||
          (isa<LoadInst>(I) && cast<LoadInst>(I).isAtomic()) ||
          (isa<StoreInst>(I) && cast<StoreInst>(I).isAtomic()))
        Unsupported.insert(&F);
      if (auto *CB = dyn_cast<CallBase>(&I)) {
        if (!isa<CallInst>(CB) || CB->isMustTailCall() ||
            CB->hasOperandBundles() || !CB->doesNotThrow())
          Unsupported.insert(&F);
        else
          Calls[&F].push_back(cast<CallInst>(CB));
      }
    }
  DenseMap<Function *, std::unique_ptr<DominatorTree>> DTs;
  DenseMap<Function *, std::unique_ptr<LoopInfo>> Loops;
  DenseMap<Function *, std::unique_ptr<BranchProbabilityInfo>> Probabilities;
  DenseMap<Function *, std::unique_ptr<BlockFrequencyInfo>> Frequencies;
  for (GlobalVariable &G : make_early_inc_range(M.globals())) {
    if (!G.hasLocalLinkage() || G.isConstant() || G.isThreadLocal() ||
        G.getAddressSpace() || !G.getValueType()->isIntegerTy(8))
      continue;
    enum { Read = 1, Write = 2 };
    DenseMap<Function *, unsigned> Effects;
    DenseMap<Function *, SmallVector<Instruction *, 8>> Accesses;
    bool Valid = true;
    for (User *U : G.users()) {
      auto *L = dyn_cast<LoadInst>(U);
      auto *S = dyn_cast<StoreInst>(U);
      if ((!L && !S) ||
          (L && (!L->isSimple() || L->getType() != G.getValueType())) ||
          (S && (!S->isSimple() || S->getPointerOperand() != &G ||
                 S->getValueOperand()->getType() != G.getValueType()))) {
        Valid = false;
        break;
      }
      auto *I = cast<Instruction>(U);
      Effects[I->getFunction()] |= L ? Read : Write;
      Accesses[I->getFunction()].push_back(I);
    }
    if (!Valid || Accesses.empty())
      continue;
    auto CallEffects = [&](CallInst *C) -> unsigned {
      Function *F = C->getCalledFunction();
      if (F && !F->isDeclaration() && !F->isInterposable())
        return Effects.lookup(F);
      if (C->doesNotAccessMemory() && C->hasFnAttr(Attribute::NoCallback))
        return 0;
      return Read | Write;
    };
    bool More;
    do {
      More = false;
      for (Function &F : M) {
        unsigned E = Effects.lookup(&F);
        if (Unsupported.contains(&F))
          E |= Read | Write;
        for (CallInst *C : Calls[&F])
          E |= CallEffects(C);
        if (E != Effects.lookup(&F)) {
          Effects[&F] = E;
          More = true;
        }
      }
    } while (More);
    SmallPtrSet<StoreInst *, 4> ExitStores;
    for (Function &F : M) {
      auto It = Accesses.find(&F);
      if (It == Accesses.end() || It->second.size() < 2 ||
          Unsupported.contains(&F) || F.hasOptNone() ||
          F.hasFnAttribute(Attribute::Naked) ||
          llvm::any_of(Calls[&F], [](CallInst *C) {
            if (C->doesNotAccessMemory() && C->hasFnAttr(Attribute::NoCallback))
              return false;
            auto *Callee = C->getCalledFunction();
            return !Callee || Callee->isDeclaration() ||
                   Callee->isInterposable();
          }))
        continue;
      auto &DT = DTs[&F];
      auto &LI = Loops[&F];
      if (!DT) {
        DT = std::make_unique<DominatorTree>(F);
        LI = std::make_unique<LoopInfo>(*DT);
      }
      // A nonescaping byte cannot change within a read-only leaf. Late
      // specialization can expose repeated reads after scalar optimization, so
      // share their value at their common dominator.
      if (Effects.lookup(&F) == Read &&
          llvm::all_of(Calls[&F], [](CallInst *C) {
            return C->doesNotAccessMemory() &&
                   C->hasFnAttr(Attribute::NoCallback);
          })) {
        BasicBlock *Block = It->second.front()->getParent();
        for (Instruction *I : drop_begin(It->second)) {
          Block = DT->findNearestCommonDominator(Block, I->getParent());
          if (!Block)
            break;
        }
        if (Block) {
          IRBuilder<> B(&*Block->getFirstInsertionPt());
          auto *Value = B.CreateLoad(G.getValueType(), &G, "private.value");
          for (Instruction *I : It->second) {
            I->replaceAllUsesWith(Value);
            I->eraseFromParent();
          }
          Changed = true;
          continue;
        }
      }
      BasicBlock *Header = It->second.front()->getParent();
      Loop *HeaderLoop = LI->getLoopFor(Header);
      // A leaf cursor loop amortizes its entry load and exit store even
      // when its body contains only one load/store pair. Requiring the
      // header on every returning path avoids charging empty-loop exits
      // for this unconditional cache.
      bool LeafLoop = CachePrivateLeafLoops && Calls[&F].empty() && HeaderLoop &&
                      HeaderLoop->getHeader() == Header &&
                      llvm::all_of(It->second, [&](Instruction *I) {
                        return I->getParent() == Header;
                      }) &&
                      llvm::any_of(It->second, [](Instruction *I) {
                        return isa<LoadInst>(I);
                      }) &&
                      llvm::any_of(It->second, [](Instruction *I) {
                        return isa<StoreInst>(I);
                      }) &&
                      llvm::all_of(F, [&](BasicBlock &BB) {
                        return !isa<ReturnInst>(BB.getTerminator()) ||
                               DT->dominates(Header, &BB);
                      });
      if (!LeafLoop && llvm::none_of(It->second, [&](Instruction *I) {
            Loop *L = LI->getLoopFor(I->getParent());
            return L && llvm::any_of(Calls[&F], [&](CallInst *C) {
                     return L->contains(C->getParent()) && !CallEffects(C);
                   });
          }))
        continue;
      unsigned AccessCount = 0, SyncCount = 0;
      for (Instruction *I : It->second)
        AccessCount += LI->getLoopFor(I->getParent()) != nullptr;
      for (CallInst *C : Calls[&F])
        if (LI->getLoopFor(C->getParent())) {
          unsigned E = CallEffects(C);
          SyncCount += !!E + !!(E & Write);
        }
      // An observed global has to be published at every observing call.
      // Retaining infrequently changed configuration would add stores at
      // those calls instead of removing accesses from the loop.
      if (!LeafLoop && AccessCount <= SyncCount * 2 + 2) {
        // A dispatcher may synchronize state in one arm and retain it locally
        // in the others. Weight synchronizing calls by execution frequency so
        // cold handlers do not prevent caching in hot paths. Build this
        // analysis only when the inexpensive count rejects the candidate.
        auto &BFI = Frequencies[&F];
        if (!BFI) {
          auto &BPI = Probabilities[&F];
          CycleInfo CI;
          CI.compute(F);
          BPI = std::make_unique<BranchProbabilityInfo>(F, CI);
          BFI = std::make_unique<BlockFrequencyInfo>(F, *BPI, CI);
        }
        auto Frequency = [&](BasicBlock *BB) -> double {
          return BFI->getBlockFreq(BB).getFrequency();
        };
        double AccessCost = 0;
        double SyncCost = Frequency(&F.getEntryBlock());
        bool Written = Effects.lookup(&F) & Write;
        for (Instruction *I : It->second)
          AccessCost += Frequency(I->getParent());
        for (CallInst *C : Calls[&F]) {
          unsigned E = CallEffects(C);
          if (E)
            SyncCost += Frequency(C->getParent()) *
                        (unsigned(Written) + bool(E & Write));
        }
        if (Written)
          for (BasicBlock &BB : F)
            if (isa<ReturnInst>(BB.getTerminator()))
              SyncCost += Frequency(&BB);
        if (AccessCost <= SyncCost)
          continue;
      }
      // Begin caching where all direct accesses are reachable. Keeping the
      // cache inside this dominated region leaves early exits and unrelated
      // calls outside it untouched. Start outside loops so a backedge keeps
      // the current SSA value instead of reloading unpublished memory.
      BasicBlock *Root = It->second.front()->getParent();
      for (Instruction *I : It->second) {
        Root = DT->findNearestCommonDominator(Root, I->getParent());
        if (!Root) {
          Root = &F.getEntryBlock();
          break;
        }
      }
      while (LI->getLoopFor(Root))
        Root = DT->getNode(Root)->getIDom()->getBlock();
      SmallPtrSet<BasicBlock *, 32> Region;
      for (BasicBlock &BB : F)
        if (DT->dominates(Root, &BB))
          Region.insert(&BB);
      IRBuilder<> B(&*F.getEntryBlock().getFirstInsertionPt());
      bool Written = Effects.lookup(&F) & Write;
      SmallPtrSet<Instruction *, 16> Publish;
      if (Written) {
        // A synchronizing call leaves the cache equal to memory. Another
        // observer in the same block needs a store only after a local
        // write. Keeping this distinction also makes unused reloads dead
        // when several observers execute consecutively. Block entries are
        // conservative because a predecessor may have changed the cache.
        SmallPtrSet<Instruction *, 16> Writes;
        for (Instruction *I : It->second)
          if (isa<StoreInst>(I))
            Writes.insert(I);
        for (BasicBlock &BB : F) {
          if (!Region.contains(&BB))
            continue;
          bool Dirty = &BB != Root;
          for (Instruction &I : BB) {
            if (Writes.contains(&I))
              Dirty = true;
            else if (auto *C = dyn_cast<CallInst>(&I)) {
              if (CallEffects(C)) {
                if (Dirty)
                  Publish.insert(C);
                Dirty = false;
              }
            } else if (I.isTerminator() && Dirty &&
                       (isa<ReturnInst>(I) ||
                        llvm::any_of(successors(&BB), [&](BasicBlock *Succ) {
                          return !Region.contains(Succ);
                        }))) {
              Publish.insert(&I);
            }
          }
        }
      }
      auto *Slot = B.CreateAlloca(G.getValueType(), nullptr, "private.slot");
      B.SetInsertPoint(Root, Root == &F.getEntryBlock()
                                 ? std::next(Slot->getIterator())
                                 : Root->getFirstInsertionPt());
      B.CreateStore(B.CreateLoad(G.getValueType(), &G), Slot);
      for (Instruction *I : It->second)
        I->setOperand(isa<LoadInst>(I) ? 0 : 1, Slot);
      for (CallInst *C : Calls[&F]) {
        if (!Region.contains(C->getParent()))
          continue;
        unsigned E = CallEffects(C);
        if (!E)
          continue;
        B.SetInsertPoint(C);
        if (Publish.contains(C))
          B.CreateStore(B.CreateLoad(G.getValueType(), Slot), &G);
        if (E & Write) {
          B.SetInsertPoint(C->getNextNode());
          B.CreateStore(B.CreateLoad(G.getValueType(), &G), Slot);
        }
      }
      if (Written)
        for (BasicBlock &BB : F)
          if (auto *T = BB.getTerminator(); Publish.contains(T)) {
            B.SetInsertPoint(T);
            auto *Store = B.CreateStore(B.CreateLoad(G.getValueType(), Slot), &G);
            ExitStores.insert(Store);
          }
      PromoteMemToReg({Slot}, *DT);
      F.setMemoryEffects(MemoryEffects::unknown());
      for (User *U : F.users())
        if (auto *C = dyn_cast<CallBase>(U))
          C->setMemoryEffects(MemoryEffects::unknown());
      Changed = true;
    }

    // A cursor initialized on every invocation can become entirely local
    // after promotion. Keep publications at barriers and any value read by
    // another function, including the next invocation of the same function.
    if (!ExitStores.empty() && G.hasGlobalUnnamedAddr() && !G.hasSection() &&
        llvm::all_of(G.users(), [&](User *U) {
          if (auto *S = dyn_cast<StoreInst>(U))
            return ExitStores.contains(S);
          return isa<LoadInst>(U) && U->use_empty();
        })) {
      while (!G.use_empty())
        cast<Instruction>(G.user_back())->eraseFromParent();
      G.eraseFromParent();
    }
  }
  return Changed;
}

char Z80PrivateMemory::ID;
ModulePass *llvm::createZ80PrivateMemory() { return new Z80PrivateMemory(); }
