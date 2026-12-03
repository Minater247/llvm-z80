//===-- Z80MCAsmInfo.cpp - Z80 asm properties -----------------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains the declarations of the Z80MCAsmInfo properties.
//
//===----------------------------------------------------------------------===//

#include "Z80MCAsmInfo.h"
#include "llvm/TargetParser/Triple.h"
using namespace llvm;

Z80MCAsmInfoELF::Z80MCAsmInfoELF(const Triple &T,
                                 const MCTargetOptions &Options)
    : MCAsmInfoELF(T, Options) {
  bool Is16Bit = T.isArch16Bit() || T.getEnvironment() == Triple::CODE16;
  CodePointerSize = CalleeSaveStackSlotSize = Is16Bit ? 2 : 3;
  MaxInstLength = 6;
  DollarIsPC = true;
  AllowSingleQuoteInName = true;
  SeparatorString = "\n";
  CommentString = ";";
  AssemblerDialect = !Is16Bit;
  SupportsQuotedNames = false;

  ZeroDirective = "\tds\t";
  AsciiDirective = nullptr;
  AscizDirective = nullptr;
  CharacterLiteralSyntax = ACLS_Unknown;

  Data8bitsDirective = "\tdb\t";
  Data16bitsDirective = "\tdw\t";
  Data24bitsDirective = "\td24\t";
  Data32bitsDirective = "\td32\t";
  Data64bitsDirective = nullptr;

  GlobalDirective = "\t.global\t";
  WeakDirective = "\t.weak\t";

  UseIntegratedAssembler = true;
  UseLogicalShr = false;

  SupportsDebugInformation = true;
}
