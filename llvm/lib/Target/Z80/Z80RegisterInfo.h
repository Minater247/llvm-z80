//===-- Z80RegisterInfo.h - Z80 Register Information Impl -------*- C++ -*-===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the Z80 implementation of the TargetRegisterInfo class.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80REGISTERINFO_H
#define LLVM_LIB_TARGET_Z80_Z80REGISTERINFO_H

#include "llvm/CodeGen/TargetRegisterInfo.h"

#define GET_REGINFO_HEADER
#include "Z80GenRegisterInfo.inc"

namespace llvm {
class Triple;
class Z80Subtarget;

class Z80RegisterInfo final : public Z80GenRegisterInfo {
  const Z80Subtarget &ST;
  /// The target uses 24-bit registers.
  bool Is24Bit;

  /// Physical stack-pointer register for the selected word mode.
  Register StackPtr;

public:
  /// Return the alternate byte selected by EXX, or zero for other registers.
  static MCRegister getExchangedByte(MCRegister R);

  /// Mark the byte R as live through EXX. Return true if a use was added.
  bool addExchangeUse(MachineInstr &MI, MCRegister R) const;

  Z80RegisterInfo(const Triple &TT, const Z80Subtarget &ST);

  /// Scale spill weights by the generated cost in the function's size or speed
  /// mode, including scratch preservation for index-register spills.
  float getSpillWeightScaleFactor(const TargetRegisterClass *RC,
                                  const MachineFunction &MF) const override;

  bool trackLivenessAfterRegAlloc(const MachineFunction &MF) const override {
    // Z80MachineLateOptimization requires liveness.
    return true;
  }

  const TargetRegisterClass *
  getLargestLegalSuperClass(const TargetRegisterClass *RC,
                            const MachineFunction &) const override;

  unsigned getRegPressureLimit(const TargetRegisterClass *RC,
                               MachineFunction &MF) const override;

  /// Return a zero-terminated list of callee-saved registers.
  const MCPhysReg *getCalleeSavedRegs(const MachineFunction *MF) const override;
  const uint32_t *getCallPreservedMask(const MachineFunction &MF,
                                       CallingConv::ID CC) const override;
  /// Include the pairs preserved by a private callee's register layout.
  const uint32_t *getCalleePreservedMask(const MachineFunction &MF,
                                         CallingConv::ID CC,
                                         const Function *Callee) const;
  const uint32_t *getNoPreservedMask() const override;
  ArrayRef<MCPhysReg>
  getIntraCallClobberedRegs(const MachineFunction *MF) const override;

  /// Return the set of registers unavailable for allocation in this function,
  /// including special registers and any reserved banks.
  BitVector getReservedRegs(const MachineFunction &MF) const override;

  bool requiresRegisterScavenging(const MachineFunction &MF) const override {
    return true;
  }
  bool requiresFrameIndexScavenging(
      const MachineFunction &MF) const override {
    return true;
  }
  bool requiresFrameIndexReplacementScavenging(
      const MachineFunction &MF) const override {
    return true;
  }

  bool saveScavengerRegister(MachineBasicBlock &MBB,
                             MachineBasicBlock::iterator MI,
                             MachineBasicBlock::iterator &UseMI,
                             const TargetRegisterClass *RC,
                             Register Reg) const override;

  bool eliminateFrameIndex(MachineBasicBlock::iterator MI, int SPAdj,
                           unsigned FIOperandNum,
                           RegScavenger *RS = nullptr) const override;

  // Support for virtual base registers.
  bool requiresVirtualBaseRegisters(const MachineFunction &MF) const override;
  int64_t getFrameIndexInstrOffset(const MachineInstr *MI,
                                   int FIOperandNum) const override;
  bool needsFrameBaseReg(MachineInstr *MI, int64_t Offset) const override;
  Register materializeFrameBaseRegister(MachineBasicBlock *MBB, int FrameIdx,
                                        int64_t Offset) const override;
  void resolveFrameIndex(MachineInstr &MI, Register BaseReg,
                         int64_t Offset) const override;
  bool isFrameOffsetLegal(const MachineInstr *MI, Register BaseReg,
                          int64_t Offset) const override;

  // Debug information queries.
  Register getFrameRegister(const MachineFunction &MF) const override;
  Register getStackRegister() const { return StackPtr; }

  /// \brief SrcRC and DstRC will be morphed into NewRC if this returns true.
  bool shouldCoalesce(MachineInstr *MI,
                      const TargetRegisterClass *SrcRC,
                      unsigned SubReg,
                      const TargetRegisterClass *DstRC,
                      unsigned DstSubReg,
                      const TargetRegisterClass *NewRC,
                      LiveIntervals &LIS) const override;
};
} // End llvm namespace

#endif
