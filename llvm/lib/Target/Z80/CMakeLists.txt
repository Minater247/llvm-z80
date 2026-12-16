add_llvm_component_group(Z80)

set(LLVM_TARGET_DEFINITIONS Z80.td)

llvm_tablegen(EZ80GenAsmWriter.inc -gen-asm-writer -asmwriternum=1)
llvm_tablegen(Z80GenAsmWriter.inc -gen-asm-writer)
llvm_tablegen(Z80GenAsmMatcher.inc -gen-asm-matcher)
llvm_tablegen(Z80GenCallingConv.inc -gen-callingconv)
llvm_tablegen(Z80GenPostLegalizeGICombiner.inc -gen-global-isel-combiner
              -combiners="Z80PostLegalizerCombiner")
llvm_tablegen(Z80GenPreLegalizeGICombiner.inc -gen-global-isel-combiner
              -combiners="Z80PreLegalizerCombiner")
llvm_tablegen(Z80GenGlobalISel.inc -gen-global-isel)
llvm_tablegen(Z80GenInstrInfo.inc -gen-instr-info)
llvm_tablegen(Z80GenRegisterBank.inc -gen-register-bank)
llvm_tablegen(Z80GenRegisterInfo.inc -gen-register-info)
llvm_tablegen(Z80GenSubtargetInfo.inc -gen-subtarget)

add_public_tablegen_target(Z80CommonTableGen)

set(sources
  GISel/Z80BlitFolder.cpp
  GISel/Z80CallLowering.cpp
  GISel/Z80DanglingRegPass.cpp
  GISel/Z80EarlyIncrementalLoadingPass.cpp
  GISel/Z80IncrementalLoadingPass.cpp
  GISel/Z80InlineAsmLowering.cpp
  GISel/Z80InstructionSelector.cpp
  GISel/Z80StaticStackPass.cpp
  GISel/Z80LegalizerInfo.cpp
  GISel/Z80PostLegalizerCombiner.cpp
  GISel/Z80PostRewritePass.cpp
  GISel/Z80PreLegalizerCombiner.cpp
  GISel/Z80RegisterBankInfo.cpp
  GISel/Z80RegisterOptPass.cpp
  GISel/Z80SelfOrAndOptPass.cpp
  GISel/Z80Tracker.cpp
  GISel/Z80UnrollLd.cpp
  Z80StackStream.cpp
  Z80StatePromotion.cpp
  Z80FastCall.cpp
  Z80PrepareDispatch.cpp
  Z80PrepareLoops.cpp
  Z80PrepareAddresses.cpp
  Z80PrivateMemory.cpp
  Z80BankRegionAllocator.cpp
  Z80InlineLeaf.cpp
  Z80InterruptState.cpp
  Z80LateCopyPropagation.cpp
  Z80AlternateRegAllocator.cpp
  Z80AsmPrinter.cpp
  Z80BranchSelector.cpp
  Z80CallingConv.cpp
  Z80FrameLowering.cpp
  Z80ISelLowering.cpp
  Z80InstrInfo.cpp
  Z80MCInstLower.cpp
  Z80MachineScheduler.cpp
  Z80MachineEarlyOptimization.cpp
  Z80MachineLateOptimization.cpp
  Z80MachinePreRAOptimization.cpp
  Z80PostSelectCombiner.cpp
  Z80RegisterAllocator.cpp
  Z80RegisterInfo.cpp
  Z80RepeatedStoreOptPass.cpp
  Z80ExIncOptPass.cpp
  Z80Subtarget.cpp
  Z80TargetMachine.cpp
  Z80TargetObjectFile.cpp
  )

add_llvm_target(Z80CodeGen ${sources}
  LINK_COMPONENTS
  AsmPrinter
  CodeGen
  Core
  GlobalISel
  MC
  SelectionDAG
  Support
  Target
  TransformUtils
  Z80Desc
  Z80Info

  ADD_TO_COMPONENT
  Z80
  )

add_subdirectory(AsmParser)
add_subdirectory(MCTargetDesc)
add_subdirectory(TargetInfo)
