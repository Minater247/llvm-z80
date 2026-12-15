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

namespace llvm::Z80 {

class Timing {
  TargetSchedModel Model;
  StringRef CPU;

public:
  explicit Timing(const Z80Subtarget &ST) : CPU(ST.getTuneCPU()) {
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
  unsigned loadPairImmediate() const { return cycles(LD16si); }
  unsigned incrementPair() const { return cycles(INC16s); }

  unsigned scalarCopy(unsigned Count, unsigned Increments) const {
    return Count * (cycles(LD8ap) + cycles(LD8pa)) +
           Increments * incrementPair();
  }

  static double probability(const MachineBasicBlock &From,
                            const MachineBasicBlock &To) {
    auto P = MachineBranchProbabilityInfo().getEdgeProbability(&From, &To);
    return double(P.getNumerator()) / P.getDenominator();
  }

  double conditional(unsigned Opcode, double Taken) const {
    unsigned Skip;
    switch (Opcode) {
    case JRCC:
      Skip = CPU == "z180" ? 6 : 7;
      break;
    case JP16CC:
      Skip = CPU == "z180" ? 6 : cycles(Opcode);
      break;
    case CALL16CC:
      Skip = CPU == "z180" ? 6 : 10;
      break;
    case RET16CC:
      Skip = 5;
      break;
    default:
      llvm_unreachable("Expected conditional control transfer");
    }
    return Skip + Taken * (double(cycles(Opcode)) - Skip);
  }

  /// Return the time for the number of iterations actually executed.
  /// The final iteration falls through without rewinding the program counter.
  uint64_t repeat(unsigned Opcode, uint64_t Iterations) const {
    if (!Iterations)
      return 0;
    return (Iterations - 1) * cycles(Opcode) + cycles(LDI16);
  }
};

} // namespace llvm::Z80

#endif
