//=== Z80CallingConv.h - Z80 Custom Calling Convention Routines -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the custom routines for the Z80 Calling Convention that
// aren't done by tablegen.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_Z80_Z80CALLINGCONV_H
#define LLVM_LIB_TARGET_Z80_Z80CALLINGCONV_H

#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "llvm/CodeGen/CallingConvLower.h"
#include "llvm/IR/CallingConv.h"
#include <optional>

namespace llvm {

class Z80TargetMachine;

/// Return the high byte when the argument range lies in a single 256-byte page.
std::optional<uint8_t> getZ80ArgumentPage(const Argument &A);

/// Check whether the result fits in the primary general-purpose registers.
bool fitsZ80FastCallResult(Type *Ty);

/// Return private output fields in registers when every call communicates
/// them through an unobserved stack buffer.
bool promoteZ80FastCallResults(Module &M, const Z80TargetMachine &TM);

/// Return the alternate pairs in private argument order. Functions with a
/// public interface can carry the same layout for their internal calls.
SmallVector<MCPhysReg, 3> getZ80BankLayout(const Function &F);
MCPhysReg getZ80BankPair(StringRef Name);
StringRef getZ80BankName(MCPhysReg R);

bool RetCC_Z80(unsigned ValNo, MVT ValVT, MVT LocVT,
               CCValAssign::LocInfo LocInfo, ISD::ArgFlagsTy ArgFlags,
               Type *OrigTy, CCState &State);

bool CC_Z80(unsigned ValNo, MVT ValVT, MVT LocVT, CCValAssign::LocInfo LocInfo,
            ISD::ArgFlagsTy ArgFlags, Type *OrigTy, CCState &State);

} // End llvm namespace

#endif
