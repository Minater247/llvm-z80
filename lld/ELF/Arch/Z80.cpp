//===- Z80.cpp ------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "InputFiles.h"
#include "LinkerScript.h"
#include "OutputSections.h"
#include "Symbols.h"
#include "Target.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Support/Endian.h"

using namespace llvm;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace llvm::ELF;
using namespace lld;
using namespace lld::elf;

namespace {
class Z80 final : public TargetInfo {
public:
  Z80(Ctx &ctx) : TargetInfo(ctx) {
    defaultCommonPageSize = 1;
    defaultMaxPageSize = 1;
    defaultImageBase = 0;
    trapInstr = {0x76, 0x76, 0x76, 0x76}; // HALT
  }
  bool relaxOnce(int pass) const override;
  void relocateAlloc(InputSection &sec, uint8_t *buf) const override;
  uint32_t calcEFlags() const override;
  RelExpr getRelExpr(RelType type, const Symbol &s,
                     const uint8_t *loc) const override;
  int64_t getImplicitAddend(const uint8_t *buf, RelType type) const override;
  void relocate(uint8_t *loc, const Relocation &rel,
                uint64_t val) const override;
};
} // namespace

uint32_t Z80::calcEFlags() const {
  uint32_t flags = 0;
  for (InputFile *file : ctx.objectFiles) {
    uint32_t f = cast<ObjFile<ELF32LE>>(file)->getObj().getHeader().e_flags;
    switch (f) {
    case EF_Z80_MACH_Z80:
    case EF_Z80_MACH_Z180:
    case EF_Z80_MACH_EZ80_Z80:
    case EF_Z80_MACH_EZ80_ADL:
      break;
    default:
      ErrAlways(ctx) << file << ": unsupported Z80 ELF flags: " << f;
      continue;
    }
    if (flags &&
        (flags == EF_Z80_MACH_EZ80_ADL) != (f == EF_Z80_MACH_EZ80_ADL)) {
      ErrAlways(ctx) << file << ": cannot link Z80 16-bit and eZ80 ADL objects";
      continue;
    }
    // Retain the most capable required ISA within the selected address mode.
    flags = std::max(flags, f);
  }
  return flags ? flags : EF_Z80_MACH_Z80;
}

RelExpr Z80::getRelExpr(RelType type, const Symbol &s,
                        const uint8_t *loc) const {
  switch (type) {
  case R_Z80_NONE:
    return R_NONE;
  case R_Z80_8_PCREL:
    return R_PC;
  case R_Z80_8:
  case R_Z80_8_DIS:
  case R_Z80_JT16:
  case R_Z80_16:
  case R_Z80_24:
  case R_Z80_32:
  case R_Z80_BYTE0:
  case R_Z80_BYTE1:
  case R_Z80_BYTE2:
  case R_Z80_BYTE3:
  case R_Z80_WORD0:
  case R_Z80_WORD1:
  case R_Z80_RST:
  case R_Z80_16_BE:
    return R_ABS;
  default:
    Err(ctx) << getErrorLoc(ctx, loc) << "unknown relocation (" << type.v
             << ") against symbol " << &s;
    return R_NONE;
  }
}

int64_t Z80::getImplicitAddend(const uint8_t *buf, RelType type) const {
  if (type != R_Z80_NONE)
    Err(ctx) << getErrorLoc(ctx, buf)
             << "Z80 requires RELA relocations with explicit addends";
  return 0;
}

void Z80::relocate(uint8_t *loc, const Relocation &rel, uint64_t val) const {
  switch (rel.type) {
  case R_Z80_NONE:
    break;
  case R_Z80_8:
    checkIntUInt(ctx, loc, val, 8, rel);
    *loc = val;
    break;
  case R_Z80_8_DIS:
  case R_Z80_8_PCREL:
    checkInt(ctx, loc, val, 8, rel);
    *loc = val;
    break;
  case R_Z80_JT16:
  case R_Z80_16:
    checkIntUInt(ctx, loc, val, 16, rel);
    write16le(loc, val);
    break;
  case R_Z80_24:
    checkIntUInt(ctx, loc, val, 24, rel);
    write16le(loc, val);
    loc[2] = val >> 16;
    break;
  case R_Z80_32:
    write32le(loc, val);
    break;
  case R_Z80_BYTE0:
  case R_Z80_BYTE1:
  case R_Z80_BYTE2:
  case R_Z80_BYTE3:
    *loc = val >> (8 * (rel.type - R_Z80_BYTE0));
    break;
  case R_Z80_WORD0:
  case R_Z80_WORD1:
    write16le(loc, val >> (16 * (rel.type - R_Z80_WORD0)));
    break;
  case R_Z80_RST:
    if (val & ~uint64_t(0x38))
      Err(ctx) << getErrorLoc(ctx, loc) << "invalid Z80 restart address "
               << utohexstr(val) << " for " << rel.sym;
    *loc = 0xc7 | (val & 0x38);
    break;
  case R_Z80_16_BE:
    checkIntUInt(ctx, loc, val, 16, rel);
    write16be(loc, val);
    break;
  default:
    llvm_unreachable("unknown relocation");
  }
}

