//===- Z80RepeatedImmediate.h - Share byte immediates -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80REPEATEDIMMEDIATE_H
#define LLVM_LIB_TARGET_Z80_Z80REPEATEDIMMEDIATE_H

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "llvm/CodeGen/TargetInstrInfo.h"

namespace llvm::Z80 {
inline unsigned registerALU(unsigned Opc) {
  switch (Opc) {
  default:
    return 0;
  case Z80::ADD8ai:
    return Z80::ADD8ar;
  case Z80::ADC8ai:
    return Z80::ADC8ar;
  case Z80::SUB8ai:
    return Z80::SUB8ar;
  case Z80::SBC8ai:
    return Z80::SBC8ar;
  case Z80::AND8ai:
    return Z80::AND8ar;
  case Z80::OR8ai:
    return Z80::OR8ar;
  case Z80::XOR8ai:
    return Z80::XOR8ar;
  case Z80::CP8ai:
    return Z80::CP8ar;
  }
}

inline SmallVector<MachineInstr *, 4> repeatedImmediate(MachineBasicBlock &BB) {
  // An immediate costs one extra byte and three extra T-states. Three uses
  // in the header recover the two-byte, seven-T-state load on the first trip.
  SmallDenseMap<int64_t, unsigned, 4> Counts;
  unsigned Best = 2;
  int64_t Value = 0;
  for (auto &MI : BB) {
    if (MI.isBundled() || !registerALU(MI.getOpcode()) ||
        !MI.getOperand(0).isImm())
      continue;
    int64_t K = MI.getOperand(0).getImm();
    if (unsigned N = ++Counts[K]; N > Best) {
      Value = K;
      Best = N;
    }
  }
  if (Best == 2)
    return {};

  SmallVector<MachineInstr *, 4> Uses;
  for (auto &MI : BB)
    if (!MI.isBundled() && registerALU(MI.getOpcode()) &&
        MI.getOperand(0).isImm() && MI.getOperand(0).getImm() == Value)
      Uses.push_back(&MI);
  return Uses;
}

inline void useRegisterOperand(ArrayRef<MachineInstr *> Uses, Register R,
                               const TargetInstrInfo &TII) {
  for (auto *MI : Uses) {
    MI->setDesc(TII.get(registerALU(MI->getOpcode())));
    MI->getOperand(0).ChangeToRegister(R, false);
  }
}
} // namespace llvm::Z80
#endif
