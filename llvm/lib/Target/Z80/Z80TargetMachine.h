//===-- Z80TargetMachine.h - Define TargetMachine for the Z80 ---*- C++ -*-===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file declares the Z80 specific subclass of TargetMachine.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80TARGETMACHINE_H
#define LLVM_LIB_TARGET_Z80_Z80TARGETMACHINE_H

#include "Z80Subtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/CodeGen/CodeGenTargetMachineImpl.h"
#include "llvm/Support/CodeGen.h"
#include <memory>
#include <optional>

namespace llvm {

struct Z80FastCallLayout {
  SmallVector<MCPhysReg, 4> Args;
  SmallVector<MCPhysReg, 4> Results;
};

class Z80TargetMachine : public CodeGenTargetMachineImpl {
  DenseMap<const Function *, Z80FastCallLayout> FastCalls;
  std::unique_ptr<TargetLoweringObjectFile> TLOF;
  mutable StringMap<std::unique_ptr<Z80Subtarget>> SubtargetMap;

public:
  Z80TargetMachine(const Target &T, const Triple &TT, StringRef CPU,
                   StringRef FS, const TargetOptions &Options,
                   std::optional<Reloc::Model> RM,
                   std::optional<CodeModel::Model> CM, CodeGenOptLevel OL,
                   bool JIT);
  ~Z80TargetMachine() override = default;
  bool useIPRA() const override { return true; }
  TargetTransformInfo getTargetTransformInfo(const Function &F) const override;
  ScheduleDAGInstrs *
  createMachineScheduler(MachineSchedContext *C) const override;
  void reset() override;
  void planFastCalls(Module &M);
  const Z80FastCallLayout *getFastCallLayout(const Function *F) const {
    auto It = FastCalls.find(F);
    return It == FastCalls.end() ? nullptr : &It->second;
  }
  const Z80Subtarget *getSubtargetImpl(const Function &F) const override;

  // Set up the pass pipeline.
  TargetPassConfig *createPassConfig(PassManagerBase &PM) override;
  TargetLoweringObjectFile *getObjFileLowering() const override {
    return TLOF.get();
  }

  MachineFunctionInfo *createMachineFunctionInfo(
      BumpPtrAllocator &Allocator, const Function &F,
      const TargetSubtargetInfo *STI) const override;
};

} // end namespace llvm

#endif
