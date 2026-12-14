//===-- Z80Schedule.td - Z80 scheduling model --------------*- tablegen -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

def Z80Model : SchedMachineModel {
  let IssueWidth = 1;
  let MicroOpBufferSize = 0;
  let LoadLatency = 7;
  let MispredictPenalty = 0;
  let CompleteModel = false;
}

let SchedModel = Z80Model in {
  // The processor is occupied for the entire instruction. Each cycle here
  // represents one T-state with no external wait states.
  def Z80Core : ProcResource<1> {
    let BufferSize = 0;
  }
  class Z80Write<int Cycles> : SchedWriteRes<[Z80Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }

  // The DD and FD prefixes take four T-states. A virtual register has
  // the base timing until allocation determines the encoding.
  class Z80Index<int Op> : MCSchedPredicate<CheckAny<[
    CheckRegOperand<Op, IX>, CheckRegOperand<Op, IY>,
    CheckRegOperand<Op, IXL>, CheckRegOperand<Op, IXH>,
    CheckRegOperand<Op, IYL>, CheckRegOperand<Op, IYH>]>>;
  class Z80RegWrite<int Cycles, int Op = 0> : SchedWriteVariant<[
    SchedVar<Z80Index<Op>, [Z80Write<!add(Cycles, 4)>]>,
    SchedVar<NoSchedPred, [Z80Write<Cycles>]>]>;

  // A static schedule accounts for the taken path of conditional control
  // transfers. Branch selection also prices the fallthrough path of JR.
  def : InstRW<[Z80Write<11>], (instrs RET16CC)>;
  def : InstRW<[Z80Write<12>], (instrs JRCC)>;
  def : InstRW<[Z80Write<13>], (instrs DJNZ)>;
  def : InstRW<[Z80Write<17>], (instrs CALL16CC)>;

  // Block operations occupy the core for 21 T-states per repeating
  // iteration. The last iteration takes the single-step time of 16.
  def : InstRW<[Z80Write<16>], (instrs CPI16, CPD16, INI16, IND16, OUTI16, OUTD16)>;
  def : InstRW<[Z80Write<21>], (instrs LDIR16, LDDR16, CPIR16, CPDR16,
                                      INIR16, INDR16, OUTIR16, OUTDR16)>;

  def : InstRW<[Z80Write<4>], (instrs NOP, DI, EI, CCF, SCF, CPL, EXAF, EXX16,
                                      EX16DE, LD8gg, RLA, RRA, RLCA, RRCA,
                                      OR8aa, SBC8aa)>;
  def : InstRW<[Z80RegWrite<4>], (instrs INC8r, DEC8r, JP16r)>;
  def : InstRW<[Z80RegWrite<4>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ar$")>;
  def : InstRW<[Z80Write<6>], (instrs INC16s, DEC16s)>;
  def : InstRW<[Z80RegWrite<6>], (instrs INC16r, DEC16r, LD16sa)>;
  def : InstRW<[Z80RegWrite<7>], (instrs LD8ri)>;
  def : InstRW<[Z80Write<7>], (instrs LD8gp, LD8pg, LD8ap, LD8pa)>;
  def : InstRW<[Z80Write<7>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ip]$")>;
  def : InstRW<[Z80Write<8>], (instrs LD8xx, LD8yy)>;
  def : InstRW<[Z80Write<8>], (instrs NEG, BIT8gb, RES8gb, SET8gb)>;
  def : InstRW<[Z80Write<8>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8g$")>;
  def : InstRW<[Z80Write<9>], (instrs LD8ai, LD8ia, LD8ar, LD8ra)>;
  def : InstRW<[Z80RegWrite<10>], (instrs LD16ri, POP16r)>;
  def : InstRW<[Z80Write<10>], (instrs LD16si, LD8pi, JP16, JP16CC, RET16, POP16AF)>;
  def : InstRW<[Z80Write<11>], (instrs INC8p, DEC8p, PUSH16AF, ADD16rr, RST16)>;
  def : InstRW<[Z80RegWrite<11>], (instrs PUSH16r, ADD16ao, ADD16aa, ADD16as)>;
  def : InstRW<[Z80Write<12>], (instrs JR, BIT8pb)>;
  def : InstRW<[Z80Write<13>], (instrs LD8am, LD8ma)>;
  def : InstRW<[Z80Write<14>], (instrs RETI16, RETN16)>;
  def : InstRW<[Z80Write<15>], (instrs RES8pb, SET8pb, ADC16aa, ADC16ao, ADC16as,
                                       SBC16aa, SBC16ao, SBC16as)>;
  def : InstRW<[Z80Write<15>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8p$")>;
  def : InstRW<[Z80RegWrite<16>], (instrs LD16am)>;
  def : InstRW<[Z80RegWrite<16, 1>], (instrs LD16ma)>;
  def : InstRW<[Z80Write<16>], (instrs LD16rm, LD16mr, LDI16, LDD16)>;
  def : InstRW<[Z80Write<17>], (instrs CALL16)>;
  def : InstRW<[Z80Write<18>], (instrs RLD16, RRD16)>;
  def : InstRW<[Z80Write<19>], (instrs LD8go, LD8og, LD8oi, LD8ro, LD8or)>;
  def : InstRW<[Z80RegWrite<19>], (instrs EX16sa)>;
  def : InstRW<[Z80Write<19>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ao$")>;
  def : InstRW<[Z80Write<20>], (instrs LD16gm, LD16mg, LD16sm, LD16ms, BIT8ob)>;
  def : InstRW<[Z80Write<23>], (instrs INC8o, DEC8o, SET8ob, RES8ob)>;
  def : InstRW<[Z80Write<23>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8o$")>;
}
