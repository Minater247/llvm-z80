//===-- Z80Schedule.td - Z80 scheduling model --------------*- tablegen -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

class Z80FamilyModel<int Load> : SchedMachineModel {
  let IssueWidth = 1;
  let MicroOpBufferSize = 0;
  let LoadLatency = Load;
  let MispredictPenalty = 0;
  let CompleteModel = false;
}

class Z80Index<int Op> : MCSchedPredicate<CheckAny<[
    CheckRegOperand<Op, IX>, CheckRegOperand<Op, IY>,
    CheckRegOperand<Op, UIX>, CheckRegOperand<Op, UIY>,
    CheckRegOperand<Op, IXL>, CheckRegOperand<Op, IXH>,
    CheckRegOperand<Op, IYL>, CheckRegOperand<Op, IYH>]>>;

def Z80Model : Z80FamilyModel<7>;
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
  class Z80RegWrite<int Cycles, int Op = 0> : SchedWriteVariant<[
    SchedVar<Z80Index<Op>, [Z80Write<!add(Cycles, 4)>]>,
    SchedVar<NoSchedPred, [Z80Write<Cycles>]>]>;

  // A pointer in IX or IY uses the indexed encoding even when the
  // displacement is zero. The displacement fetch and address calculation
  // make the prefix cost alone insufficient for memory operations.
  class Z80PointerWrite<int Direct, int Indexed, int Op = 0> : SchedWriteVariant<[
    SchedVar<Z80Index<Op>, [Z80Write<Indexed>]>,
    SchedVar<NoSchedPred, [Z80Write<Direct>]>]>;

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

  def : InstRW<[Z80Write<4>], (instrs DAA, HALT)>;
  def : InstRW<[Z80Write<8>], (instrs IM)>;
  def : InstRW<[Z80Write<11>], (instrs IN8am, OUT8ma)>;
  def : InstRW<[Z80Write<12>], (instrs IN16gp, OUT16pg)>;
  def : InstRW<[Z80Write<4>], (instrs NOP, DI, EI, CCF, SCF, CPL, EXAF, EXX16,
                                      EX16DE, LD8gg, RLA, RRA, RLCA, RRCA,
                                      OR8aa, SBC8aa)>;
  def : InstRW<[Z80RegWrite<4>], (instrs INC8r, DEC8r, JP16r)>;
  def : InstRW<[Z80RegWrite<4>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ar$")>;
  def : InstRW<[Z80Write<6>], (instrs INC16s, DEC16s)>;
  def : InstRW<[Z80RegWrite<6>], (instrs INC16r, DEC16r, LD16sa)>;
  def : InstRW<[Z80RegWrite<7>], (instrs LD8ri)>;
  def : InstRW<[Z80PointerWrite<7, 19, 1>], (instrs LD8gp, LD8ap)>;
  def : InstRW<[Z80PointerWrite<7, 19>], (instrs LD8pg, LD8pa)>;
  def : InstRW<[Z80PointerWrite<10, 19>], (instrs LD8pi)>;
  def : InstRW<[Z80PointerWrite<11, 23>], (instrs INC8p, DEC8p)>;
  def : InstRW<[Z80PointerWrite<12, 20>], (instrs BIT8pb)>;
  def : InstRW<[Z80PointerWrite<15, 23>], (instrs RES8pb, SET8pb)>;
  def : InstRW<[Z80PointerWrite<7, 19>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ap$")>;
  def : InstRW<[Z80Write<7>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ai$")>;
  def : InstRW<[Z80Write<8>], (instrs LD8xx, LD8yy)>;
  def : InstRW<[Z80Write<8>], (instrs NEG, BIT8gb, RES8gb, SET8gb)>;
  def : InstRW<[Z80Write<8>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8g$")>;
  def : InstRW<[Z80Write<9>], (instrs LD8ai, LD8ia, LD8ar, LD8ra)>;
  def : InstRW<[Z80RegWrite<10>], (instrs LD16ri, POP16r)>;
  def : InstRW<[Z80Write<10>], (instrs LD16si, JP16, JP16CC, RET16, POP16AF)>;
  def : InstRW<[Z80Write<11>], (instrs PUSH16AF, ADD16rr, RST16)>;
  def : InstRW<[Z80RegWrite<11>], (instrs PUSH16r, ADD16ao, ADD16aa, ADD16as)>;
  def : InstRW<[Z80Write<12>], (instrs JR)>;
  def : InstRW<[Z80Write<13>], (instrs LD8am, LD8ma)>;
  def : InstRW<[Z80Write<14>], (instrs RETI16, RETN16)>;
  def : InstRW<[Z80Write<15>], (instrs ADC16aa, ADC16ao, ADC16as,
                                       SBC16aa, SBC16ao, SBC16as)>;
  def : InstRW<[Z80PointerWrite<15, 23>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8p$")>;
  def : InstRW<[Z80RegWrite<16>], (instrs LD16am)>;
  def : InstRW<[Z80RegWrite<16, 1>], (instrs LD16ma)>;
  def : InstRW<[Z80Write<16>], (instrs LD16rm, LD16mr, LDI16, LDD16)>;
  def : InstRW<[Z80Write<17>], (instrs CALL16)>;
  def : InstRW<[Z80Write<18>], (instrs RLD16, RRD16)>;
  def : InstRW<[Z80Write<19>], (instrs LD8go, LD8og, LD8oi, LD8ro, LD8or)>;
  def : InstRW<[Z80RegWrite<19>], (instrs EX16sa)>;
  def : InstRW<[Z80Write<19>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ao$")>;
  def : InstRW<[Z80Write<20>], (instrs LD16gm, LD16mg, LD16sm, LD16ms, BIT8ob)>;
  def : InstRW<[Z80Write<23>], (instrs INC8o, DEC8o, SET8ob, RES8ob, SET8gob, RES8gob)>;
  def : InstRW<[Z80Write<23>], (instregex "^(RLC?|RRC?|SL[AI]|SR[AL])8g?o$")>;
}

// Z8018x Family MPU User Manual, instruction timing tables. A memory
// write takes one more state than the corresponding read.
def Z180Model : Z80FamilyModel<6>;
let SchedModel = Z180Model in {
  def Z180Core : ProcResource<1> { let BufferSize = 0; }
  class Z180Write<int Cycles> : SchedWriteRes<[Z180Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }
  class Z180RegWrite<int Cycles, int Op = 0> : SchedWriteVariant<[
    SchedVar<Z80Index<Op>, [Z180Write<!add(Cycles, 3)>]>,
    SchedVar<NoSchedPred, [Z180Write<Cycles>]>]>;

  def : InstRW<[Z180Write<3>], (instrs NOP, HALT, DI, EI, CCF, SCF, CPL,
                                    EXX16, EX16DE, RLA, RRA, RLCA, RRCA)>;
  def : InstRW<[Z180RegWrite<3>], (instrs JP16r)>;
  def : InstRW<[Z180Write<4>], (instrs LD8gg, DAA, EXAF, INC8r, DEC8r,
                                    INC16s, DEC16s, OR8aa, SBC8aa)>;
  def : InstRW<[Z180Write<4>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ar$")>;
  def : InstRW<[Z180RegWrite<4>], (instrs INC16r, DEC16r, LD16sa)>;
  def : InstRW<[Z180Write<6>], (instrs LD8gp, LD8ap, LD8ri, LD8ai, LD8ia,
                                    LD8ar, LD8ra, NEG, BIT8gb, IM)>;
  def : InstRW<[Z180Write<6>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ip]$")>;
  def : InstRW<[Z180Write<7>], (instrs LD8pg, LD8pa, TST8ag, ADD16rr, RES8gb, SET8gb)>;
  def : InstRW<[Z180Write<7>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8g$")>;
  def : InstRW<[Z180RegWrite<7>], (instrs ADD16ao, ADD16aa, ADD16as)>;
  def : InstRW<[Z180Write<8>], (instrs JR, JRCC, SLP)>;
  def : InstRW<[Z180Write<9>], (instrs DJNZ, JP16, JP16CC, RET16, POP16AF,
                                    IN8am, IN16gp, LD8pi, LD16si, BIT8pb, TST8ai)>;
  def : InstRW<[Z180RegWrite<9>], (instrs LD16ri, POP16r)>;
  def : InstRW<[Z180Write<10>], (instrs INC8p, DEC8p, ADC16aa, ADC16ao, ADC16as,
                                     SBC16aa, SBC16ao, SBC16as, TST8ap,
                                     OUT8ma, OUT16pg, RET16CC)>;
  def : InstRW<[Z180RegWrite<11>], (instrs PUSH16r)>;
  def : InstRW<[Z180Write<11>], (instrs PUSH16AF, RST16)>;
  def : InstRW<[Z180Write<12>], (instrs LD8am, LDI16, LDD16, CPI16, CPD16, INI16,
                                     IND16, OUTI16, OUTD16, IN8gm, TST8mi,
                                     RETI16, RETN16)>;
  def : InstRW<[Z180Write<13>], (instrs LD8ma, RES8pb, SET8pb, OUT8mg)>;
  def : InstRW<[Z180Write<13>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8p$")>;
  def : InstRW<[Z180Write<14>], (instrs LD8go, LD8ro, LDIR16, LDDR16, CPIR16,
                                     CPDR16, INIR16, INDR16, OUTIR16, OUTDR16,
                                     OTMI16, OTMD16)>;
  def : InstRW<[Z180Write<14>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ao$")>;
  def : InstRW<[Z180RegWrite<15>], (instrs LD16am)>;
  def : InstRW<[Z180Write<15>], (instrs LD16rm, LD8og, LD8or, LD8oi, BIT8ob)>;
  def : InstRW<[Z180RegWrite<16, 1>], (instrs LD16ma)>;
  def : InstRW<[Z180RegWrite<16>], (instrs EX16sa)>;
  def : InstRW<[Z180Write<16>], (instrs LD16mr, CALL16, CALL16CC, RLD16, RRD16,
                                     OTMIR16, OTMDR16)>;
  def : InstRW<[Z180Write<17>], (instrs MLT16r, MLT16s)>;
  def : InstRW<[Z180Write<18>], (instrs LD16gm, LD16sm, INC8o, DEC8o)>;
  def : InstRW<[Z180Write<19>], (instrs LD16mg, LD16ms, RES8ob, SET8ob)>;
  def : InstRW<[Z180Write<19>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8o$")>;
}

// The eZ80 CPU User Manual lists timings in CPU clocks. A repeat
// instruction pays its startup cost only once. The schedule describes
// the steady-state iteration and the cost model adds startup separately.
def EZ80Model : Z80FamilyModel<2>;
let SchedModel = EZ80Model in {
  def EZ80Core : ProcResource<1> { let BufferSize = 0; }
  class EZ80Write<int Cycles> : SchedWriteRes<[EZ80Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }
  class EZ80RegWrite<int Cycles, int Op = 0> : SchedWriteVariant<[
    SchedVar<Z80Index<Op>, [EZ80Write<!add(Cycles, 1)>]>,
    SchedVar<NoSchedPred, [EZ80Write<Cycles>]>]>;

  // Byte loads and stores share an opcode across address widths.
  def EZ80Absolute : SchedWriteVariant<[
    SchedVar<FeatureSchedPredicate<Mode24Bit>, [EZ80Write<5>]>,
    SchedVar<NoSchedPred, [EZ80Write<4>]>]>;
  def : InstRW<[EZ80Absolute], (instrs LD8am, LD8ma)>;

  def : InstRW<[EZ80Write<1>], (instrs NOP, HALT, DI, EI, CCF, SCF, CPL, DAA,
                                    EXAF, EXX16, EXX24, EX16DE, EX24DE, LD8gg,
                                    RLA, RRA, RLCA, RRCA, OR8aa, SBC8aa, ADD16rr,
                                    INC16s, DEC16s, INC24s, DEC24s)>;
  def : InstRW<[EZ80RegWrite<1>], (instrs INC8r, DEC8r, INC16r, DEC16r,
                                       INC24r, DEC24r, LD16sa, LD24sa,
                                       ADD16ao, ADD16aa, ADD16as, ADD24ao,
                                       ADD24aa, ADD24as)>;
  def : InstRW<[EZ80RegWrite<1>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ar$")>;
  def : InstRW<[EZ80RegWrite<2>], (instrs LD8ri)>;
  def : InstRW<[EZ80Write<2>], (instrs LD8gp, LD8pg, LD8ap, LD8pa, LD8xx,
                                    LD8yy, LD8ai, LD8ia, LD8ar, LD8ra, LD8amb,
                                    LD8mba, LD16ia, LD16ai, LD24ai, IM, SLP, STMIX, RSMIX,
                                    NEG, BIT8gb, RES8gb, SET8gb, TST8ag)>;
  def : InstRW<[EZ80Write<2>], (instregex "^(ADC|SBC)(16|24)a[aos]$",
                                    "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ip]$",
                                    "^(RLC?|RRC?|SLA|SR[AL])8g$")>;
  def : InstRW<[EZ80Write<3>], (instrs JR, JRCC, LD8pi, BIT8pb, RES8pb, SET8pb,
                                    TST8ai, TST8ap, LEA16ro, LEA24ro, IN8am,
                                    OUT8ma, IN16gp, IN24gp, OUT16pg, OUT24pg,
                                    CPI16, CPI24, CPD16, CPD24, LD16si, PUSH16AF,
                                    POP16AF)>;
  def : InstRW<[EZ80Write<3>], (instregex "^(LD|CP|IN|OUT|OTM|INM|IN2|OUT2)[ID]R(16|24)$",
                                         "^(IN|OT)[ID]RX(16|24)$")>;
  def : InstRW<[EZ80RegWrite<3>], (instrs LD16ri, PUSH16r, POP16r, JP16r, JP24r)>;
  def : InstRW<[EZ80Write<4>], (instrs LD8go, LD8og, LD8ro, LD8or, INC8p,
                                    DEC8p, DJNZ, JP16, JP16CC, LD16rp, LD16pr,
                                    LD24si, POP24AF, PUSH24AF, IN8gm, OUT8mg, TST8mi)>;
  def : InstRW<[EZ80Write<4>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ao$")>;
  def : InstRW<[EZ80RegWrite<4>], (instrs LD24ri, PUSH24r, POP24r)>;
  def : InstRW<[EZ80Write<5>], (instrs LD8oi, BIT8ob, RES8ob, SET8ob, LD16rm,
                                    LD16mr, LD16ro, LD16or, LD24rp, LD24pr,
                                    PEA16o, RLD16, RRD16, RLD24, RRD24, LD16sm,
                                    CALL16, RET16, RST16, JP24, JP24CC)>;
  def : InstRW<[EZ80Write<5>], (instregex "^(LD|IN|OUT|OTM|INM|IN2|OUT2)[ID](16|24)$",
                                         "^(RLC?|RRC?|SLA|SR[AL])8p$")>;
  def : InstRW<[EZ80RegWrite<5>], (instrs LD16am, EX16sa)>;
  def : InstRW<[EZ80RegWrite<5, 1>], (instrs LD16ma)>;
  def : InstRW<[EZ80Write<6>], (instrs LD16gm, LD16mg, LD16ms, LD24sm, PEA24o,
                                    LD24ro, LD24or, INC8o, DEC8o, MLT16r, MLT16s,
                                    MLT24s, RETI16, RETN16, RET16CC, CALL16CC,
                                    RET24, RST24)>;
  def : InstRW<[EZ80RegWrite<7>], (instrs LD24am, EX24sa)>;
  def : InstRW<[EZ80RegWrite<7, 1>], (instrs LD24ma)>;
  def : InstRW<[EZ80Write<7>], (instrs LD24rm, LD24mr, CALL24, CALL24CC, RET24CC,
                                    RETI24, RETN24)>;
  def : InstRW<[EZ80Write<7>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8o$")>;
  def : InstRW<[EZ80Write<8>], (instrs LD24gm, LD24mg, LD24ms)>;
}

// The Z280 Technical Manual, Appendix E, separates execution from
// instruction fetch. These are execution clocks with a full pipeline,
// aligned cache hits, a 1x Z-BUS and no added wait states. A byte or
// aligned word transfer takes five clocks under those conditions.
def Z280Model : Z80FamilyModel<8>;
let SchedModel = Z280Model in {
  def Z280Core : ProcResource<1> { let BufferSize = 0; }
  class Z280Write<int Cycles> : SchedWriteRes<[Z280Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }
  def : InstRW<[Z280Write<2>], (instrs NOP, EXAF, EXX16, CCF, SCF, CPL, RLA,
                                    RRA, RLCA, RRCA, LD8gg, LD8ri, LD8ai, LD8ia,
                                    LD8ar, LD8ra, LD16ri, LD16si, LD16sa,
                                    OR8aa, SBC8aa, BIT8gb, RES8gb, SET8gb)>;
  def : InstRW<[Z280Write<2>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ir]$",
                                         "^(RLC?|RRC?|SLA|SR[AL])8g$")>;
  def : InstRW<[Z280Write<3>], (instrs DAA, NEG, IM, INC8r, DEC8r, INC16s,
                                    DEC16s, INC16r, DEC16r, ADD16rr, ADD16ao,
                                    ADD16aa, ADD16as, ADC16aa, ADC16ao, ADC16as,
                                    SBC16aa, SBC16ao, SBC16as)>;
  def : InstRW<[Z280Write<4>], (instrs JR, JRCC, JP16, JP16CC, JP16r)>;
  def : InstRW<[Z280Write<5>], (instrs EX16DE)>;
  def : InstRW<[Z280Write<7>], (instrs DJNZ)>;
  def : InstRW<[Z280Write<8>], (instrs DI, EI, LD8gp, LD8pg, LD8ap, LD8pa,
                                    LD8pi, LD8go, LD8og, LD8oi, LD8ro, LD8or,
                                    LD8am, LD8ma, LD16rm, LD16mr, LD16am,
                                    LD16ma, LD16gm, LD16mg, LD16sm, LD16ms,
                                    BIT8pb, BIT8ob, OUT16pg)>;
  def : InstRW<[Z280Write<8>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[po]$")>;
  def : InstRW<[Z280Write<10>], (instrs OUT8ma)>;
  def : InstRW<[Z280Write<12>], (instrs IN16gp, RETN16)>;
  def : InstRW<[Z280Write<13>], (instrs CPI16, CPD16, CPIR16, CPDR16, PUSH16r,
                                     PUSH16AF, RETI16)>;
  def : InstRW<[Z280Write<14>], (instrs IN8am, RET16CC, RET16, RST16, POP16r,
                                     POP16AF, INC8p, DEC8p, INC8o, DEC8o, RES8pb,
                                     SET8pb, RES8ob, SET8ob)>;
  def : InstRW<[Z280Write<14>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8[po]$")>;
  def : InstRW<[Z280Write<15>], (instrs EX16sa, RRD16, RLD16)>;
  def : InstRW<[Z280Write<16>], (instrs CALL16, CALL16CC, HALT)>;
  def : InstRW<[Z280Write<18>], (instrs OUTI16, OUTD16, OUTIR16, OUTDR16)>;
  def : InstRW<[Z280Write<19>], (instrs LDI16, LDD16, LDIR16, LDDR16)>;
  def : InstRW<[Z280Write<22>], (instrs INI16, IND16, INIR16, INDR16)>;
}

// The SM83 instruction reference counts machine cycles. Use four CPU
// clocks per machine cycle for the instructions shared with the Z80.
def GBZ80Model : Z80FamilyModel<8>;
let SchedModel = GBZ80Model in {
  def GBZ80Core : ProcResource<1> { let BufferSize = 0; }
  class GBZ80Write<int Cycles> : SchedWriteRes<[GBZ80Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }
  def : InstRW<[GBZ80Write<4>], (instrs NOP, HALT, DI, EI, CCF, SCF, CPL, DAA,
                                     RLA, RRA, RLCA, RRCA, LD8gg, INC8r, DEC8r,
                                     JP16r, OR8aa, SBC8aa)>;
  def : InstRW<[GBZ80Write<4>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ar$")>;
  def : InstRW<[GBZ80Write<8>], (instrs INC16r, DEC16r, INC16s, DEC16s, LD16sa,
                                     LD8ri, LD8gp, LD8pg, LD8ap, LD8pa, BIT8gb,
                                     RES8gb, SET8gb, ADD16rr, ADD16ao, ADD16aa,
                                     ADD16as)>;
  def : InstRW<[GBZ80Write<8>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ip]$",
                                          "^(RLC?|RRC?|SLA|SR[AL])8g$")>;
  def : InstRW<[GBZ80Write<12>], (instrs JR, JRCC, INC8p, DEC8p, BIT8pb,
                                      LD8pi, LD16ri, LD16si, POP16r, POP16AF)>;
  def : InstRW<[GBZ80Write<16>], (instrs LD8am, LD8ma, PUSH16r, PUSH16AF, RST16,
                                      JP16, JP16CC, RET16, RETI16, RES8pb, SET8pb)>;
  def : InstRW<[GBZ80Write<16>], (instregex "^(RLC?|RRC?|SLA|SR[AL])8p$")>;
  def : InstRW<[GBZ80Write<20>], (instrs LD16ms, RET16CC)>;
  def : InstRW<[GBZ80Write<24>], (instrs CALL16, CALL16CC)>;
}

// Z380 User's Manual, section 5.7 and Table 5-18. Use the upper end
// of the execution time range for aligned bytes and words on the 16-bit
// bus. Reads add four clocks and buffered writes add one. External I/O
// at 1x adds five clocks for a read and two for a write.
def Z380Model : Z80FamilyModel<6>;
let SchedModel = Z380Model in {
  def Z380Core : ProcResource<1> { let BufferSize = 0; }
  class Z380Write<int Cycles> : SchedWriteRes<[Z380Core]> {
    let Latency = Cycles;
    let ReleaseAtCycles = [Cycles];
  }
  def Z380IncDec : SchedWriteVariant<[
    SchedVar<MCSchedPredicate<CheckRegOperand<0, A>>, [Z380Write<2>]>,
    SchedVar<Z80Index<0>, [Z380Write<2>]>,
    SchedVar<NoSchedPred, [Z380Write<3>]>]>;
  def Z380Pop : SchedWriteVariant<[
    SchedVar<Z80Index<0>, [Z380Write<5>]>,
    SchedVar<NoSchedPred, [Z380Write<6>]>]>;
  def : InstRW<[Z380IncDec], (instrs INC8r, DEC8r)>;
  def : InstRW<[Z380Pop], (instrs POP16r)>;
  def : InstRW<[Z380Write<2>], (instrs NOP, HALT, SLP, DI, EI, CCF, SCF, CPL,
                                    NEG, RLA, RRA, RLCA, RRCA, OR8aa, SBC8aa,
                                    TST8ag, TST8ai, LD8gg, LD8ri, LD8xx, LD8yy,
                                    LD8ai, LD8ia, LD8ar, LD8ra, LD16ri, LD16si,
                                    LD16sa, INC16s, DEC16s, INC16r, DEC16r,
                                    ADD16rr, ADD16ao, ADD16aa, ADD16as, ADC16aa,
                                    ADC16ao, ADC16as, SBC16aa, SBC16ao, SBC16as,
                                    BIT8gb, RES8gb, SET8gb, JR, JRCC, JP16, JP16CC,
                                    JP16r)>;
  def : InstRW<[Z380Write<2>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8a[ir]$",
                                         "^(RLC?|RRC?|SLA|SR[AL])8g$")>;
  def : InstRW<[Z380Write<3>], (instrs DAA, EXAF, EXX16, EX16DE)>;
  def : InstRW<[Z380Write<4>], (instrs IM, LD8pg, LD8pa, LD8pi, DJNZ,
                                    PUSH16r, PUSH16AF)>;
  def : InstRW<[Z380Write<5>], (instrs LD8ma, LD16ma, LD16mr, LD16mg, LD16ms,
                                    CALL16, CALL16CC, RST16, OUT8ma, OUT8mg, OUT16pg)>;
  def : InstRW<[Z380Write<6>], (instrs LD8gp, LD8ap, TST8ap, LD8og, LD8or, LD8oi,
                                    RET16, RET16CC, RETI16, RETN16, POP16AF,
                                    BIT8pb, SET8pb, RES8pb)>;
  def : InstRW<[Z380Write<6>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ap$",
                                         "^(RLC?|RRC?|SLA|SR[AL])8p$")>;
  def : InstRW<[Z380Write<7>], (instrs LD8am, LD16am, LD16rm, LD16gm, LD16sm,
                                    MLT16r, MLT16s, INC8p, DEC8p, IN16gp, RLD16,
                                    RRD16, CPI16, CPD16, CPIR16, CPDR16)>;
  def : InstRW<[Z380Write<8>], (instrs LD8go, LD8ro, BIT8ob, SET8ob, RES8ob,
                                    EX16sa, LDI16, LDD16, LDIR16, LDDR16,
                                    IN8am, IN8gm, TST8mi, INI16, IND16, INIR16,
                                    INDR16, OUTI16, OUTD16, OUTIR16, OUTDR16,
                                    OTMI16, OTMD16, OTMIR16, OTMDR16)>;
  def : InstRW<[Z380Write<8>], (instregex "^(ADC|ADD|AND|CP|OR|SBC|SUB|XOR)8ao$",
                                         "^(RLC?|RRC?|SLA|SR[AL])8o$")>;
  def : InstRW<[Z380Write<9>], (instrs INC8o, DEC8o)>;
}