// LD HL,base follows either a copy of the index into C or E, or a
// zero extension of an index already in that register. Both sequences
// end in an indirect jump. Leave subsequent instructions at their original
// offsets so that branches crossing the dispatch keep their displacements.
void Z80::relocateAlloc(InputSection &sec, uint8_t *buf) const {
  TargetInfo::relocateAlloc(sec, buf);
  if (!ctx.arg.relax || ctx.arg.emitRelocs || !(sec.flags & SHF_EXECINSTR))
    return;
  for (const Relocation &rel : sec.relocs()) {
    if (rel.type != R_Z80_JT16 || rel.offset < 2 ||
        rel.offset > sec.getSize() || sec.getSize() - rel.offset < 8)
      continue;
    uint8_t *addr = buf + rel.offset;
    if (addr[-1] != 0x21 || addr[0])
      continue;
    uint8_t *start;
    uint8_t index;
    uint8_t *add;
    if (addr[-2] == 0) {
      if (rel.offset < 3 || (addr[-3] != 0x06 && addr[-3] != 0x16))
        continue;
      start = addr - 3;
      index = addr[-3] == 0x06 ? 1 : 3;
      add = addr + 2;
      if (*add != (index == 1 ? 0x09 : 0x19))
        continue;
    } else {
      uint8_t low = addr[-2] & 0xf8;
      bool de = low == 0x58;
      if (sec.getSize() - rel.offset < 10 || (!de && low != 0x48) ||
          (addr[-2] & 7) == 6 || addr[2] != (de ? 0x16 : 0x06) || addr[3] ||
          addr[4] != (de ? 0x19 : 0x09))
        continue;
      start = addr - 2;
      index = addr[-2] & 7;
      add = addr + 4;
    }
    static constexpr uint8_t tail[] = {0x7e, 0x24, 0x66, 0x6f, 0xe9};
    if (memcmp(add + 1, tail, sizeof(tail)))
      continue;
    uint8_t page = addr[1];
    start[0] = 0x68 | index;
    start[1] = 0x26;
    start[2] = page;
    memcpy(start + 3, tail, sizeof(tail));
    std::fill(start + 8, add + 6, 0);
  }
}

// Only use a spill position that appends to the region. Inserting a
// table before another input could consume space reserved for alignment
// or displace an explicitly placed section.
static bool canAppend(PotentialSpillSection *slot, uint64_t reserved) {
  auto *os = slot->getParent();
  auto *mr = os->memRegion;
  if (!mr || os->lmaRegion || os->addr + os->size != mr->curPos ||
      (mr->curPos & 255) || slot->addralign > 256 ||
      mr->curPos - mr->getOrigin() + reserved + 512 > mr->getLength())
    return false;
  for (auto *cmd : llvm::reverse(os->commands)) {
    auto *isd = dyn_cast<InputSectionDescription>(cmd);
    if (!isd)
      return false;
    for (auto *sec : llvm::reverse(isd->sections)) {
      if (sec == slot)
        return true;
      if (!isa<PotentialSpillSection>(sec))
        return false;
    }
  }
  return false;
}

bool Z80::relaxOnce(int) const {
  auto &script = *ctx.script;
  if (!ctx.arg.relax || ctx.arg.emitRelocs ||
      script.potentialSpillLists.empty())
    return false;
  // Resolve overflows before reserving any spare capacity for jump tables.
  for (auto &[name, mr] : script.memoryRegions)
    if (mr->curPos - mr->getOrigin() > mr->getLength())
      return false;

  SmallSetVector<InputSection *, 4> tables;
  SmallVector<InputSection *, 0> storage;
  for (auto *os : ctx.outputSections) {
    if (!(os->flags & SHF_EXECINSTR))
      continue;
    for (auto *sec : getInputSections(*os, storage)) {
      if (isa<PotentialSpillSection>(sec))
        continue;
      for (const Relocation &rel : sec->relocs()) {
        if (rel.type != R_Z80_JT16)
          continue;
        auto *sym = dyn_cast<Defined>(rel.sym);
        if (!sym || sym->value || rel.addend)
          continue;
        auto *table = dyn_cast_if_present<InputSection>(sym->section);
        if (table && table->getSize() == 512 && (table->getVA() & 255) &&
            script.potentialSpillLists.contains(table))
          tables.insert(table);
      }
    }
  }

  DenseMap<MemoryRegion *, uint64_t> reserved;
  for (auto *table : tables) {
    auto *from = table->getParent();
    auto &list = script.potentialSpillLists.find(table)->second;
    for (auto *slot = list.head; slot; slot = slot->next) {
      auto *to = slot->getParent();
      if (!to || to->memRegion == from->memRegion ||
          !canAppend(slot, reserved.lookup(to->memRegion)))
        continue;
      for (SectionCommand *cmd : from->commands)
        if (auto *isd = dyn_cast<InputSectionDescription>(cmd))
          llvm::erase(isd->sections, table);
      *llvm::find(slot->isd->sections, slot) = table;
      table->parent = to;
      table->addralign = slot->addralign;
      // A subsequent layout pass may spill the table again. Only later
      // matches in the script remain available after this move.
      for (auto *prev = list.head; prev != slot; prev = prev->next)
        llvm::erase(prev->isd->sections, prev);
      if (slot->next)
        list.head = slot->next;
      else
        script.potentialSpillLists.erase(table);
      reserved[to->memRegion] += table->getSize();
      break;
    }
  }
  return !reserved.empty();
}

void elf::setZ80TargetInfo(Ctx &ctx) { ctx.target.reset(new Z80(ctx)); }
