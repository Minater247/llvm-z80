//=- Z80.td - Define Z80 Combine Rules -----------------------*- tablegen -*-=//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
//
//===----------------------------------------------------------------------===//

include "llvm/Target/GlobalISel/Combine.td"

def combine_trunc_shift_matchdata : GIDefMatchData<"Register">;
def combine_trunc_shift : GICombineRule<
  (defs root:$mi, combine_trunc_shift_matchdata:$matchinfo),
  (match (wip_match_opcode G_TRUNC):$mi,
         [{ return matchCombineTruncShift(*${mi}, MRI, ${matchinfo}); }]),
  (apply [{ applyCombineTruncShift(*${mi}, B, Observer, ${matchinfo}); }])>;

def flip_setcc_matchdata : GIDefMatchData<"MachineInstr *">;
def flip_setcc_cond : GICombineRule<
  (defs root:$mi, flip_setcc_matchdata:$matchinfo),
  (match (wip_match_opcode G_XOR):$mi,
         [{ return matchFlipSetCCCond(*${mi}, MRI, ${matchinfo}); }]),
  (apply [{ applyFlipSetCCCond(*${mi}, B, Observer, *${matchinfo}); }])>;

def combine_load_store : GICombineRule<
  (defs root:$mi),
  (match (wip_match_opcode G_LOAD):$mi,
         [{ return matchCombineLoadStore(*${mi}, MRI, AA, VT); }]),
  (apply [{ applyCombineLoadStore(*${mi}, MRI, B, Observer); }])>;

def constant_multiply_matchdata : GIDefMatchData<"ConstantMultiply">;
def constant_multiply : GICombineRule<
  (defs root:$mi, constant_multiply_matchdata:$matchinfo),
  (match (wip_match_opcode G_MUL):$mi,
         [{ return matchConstantMultiply(*${mi}, MRI, STI, ${matchinfo}); }]),
  (apply [{ applyConstantMultiply(*${mi}, B, Observer, ${matchinfo}); }])>;

def page_offset_matchdata : GIDefMatchData<"PageOffset">;
def page_offset : GICombineRule<
  (defs root:$mi, page_offset_matchdata:$matchinfo),
  (match (wip_match_opcode G_PTR_ADD, G_ADD):$mi,
         [{ return matchPageOffset(*${mi}, MRI, VT, ${matchinfo}); }]),
  (apply [{ applyPageOffset(*${mi}, B, Observer, ${matchinfo}); }])>;

def Z80PreLegalizerCombiner
  : GICombiner<"Z80PreLegalizerCombinerImpl",
               [all_combines, combine_trunc_shift, flip_setcc_cond,
                combine_load_store, constant_multiply, page_offset]> {
  let CombineAllMethodName = "tryCombineAllImpl";
}

def Z80PostLegalizerCombiner
  : GICombiner<"Z80PostLegalizerCombinerImpl", [all_combines]> {
  let CombineAllMethodName = "tryCombineAllImpl";
}
