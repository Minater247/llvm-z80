//===-- Z80Timing.h - Z80 instruction execution costs ------------*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80TIMING_H
#define LLVM_LIB_TARGET_Z80_Z80TIMING_H

#include "Z80Subtarget.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/MC/MCInstBuilder.h"

namespace llvm::Z80 {

class Timing {
  TargetSchedModel Model;
  StringRef CPU;
  bool ADL;

public:
  explicit Timing(const Z80Subtarget &ST) : CPU(ST.getTuneCPU()), ADL(ST.is24Bit()) {
    Model.init(&ST);
  }

  bool available() const { return Model.hasInstrSchedModel(); }

  unsigned cycles(unsigned Opcode) const {
    return Model.computeInstrLatency(Opcode);
  }

  unsigned cycles(const MachineInstr &MI) const {
    return Model.computeInstrLatency(&MI);
  }

  // The SP opcodes have the same timing as unprefixed register pairs
  // and do not need a physical operand to resolve an index prefix.
  unsigned loadPairImmediate() const { return cycles(ADL ? LD24si : LD16si); }
  unsigned incrementPair() const { return cycles(ADL ? INC24s : INC16s); }

  unsigned scalarCopy(unsigned Count, unsigned Increments) const {
    // The scalar sequence uses two unprefixed pairs. Supply both operands
    // so the scheduling model can resolve the memory addressing mode.
    unsigned Load = Model.computeInstrLatency(
        MCInstBuilder(LD8ap).addReg(A).addReg(ADL ? UHL : HL));
    unsigned Store = Model.computeInstrLatency(
        MCInstBuilder(LD8pa).addReg(ADL ? UDE : DE).addReg(A));
    return Count * (Load + Store) + Increments * incrementPair();
  }

  static double probability(const MachineBasicBlock &From,
                            const MachineBasicBlock &To) {
    auto P = MachineBranchProbabilityInfo().getEdgeProbability(&From, &To);
    return double(P.getNumerator()) / P.getDenominator();
  }

  unsigned fallthrough(unsigned Opcode) const {
    if (CPU == "z380")
      return 2;
    if (CPU == "z280")
      return 3;
    if (CPU == "ez80") {
      switch (Opcode) {
      case JP16CC:
      case CALL16CC:
        return 3;
      case JP24CC:
      case CALL24CC:
        return 4;
      case JRCC:
      case RET16CC:
      case RET24CC:
        return 2;
      default:
        llvm_unreachable("Expected conditional control transfer");
      }
    }
    switch (Opcode) {
    case JRCC:
      return CPU == "z180" ? 6 : 7;
    case JP16CC:
      return CPU == "z180" ? 6 : cycles(Opcode);
    case CALL16CC:
      return CPU == "z180" ? 6 : 10;
    case RET16CC:
      return 5;
    default:
      llvm_unreachable("Expected conditional control transfer");
    }
  }

  double conditional(unsigned Opcode, double Taken) const {
    double Skip = fallthrough(Opcode);
    return Skip + Taken * (cycles(Opcode) - Skip);
  }

  double conditionalJump(double Taken) const {
    return conditional(ADL ? JP24CC : JP16CC, Taken);
  }

  /// Return the time to transfer Count bytes, including setup internal
  /// to the instruction. A zero count means the instruction is skipped.
  uint64_t repeat(uint64_t Count) const {
    if (!Count)
      return 0;
    uint64_t Step = cycles(ADL ? LDIR24 : LDIR16);
    return (Count - 1) * Step + cycles(ADL ? LDI24 : LDI16);
  }
};

} // namespace llvm::Z80

#endif
