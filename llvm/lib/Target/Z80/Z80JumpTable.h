//===-- Z80JumpTable.h - Z80 jump table layouts -----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80JUMPTABLE_H
#define LLVM_LIB_TARGET_Z80_Z80JUMPTABLE_H

namespace llvm {
class MachineFunction;

namespace Z80 {
enum class JumpTableLayout { Words, Split, RelaxableSplit, AlignedSplit };

/// Return the layout shared by the dispatch sequence and the table emitter.
JumpTableLayout getJumpTableLayout(const MachineFunction &MF, unsigned Index);
} // namespace Z80
} // namespace llvm

#endif
