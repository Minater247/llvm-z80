//===-- Z80AsmPrinter.cpp - Convert Z80 LLVM code to AT&T assembly --------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file contains a printer that converts from our internal representation
// of machine-dependent LLVM code to Z80 machine code.
//
//===----------------------------------------------------------------------===//

#include "Z80AsmPrinter.h"
#include "MCTargetDesc/Z80InstPrinter.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "MCTargetDesc/Z80TargetStreamer.h"
#include "Z80.h"
#include "Z80JumpTable.h"
#include "Z80Subtarget.h"
#include "llvm/CodeGen/MachineJumpTableInfo.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCSectionELF.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Target/TargetLoweringObjectFile.h"
#include "llvm/Target/TargetMachine.h"
using namespace llvm;

//===----------------------------------------------------------------------===//
// Target Registry Stuff
//===----------------------------------------------------------------------===//

static bool isCode16(const Triple &TT) {
  return TT.getEnvironment() == Triple::CODE16;
}

void Z80AsmPrinter::SetupMachineFunction(MachineFunction &MF) {
  Subtarget = &MF.getSubtarget<Z80Subtarget>();
  AsmPrinter::SetupMachineFunction(MF);
}

void Z80AsmPrinter::emitStartOfAsmFile(Module &M) {
  const Triple &TT = TM.getTargetTriple();
  if (TT.getArch() == Triple::ez80)
    if (auto *TS =
            static_cast<Z80TargetStreamer *>(OutStreamer->getTargetStreamer())) {
      if (isCode16(TT))
        TS->emitCode16();
      else
        TS->emitCode24();
    }
}

void Z80AsmPrinter::emitInlineAsmEnd(const MCSubtargetInfo &StartInfo,
                                     const MCSubtargetInfo *EndInfo,
                                     const MachineInstr *MI) {
  if (StartInfo.getTargetTriple().getArch() != Triple::ez80)
    return;
  bool Was16 = isCode16(StartInfo.getTargetTriple());
  if (!EndInfo || Was16 != isCode16(EndInfo->getTargetTriple()))
    if (auto *TS = static_cast<Z80TargetStreamer *>(
            OutStreamer->getTargetStreamer())) {
      if (Was16)
        TS->emitCode16();
      else
        TS->emitCode24();
    }
}

void Z80AsmPrinter::emitEndOfAsmFile(Module &M) {
  auto *TS =
      static_cast<Z80TargetStreamer *>(OutStreamer->getTargetStreamer());
  if (!TS)
    return;
  for (const auto &Entry : OutContext.getSymbols())
    if (MCSymbol *Sym = Entry.second.Symbol)
      if (!Sym->isDefined())
        TS->emitExtern(Sym);
}

void Z80AsmPrinter::emitJumpTableInfo() {
  const auto *Info = MF->getJumpTableInfo();
  if (!Info)
    return;
  const auto &Tables = Info->getJumpTables();
  if (llvm::none_of(llvm::seq<unsigned>(Tables.size()), [&](unsigned Index) {
        return Z80::getJumpTableLayout(*MF, Index) !=
               Z80::JumpTableLayout::Words;
      }))
    return AsmPrinter::emitJumpTableInfo();

  const auto &TLOF = getObjFileLowering();
  const Function &F = MF->getFunction();
  for (auto [Index, JT] : llvm::enumerate(Tables)) {
    const auto &Entries = JT.MBBs;
    if (Entries.empty())
      continue;
    auto Layout = Z80::getJumpTableLayout(*MF, Index);
    // Separate input sections let the linker place each table independently.
    if (Layout == Z80::JumpTableLayout::RelaxableSplit)
      OutStreamer->switchSection(OutContext.getELFSection(
          ".rodata.jumptable", ELF::SHT_PROGBITS, ELF::SHF_ALLOC, 0, "", false,
          NextTableID++, nullptr));
    else
      OutStreamer->switchSection(TM.Options.EnableStaticDataPartitioning
                                     ? TLOF.getSectionForJumpTable(F, TM, &JT)
                                     : TLOF.getSectionForJumpTable(F, TM));
    emitAlignment(Layout == Z80::JumpTableLayout::AlignedSplit
                      ? Align(256)
                      : Align(Info->getEntryAlignment(MF->getDataLayout())));
    MCSymbol *Table = GetJTISymbol(Index);
    OutStreamer->emitSymbolAttribute(Table, MCSA_ELF_TypeObject);
    OutStreamer->emitLabel(Table);
    if (Layout == Z80::JumpTableLayout::Words) {
      for (auto *MBB : Entries)
        emitJumpTableEntry(*Info, MBB, Index);
    } else {
      for (unsigned Shift : {0u, 8u})
        for (auto *MBB : Entries) {
          auto *Addr = MCSymbolRefExpr::create(MBB->getSymbol(), OutContext);
          OutStreamer->emitValue(
              MCBinaryExpr::createLShr(
                  Addr, MCConstantExpr::create(Shift, OutContext), OutContext),
              1);
        }
    }
    auto Size = Entries.size() * Info->getEntrySize(MF->getDataLayout());
    OutStreamer->emitELFSize(Table, MCConstantExpr::create(Size, OutContext));
  }
}

