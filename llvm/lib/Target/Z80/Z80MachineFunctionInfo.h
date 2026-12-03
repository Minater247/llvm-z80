//===-- Z80MachineFunctionInfo.h - Z80 machine function info ----*- C++ -*-===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file declares Z80-specific per-machine-function information.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80MACHINEFUNCTIONINFO_H
#define LLVM_LIB_TARGET_Z80_Z80MACHINEFUNCTIONINFO_H

#include "llvm/CodeGen/MachineFunction.h"

namespace llvm {

/// Track Z80 frame requirements, calling-convention state and bank allocation
/// for a machine function.
class Z80MachineFunctionInfo : public MachineFunctionInfo {
public:
  enum AltFPMode { AFPM_None = 0, AFPM_Partial, AFPM_Full };

private:
  /// Number of bytes of arguments this function has on the stack. All usable
  /// during a tail call.
  unsigned ArgFrameSize = 0;

  /// Size of the callee-saved register portion of the stack frame in bytes.
  unsigned CalleeSavedFrameSize = 0;

  /// Frame index of the start of the variadic argument area.
  int VarArgsFrameIndex = 0;

  /// Virtual register holding the incoming structure-return pointer when the
  /// calling convention requires returning it in a register.
  Register SRetReturnReg = 0;

  /// A frame-index LEA requires expansion and a scavenging frame index.
  bool HasIllegalLEA = false;

  /// Stack arguments are read through balanced POP/PUSH sequences, so the
  /// function needs no dedicated frame pointer.
  bool UsesSPArgumentLoads = false;

  /// Register allocation finished without frame objects or frame-register uses.
  bool HasEmptyFrame = false;

  bool HasSingleBankRegion = false;

  /// The function uses an alternate frame pointer.
  AltFPMode UsesAltFP = AFPM_None;

public:
  Z80MachineFunctionInfo() = default;

  explicit Z80MachineFunctionInfo(const Function &F,
                                  const TargetSubtargetInfo *STI) {}
  explicit Z80MachineFunctionInfo(MachineFunction &MF) {}

  MachineFunctionInfo *
  clone(BumpPtrAllocator &Allocator, MachineFunction &DestMF,
        const DenseMap<MachineBasicBlock *, MachineBasicBlock *> &Src2DstMBB)
      const override {
    return DestMF.cloneInfo<Z80MachineFunctionInfo>(*this);
  }

  unsigned getArgFrameSize() const { return ArgFrameSize; }
  void setArgFrameSize(unsigned Bytes) { ArgFrameSize = Bytes; }

  unsigned getCalleeSavedFrameSize() const { return CalleeSavedFrameSize; }
  void setCalleeSavedFrameSize(unsigned Bytes) { CalleeSavedFrameSize = Bytes; }

  int getVarArgsFrameIndex() const { return VarArgsFrameIndex; }
  void setVarArgsFrameIndex(int Idx) { VarArgsFrameIndex = Idx; }

  Register getSRetReturnReg() const { return SRetReturnReg; }
  void setSRetReturnReg(Register Reg) { SRetReturnReg = Reg; }

  bool getHasIllegalLEA() const { return HasIllegalLEA; }
  void setHasIllegalLEA(bool V = true) { HasIllegalLEA = V; }

  bool usesSPArgumentLoads() const { return UsesSPArgumentLoads; }
  void setUsesSPArgumentLoads() { UsesSPArgumentLoads = true; }

  bool hasEmptyFrame() const { return HasEmptyFrame; }
  void setHasEmptyFrame() { HasEmptyFrame = true; }

  bool hasSingleBankRegion() const { return HasSingleBankRegion; }
  void setHasSingleBankRegion() { HasSingleBankRegion = true; }

  AltFPMode getUsesAltFP() const { return UsesAltFP; }
  void setUsesAltFP(AltFPMode V) { UsesAltFP = V; }
};

} // End llvm namespace

#endif
