//===-- Z80.h - Top-level interface for Z80 representation ------*- C++ -*-===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the entry points for global functions defined in the LLVM
// Z80 back-end.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80_H
#define LLVM_LIB_TARGET_Z80_Z80_H

namespace llvm {

class FunctionPass;
class ModulePass;
class InstructionSelector;
class PassRegistry;
class MachineFunction;
class SlotIndexes;
class Z80RegisterBankInfo;
class Z80Subtarget;
class Z80TargetMachine;

FunctionPass *createZ80PreLegalizeCombiner(bool IsOptNone);
FunctionPass *createZ80PostLegalizeCombiner(bool IsOptNone);
FunctionPass *createZ80StaticStackPass();
FunctionPass *createZ80SelfOrAndOptPass();
InstructionSelector *createZ80InstructionSelector(const Z80TargetMachine &TM,
                                                  Z80Subtarget &,
                                                  Z80RegisterBankInfo &);
FunctionPass *createZ80PostSelectCombiner();
FunctionPass *createZ80MachineEarlyOptimizationPass();
FunctionPass *createZ80MachinePreRAOptimizationPass();
FunctionPass *createZ80PrepareLiveRangesPass();
FunctionPass *createZ80MachineLateOptimizationPass();
FunctionPass *createZ80BranchSelectorPass();
FunctionPass *createZ80PostRewritePass();
/// Forward private-spill reloads from registers and remove overwritten stores
/// after physical assignment. Preserve supplied instruction indexes. Surviving
/// stack live intervals conservatively cover any removed accesses.
bool reuseZ80SpillLoads(MachineFunction &MF, SlotIndexes *Indexes = nullptr);
FunctionPass *createZ80DanglingRegPass();
FunctionPass *createZ80IncrementalLoadingPass();
FunctionPass *createZ80EarlyIncrementalLoadingPass();
FunctionPass *createZ80BlitFolder();
FunctionPass *createZ80UnrollLd();
FunctionPass *createZ80RegisterOptPass();
FunctionPass *createZ80RepeatedStoreOptPass();
FunctionPass *createZ80ExIncOptPass();
FunctionPass *createZ80RegisterAllocator();
FunctionPass *createZ80AlternateRegAllocator();
FunctionPass *createZ80BankRegionAllocator();
FunctionPass *createZ80LateCopyPropagation();
FunctionPass *createZ80StackStream();
ModulePass *createZ80InterruptState();
ModulePass *createZ80StatePromotion(const Z80TargetMachine &TM);
ModulePass *createZ80FastCallPlanner(Z80TargetMachine &TM);
FunctionPass *createZ80PrepareDispatch(const Z80TargetMachine &TM);
FunctionPass *createZ80NarrowCounters(const Z80TargetMachine &TM);
FunctionPass *createZ80PrepareLoops(const Z80TargetMachine &TM);
FunctionPass *createZ80PrepareAddresses(const Z80TargetMachine &TM);
ModulePass *createZ80PrivateMemory();
ModulePass *createZ80InlineBankUpdates();
ModulePass *createZ80InlineLeaf();

void initializeZ80PreLegalizerCombinerPass(PassRegistry &);
void initializeZ80PostLegalizerCombinerPass(PassRegistry &);
void initializeZ80PostSelectCombinerPass(PassRegistry &);
void initializeZ80MachineEarlyOptimizationPass(PassRegistry &);
void initializeZ80MachinePreRAOptimizationPass(PassRegistry &);
void initializeZ80PrepareLiveRangesPass(PassRegistry &);
void initializeZ80MachineLateOptimizationPass(PassRegistry &);
void initializeZ80BranchSelectorPass(PassRegistry &);
void initializeZ80RepeatedStoreOptPass(PassRegistry &);
void initializeZ80ExIncOptPass(PassRegistry &);
void initializeZ80RegisterAllocatorPass(PassRegistry &);
void initializeZ80AlternateRegAllocatorPass(PassRegistry &);
void initializeZ80BankRegionAllocatorPass(PassRegistry &);
void initializeZ80InterruptStatePass(PassRegistry &);
void initializeZ80LateCopyPropagationPass(PassRegistry &);
void initializeZ80StackStreamPass(PassRegistry &);

} // namespace llvm

#endif