void Z80AsmPrinter::emitGlobalVariable(const GlobalVariable *GV) {
  if (!OutStreamer->hasRawTextSupport()) {
    AsmPrinter::emitGlobalVariable(GV);
    return;
  }
  Z80TargetStreamer *TS =
      static_cast<Z80TargetStreamer *>(OutStreamer->getTargetStreamer());
  const DataLayout &DL = GV->getParent()->getDataLayout();

  if (GV->hasInitializer()) {
    // Check to see if this is a special global used by LLVM, if so, emit it.
    if (emitSpecialLLVMGlobal(GV))
      return;
  }

  if (!GV->hasInitializer())   // External globals require no extra code.
    return;

  MCSymbol *GVSym = getSymbol(GV);

  GVSym->redefineIfPossible();
  if (GVSym->isDefined() || GVSym->isVariable())
    report_fatal_error("symbol '" + Twine(GVSym->getName()) +
                       "' is already defined");

  SectionKind GVKind = SwitchSectionForGlobal(GV);

  // If the alignment is specified, we *must* obey it.  Overaligning a global
  // with a specified alignment is a prompt way to break globals emitted to
  // sections and expected to be contiguous (e.g. ObjC metadata).
  TS->emitAlign(DL.getPreferredAlign(GV));

  if (GV->hasLocalLinkage())
    TS->emitLocal(GVSym);
  else if (GV->isWeakForLinker())
    TS->emitWeakGlobal(GVSym);
  else
    TS->emitGlobal(GVSym);
  OutStreamer->emitLabel(GVSym);
  if (GVKind.isBSS())
    TS->emitBlock(DL.getTypeAllocSize(GV->getValueType()));
  else
    emitGlobalConstant(DL, GV->getInitializer());
  OutStreamer->addBlankLine();
}

void Z80AsmPrinter::emitGlobalAlias(const Module &M, const GlobalAlias &GA) {
  SwitchSectionForGlobal(GA.getAliaseeObject());
  AsmPrinter::emitGlobalAlias(M, GA);
  OutStreamer->addBlankLine();
}

SectionKind Z80AsmPrinter::SwitchSectionForGlobal(const GlobalObject *GO) {
  SectionKind GOKind = SectionKind::getText();
  MCSection *Section = getObjFileLowering().getTextSection();
  if (GO) {
    GOKind = TargetLoweringObjectFile::getKindForGlobal(GO, TM);
    // Determine to which section this global should be emitted.
    Section = getObjFileLowering().SectionForGlobal(GO, GOKind, TM);
  }
  OutStreamer->switchSection(Section);
  return GOKind;
}

void Z80AsmPrinter::PrintOperand(const MachineInstr *MI, unsigned OpNum,
                                 unsigned SubRegIdx, raw_ostream &O) {
  const MachineOperand &MO = MI->getOperand(OpNum);
  switch (MO.getType()) {
  default:
    llvm_unreachable("<unknown operand type>");
  case MachineOperand::MO_Register: {
    Register Reg = MO.getReg();
    assert(Register::isPhysicalRegister(Reg));
    assert(!MO.getSubReg() && "Subregs should be eliminated!");
    if (SubRegIdx)
      if (Register SubReg =
              getSubtarget().getRegisterInfo()->getSubReg(Reg, SubRegIdx))
        Reg = SubReg;
    O << Z80InstPrinter::getRegisterName(Reg);
    break;
  }
  case MachineOperand::MO_Immediate: {
    O << MO.getImm();
    break;
  }
  case MachineOperand::MO_GlobalAddress: {
    PrintSymbolOperand(MO, O);
    break;
  }
  case MachineOperand::MO_BlockAddress: {
    MCSymbol *Sym = GetBlockAddressSymbol(MO.getBlockAddress());
    Sym->print(O, MAI);
    break;
  }
  }
}

bool Z80AsmPrinter::PrintAsmOperand(const MachineInstr *MI, unsigned OpNum,
                                    const char *ExtraCode, raw_ostream &O) {
  // First try the generic code, which knows about modifiers like 'c' and 'n'.
  if (!AsmPrinter::PrintAsmOperand(MI, OpNum, ExtraCode, O))
    return false;

  // Does this asm operand have a single letter operand modifier?
  unsigned SubIdx = Z80::NoSubRegister;
  if (ExtraCode && ExtraCode[0])
    switch (ExtraCode[0]) {
    default:
      return true; // Unknown modifier.
    case 'b':
      SubIdx = Z80::sub_low;
      break;
    case 'h':
      SubIdx = Z80::sub_high;
      break;
    case 'w':
      SubIdx = Z80::sub_short;
      break;
    }

  PrintOperand(MI, OpNum, SubIdx, O);
  return false;
}

bool Z80AsmPrinter::PrintAsmMemoryOperand(const MachineInstr *MI,
                                          unsigned OpNum, const char *ExtraCode,
                                          raw_ostream &O) {
  // First try the generic code.
  if (!AsmPrinter::PrintAsmMemoryOperand(MI, OpNum, ExtraCode, O))
    return false;

  // Does this asm operand have a single letter operand modifier?
  if (ExtraCode && ExtraCode[0])
    return true; // Unknown modifier.

  O << '(';
  PrintOperand(MI, OpNum, Z80::NoSubRegister, O);
  O << ')';
  return false;
}

// Force static initialization.
extern "C" LLVM_EXTERNAL_VISIBILITY void LLVMInitializeZ80AsmPrinter() {
  RegisterAsmPrinter<Z80AsmPrinter> X(getTheZ80Target());
  RegisterAsmPrinter<Z80AsmPrinter> Y(getTheEZ80Target());
}
