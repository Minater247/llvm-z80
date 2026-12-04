//=== Z80CallingConv.cpp - Z80 Custom Calling Convention Impl   -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the implementation of custom routines for the Z80
// Calling Convention that aren't done by tablegen.
//
//===----------------------------------------------------------------------===//

#include "Z80CallingConv.h"
#include "Z80Subtarget.h"
#include "llvm/ADT/StringSwitch.h"
using namespace llvm;

StringRef llvm::getZ80BankName(MCPhysReg R) {
  switch (R) {
  case Z80::HL_ALT:
    return "hl";
  case Z80::DE_ALT:
    return "de";
  case Z80::BC_ALT:
    return "bc";
  default:
    llvm_unreachable("expected alternate pair");
  }
}

MCPhysReg llvm::getZ80BankPair(StringRef Name) {
  return StringSwitch<MCPhysReg>(Name)
      .Case("hl", Z80::HL_ALT)
      .Case("bc", Z80::BC_ALT)
      .Case("de", Z80::DE_ALT)
      .Default(0);
}

SmallVector<MCPhysReg, 3> llvm::getZ80BankLayout(const Function &F) {
  SmallVector<MCPhysReg, 3> Regs;
  if (F.hasFnAttribute("z80-bank-layout")) {
    StringRef Text = F.getFnAttribute("z80-bank-layout").getValueAsString();
    while (!Text.empty()) {
      auto [Name, Rest] = Text.split(',');
      MCPhysReg R = getZ80BankPair(Name);
      if (!R || llvm::is_contained(Regs, R))
        report_fatal_error("invalid Z80 alternate register layout");
      Regs.push_back(R);
      Text = Rest;
    }
    return Regs;
  }
  // A bank convention without an explicit layout has positional arguments.
  bool AddressesOnly = F.hasFnAttribute("z80-address-arguments");
  StringRef Addresses = F.getFnAttribute(AddressesOnly ? "z80-address-arguments"
                                                       : "z80-bank-addresses")
                            .getValueAsString();
  if (!AddressesOnly && (F.hasFnAttribute("z80-state-bank") ||
                         F.hasFnAttribute("z80-preserve-state-bank") ||
                         F.getCallingConv() == CallingConv::Z80_BankState))
    Regs.push_back(Addresses.empty() &&
                           F.getCallingConv() != CallingConv::Z80_BankState
                       ? Z80::HL_ALT
                       : Z80::BC_ALT);
  if (AddressesOnly || !Addresses.empty())
    Regs.push_back(Z80::HL_ALT);
  if (Addresses.contains(','))
    Regs.push_back(Z80::DE_ALT);
  return Regs;
}

#define GET_CALLING_CONV_IMPL
#include "Z80GenCallingConv.inc"
