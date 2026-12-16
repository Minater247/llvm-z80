//===-- Z80TargetMachine.cpp - Define TargetMachine for the Z80 -----------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file defines the Z80 specific subclass of TargetMachine.
//
//===----------------------------------------------------------------------===//

#include "Z80TargetMachine.h"
#include "GISel/Z80LegalizerInfo.h"
#include "MCTargetDesc/Z80MCTargetDesc.h"
#include "TargetInfo/Z80TargetInfo.h"
#include "Z80.h"
#include "Z80MachineFunctionInfo.h"
#include "Z80Subtarget.h"
#include "Z80TargetObjectFile.h"
#include "Z80Timing.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/CallGraphSCCPass.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/SimplifyQuery.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/CodeGen/BasicTTIImpl.h"
#include "llvm/CodeGen/GlobalISel/CSEInfo.h"
#include "llvm/CodeGen/GlobalISel/CallLowering.h"
#include "llvm/CodeGen/GlobalISel/IRTranslator.h"
#include "llvm/CodeGen/GlobalISel/InstructionSelect.h"
#include "llvm/CodeGen/GlobalISel/Legalizer.h"
#include "llvm/CodeGen/GlobalISel/RegBankSelect.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/CodeGen/TargetLoweringObjectFileImpl.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/InitializePasses.h"
#include "llvm/MC/TargetRegistry.h"
using namespace llvm;

namespace {
class Z80TTIImpl final : public BasicTTIImplBase<Z80TTIImpl> {
  using BaseT = BasicTTIImplBase<Z80TTIImpl>;
  friend BaseT;
  const Z80Subtarget *ST;
  const Z80TargetLowering *TLI;
  const Z80Subtarget *getST() const { return ST; }
  const Z80TargetLowering *getTLI() const { return TLI; }

  static bool hasScaledBitIndex(Loop *L) {
    using namespace PatternMatch;
    auto *IV = L->getCanonicalInductionVariable();
    if (!IV)
      return false;

    // A variable shift needs a counted loop or a sequence of bit tests.
    // Unrolling can also turn each scaled index into a constant displacement.
    auto Index = m_CombineOr(m_Specific(IV), m_ZExt(m_Specific(IV)));
    bool ConstantMask = false, ScaledIndex = false;
    for (auto *BB : L->blocks())
      for (auto &I : *BB) {
        if (I.getOpcode() != Instruction::Shl || !I.getType()->isIntegerTy() ||
            I.getType()->getIntegerBitWidth() > 16)
          continue;
        ConstantMask |= match(&I, m_Shl(m_ConstantInt(), Index));
        ScaledIndex |= match(&I, m_Shl(Index, m_ConstantInt()));
        if (ConstantMask && ScaledIndex)
          return true;
      }
    return false;
  }

  static bool isShortPortLoop(Loop *L, unsigned Count, ScalarEvolution &SE) {
    if (L->getLoopLatch() != L->getHeader() &&
        L->getExitingBlock() == L->getHeader())
      --Count;
    if (Count < 2 || Count > 4 || L->getNumBlocks() > 4)
      return false;

    // A fixed port needs only one address register for the whole sequence.
    // Folding the induction variable into the data can remove the counter
    // and its update. Include any status polls in the expansion budget.
    unsigned Accesses = 0, Ops = 0;
    bool VaryingData = false;
    for (auto *BB : L->blocks())
      for (auto &I : *BB) {
        if (auto *Store = dyn_cast<StoreInst>(&I)) {
          if (!Store->isVolatile() || Store->isAtomic() ||
              !Store->getValueOperand()->getType()->isIntegerTy(8) ||
              !L->isLoopInvariant(Store->getPointerOperand()))
            return false;
          if (auto *Step = dyn_cast<SCEVAddRecExpr>(
                  SE.getSCEV(Store->getValueOperand())))
            VaryingData |= Step->getLoop() == L && Step->isAffine() &&
                           isa<SCEVConstant>(Step->getStepRecurrence(SE));
          ++Accesses;
        } else if (auto *Load = dyn_cast<LoadInst>(&I)) {
          if (!Load->isVolatile() || Load->isAtomic() ||
              !Load->getType()->isIntegerTy(8) ||
              !L->isLoopInvariant(Load->getPointerOperand()))
            return false;
          ++Accesses;
        } else if (!isa<UncondBrInst, CondBrInst, PHINode>(I)) {
          if (!isa<BinaryOperator, ICmpInst, CastInst>(I) || I.isIntDivRem())
            return false;
          ++Ops;
        }
      }
    return VaryingData && Accesses * Count <= 6 && Ops * Count <= 16;
  }

  static bool isShortPageLoop(Loop *L, unsigned Count) {
    // A wrapping cursor becomes an INC or DEC of the low register. The
    // generic cost includes the masks and merge on every iteration, while
    // the loop counter can consume the last free register in a byte stream.
    using namespace PatternMatch;
    auto *Latch = L->getLoopLatch();
    if (!Latch || L->getNumBlocks() > 2)
      return false;
    bool PageCursor = llvm::any_of(L->getHeader()->phis(), [&](PHINode &PN) {
      if (!PN.getType()->isIntegerTy(16))
        return false;
      Value *Next = PN.getIncomingValueForBlock(Latch);
      ConstantInt *Step, *Page;
      auto Low = m_And(m_Add(m_Specific(&PN), m_ConstantInt(Step)),
                       m_SpecificInt(255));
      auto High = m_And(m_Specific(&PN), m_SpecificInt(0xff00));
      // A constant page can be folded into the address at the use, leaving
      // only the wrapping offset on the backedge.
      bool Offset = match(Next, Low) && llvm::any_of(PN.users(), [&](User *U) {
        return match(U, m_c_Or(m_Specific(&PN), m_ConstantInt(Page))) &&
               !(Page->getZExtValue() & 255);
      });
      if (!Offset && !match(Next, m_c_Or(Low, High)) &&
          !(match(Next, m_c_Or(Low, m_ConstantInt(Page))) &&
            !(Page->getZExtValue() & 255)))
        return false;
      int64_t Stride = Step->getSExtValue();
      return Stride && Stride >= -2 && Stride <= 2;
    });
    if (!PageCursor)
      return false;

    unsigned Accesses = 0;
    for (auto *BB : L->blocks())
      for (auto &I : *BB) {
        if (auto *Load = dyn_cast<LoadInst>(&I)) {
          if (!Load->isSimple() || !Load->getType()->isIntegerTy(8))
            return false;
          ++Accesses;
        } else if (auto *Store = dyn_cast<StoreInst>(&I)) {
          if (!Store->isSimple() ||
              !Store->getValueOperand()->getType()->isIntegerTy(8))
            return false;
          ++Accesses;
        } else if (I.mayHaveSideEffects() || I.mayReadFromMemory() ||
                   (isa<CallBase>(I) && !isa<SaturatingInst>(I)) ||
                   I.isIntDivRem())
          return false;
      }
    // A test in the header counts the final visit that skips the body.
    if (Latch != L->getHeader() && L->getExitingBlock() == L->getHeader())
      --Count;
    return Accesses && Count && Count <= 24 / Accesses;
  }

public:
  Z80TTIImpl(const Z80TargetMachine *TM, const Function &F)
      : BaseT(TM, F.getDataLayout()), ST(TM->getSubtargetImpl(F)),
        TLI(ST->getTargetLowering()) {}

  TypeSize getRegisterBitWidth(
      TargetTransformInfo::RegisterKind Kind) const override {
    return TypeSize::getFixed(Kind == TargetTransformInfo::RGK_Scalar
                                 ? (ST->is24Bit() ? 24 : 16)
                                 : 0);
  }

  unsigned getNumberOfRegisters(unsigned ClassID) const override {
    // Loop transforms budget the four primary pairs available alongside the
    // usual IX frame pointer. Alternate-bank transfers are priced after
    // instruction selection, and the target has no vector registers.
    return ClassID == 0 ? 4 : 0;
  }

  void getUnrollingPreferences(Loop *L, ScalarEvolution &SE,
                               TargetTransformInfo::UnrollingPreferences &UP,
                               OptimizationRemarkEmitter *ORE) const override {
    BaseT::getUnrollingPreferences(L, SE, UP, ORE);
    if (!ST->is16Bit() || ST->hasEZ80Ops() || L->getNumBlocks() > 8)
      return;
    if (!L->getHeader()->getParent()->hasOptSize()) {
      // A three-byte helper call can fold away in every unrolled iteration
      // when its arguments depend only on the induction variable. Let LLVM
      // estimate the simplified body without raising the expansion threshold.
      // Bound analysis to a byte counter's range even with large thresholds.
      if (!ST->hasZ180Ops() && L->getNumBlocks() == 1 &&
          llvm::any_of(*L->getHeader(), [](const Instruction &I) {
            return (I.getOpcode() == Instruction::Mul || I.isIntDivRem()) &&
                   I.getType()->isIntegerTy(16) &&
                   !isa<Constant>(I.getOperand(1));
          }))
        UP.MaxIterationsCountToAnalyze = std::max(
            UP.MaxIterationsCountToAnalyze, std::min(UP.Threshold / 3, 256u));
      return;
    }

    unsigned Count = SE.getSmallConstantTripCount(L);
    if (!Count)
      return;

    // Bound expansion by the number of accesses or constant indices.
    // The IR budget also includes address arithmetic that folds away.
    if (isShortPortLoop(L, Count, SE) ||
        (L->isInnermost() &&
         ((Count <= 4 && hasScaledBitIndex(L)) || isShortPageLoop(L, Count))))
      UP.OptSizeThreshold = std::max(UP.OptSizeThreshold, 192u);
  }

  InstructionCost getIntrinsicInstrCost(
      const IntrinsicCostAttributes &ICA,
      TargetTransformInfo::TargetCostKind Kind) const override {
    using TTI = TargetTransformInfo;
    auto Default = [&] { return BaseT::getIntrinsicInstrCost(ICA, Kind); };
    if ((ICA.getID() != Intrinsic::memcpy &&
         ICA.getID() != Intrinsic::memcpy_inline) ||
        !ST->enableMachineScheduler() || ICA.getArgs().size() != 4 ||
        (Kind != TTI::TCK_Latency && Kind != TTI::TCK_RecipThroughput))
      return Default();
    const auto &Args = ICA.getArgs();
    auto *Len = Args[2];
    if (Args[0]->getType()->getPointerAddressSpace() ||
        Args[1]->getType()->getPointerAddressSpace() ||
        !Len->getType()->isIntegerTy(ST->is24Bit() ? 24 : 16) ||
        !PatternMatch::match(Args[3], PatternMatch::m_Zero()))
      return Default();

    Z80::Timing Time(*ST);
    if (!Time.available())
      return Default();
    unsigned Unit = Time.cycles(Z80::LD8gg);
    auto Cost = [Unit](uint64_t Cycles) { return (Cycles + Unit / 2) / Unit; };
    if (auto *C = dyn_cast<ConstantInt>(Len)) {
      uint64_t Count = C->getZExtValue();
      if (Count == 1)
        return Cost(Time.scalarCopy(1, 0));
      uint64_t Repeated = Time.loadPairImmediate() + Time.repeat(Count);
      if (Count <= Z80LegalizerInfo::MaxUnrolledCopy) {
        unsigned Step = ST->is24Bit() ? Z80::LDI24 : Z80::LDI16;
        return Cost(std::min(Repeated, Count * Time.cycles(Step)));
      }
      return Cost(Repeated);
    }

    // Only the Z80 lowering emits a guarded transfer for dynamic lengths.
    if (ST->hasEZ80Ops() || Kind != TTI::TCK_Latency || !ICA.getInst())
      return Default();
    auto Range = computeConstantRangeIncludingKnownBits(
        Len, false,
        SimplifyQuery(ICA.getInst()->getDataLayout(), ICA.getInst()));
    if (Range.isFullSet() || Range.isEmptySet())
      return Default();
    unsigned Count = Range.getUnsignedMax().getZExtValue();
    unsigned Guard = Range.contains(APInt(16, 0))
                         ? Time.cycles(Z80::LD8gg) + Time.cycles(Z80::OR8aa) +
                               Time.conditional(Z80::JRCC, 0)
                         : 0;
    return Cost(Guard + Time.repeat(Count));
  }

  InstructionCost
  getMemoryOpCost(unsigned Opcode, Type *Ty, Align Alignment,
                  unsigned AddressSpace,
                  TargetTransformInfo::TargetCostKind Kind,
                  TargetTransformInfo::OperandValueInfo OpInfo = {},
                  const Instruction *I = nullptr) const override {
    using TTI = TargetTransformInfo;
    if (!ST->is16Bit() || ST->hasZ180Ops() || ST->hasEZ80Ops() ||
        AddressSpace ||
        (Opcode != Instruction::Load && Opcode != Instruction::Store) ||
        !(Ty->isIntegerTy(8) || Ty->isIntegerTy(16) ||
          (Ty->isPointerTy() && !Ty->getPointerAddressSpace())) ||
        Kind == TTI::TCK_SizeAndLatency)
      return BaseT::getMemoryOpCost(Opcode, Ty, Alignment, AddressSpace, Kind,
                                    OpInfo, I);

    // Use encoded bytes for size and four T-states per unit for speed.
    auto Cost = [Kind](unsigned Bytes, unsigned Cycles) -> InstructionCost {
      return Kind == TTI::TCK_CodeSize ? Bytes : (Cycles + 2) / 4;
    };
    bool Word = !Ty->isIntegerTy(8);
    const Value *Ptr = I ? getLoadStorePointerOperand(I) : nullptr;
    if (Ptr && isa<Constant>(Ptr))
      return Cost(3, Word ? 16 : 13);

    // Each byte of a word needs its own signed displacement. Addresses
    // outside that range are computed separately and accessed through a pair.
    if (auto *GEP = dyn_cast_or_null<GetElementPtrInst>(Ptr)) {
      const DataLayout &DL = GEP->getDataLayout();
      APInt Offset(DL.getIndexSizeInBits(GEP->getPointerAddressSpace()), 0);
      if (GEP->accumulateConstantOffset(DL, Offset) && !Offset.isZero() &&
          Offset.isSignedIntN(8) && (!Word || Offset.getSExtValue() < 127))
        return Word ? Cost(6, 38) : Cost(3, 19);
    }
    // An indirect word transfer increments the pair between byte accesses.
    return Word ? Cost(3, 20) : Cost(1, 7);
  }

  InstructionCost getArithmeticInstrCost(
      unsigned Opcode, Type *Ty, TargetTransformInfo::TargetCostKind Kind,
      TargetTransformInfo::OperandValueInfo Op1 = {},
      TargetTransformInfo::OperandValueInfo Op2 = {},
      ArrayRef<const Value *> Args = {}, const Instruction *Context = nullptr,
      const TargetLibraryInfo *TLibInfo = nullptr,
      ArrayRef<const Value *> Scalars = {}) const override {
    using TTI = TargetTransformInfo;
    if (ST->is16Bit() && !ST->hasZ180Ops() && !ST->hasEZ80Ops() &&
        Ty->isIntegerTy() && Ty->getIntegerBitWidth() > 8 &&
        Kind != TTI::TCK_SizeAndLatency) {
      unsigned Bits = Ty->getIntegerBitWidth();
      unsigned Pairs = divideCeil(Bits, 16u);
      const auto *K =
          Args.size() == 2 ? dyn_cast_or_null<ConstantInt>(Args[1]) : nullptr;
      bool Size = Kind == TTI::TCK_CodeSize;
      switch (Opcode) {
      case Instruction::Add:
      case Instruction::Sub:
        if (Pairs == 1 && K && (K->isOne() || K->isMinusOne()))
          return Size ? 1 : 2;
        if (Size && Pairs > 1)
          break;
        if (Size)
          return Opcode == Instruction::Add ? 1 : 3;
        // ADD takes 11 T-states. Subtraction clears carry before SBC.
        // Each additional pair uses a 15-T-state ADC or SBC.
        return (Opcode == Instruction::Add ? 3 : 5) + 4 * (Pairs - 1);
      case Instruction::And:
      case Instruction::Or:
      case Instruction::Xor:
        // Each lane passes through A. Constant masks may leave lanes intact.
        if (!K && !Op2.isConstant())
          return 3 * divideCeil(Bits, 8u);
        break;
      case Instruction::Mul:
      case Instruction::UDiv:
      case Instruction::SDiv:
      case Instruction::URem:
      case Instruction::SRem:
        // Even an empty helper needs a three-byte CALL and 27 T-states
        // for the round trip. Constant divisors and factors can fold.
        if (!K && !Op2.isConstant())
          return Size ? 3 : 7;
        break;
      default:
        break;
      }
    }
    return BaseT::getArithmeticInstrCost(Opcode, Ty, Kind, Op1, Op2, Args,
                                         Context, TLibInfo, Scalars);
  }
};
} // namespace

TargetTransformInfo
Z80TargetMachine::getTargetTransformInfo(const Function &F) const {
  return TargetTransformInfo(std::make_unique<Z80TTIImpl>(this, F));
}

extern "C" LLVM_EXTERNAL_VISIBILITY void LLVMInitializeZ80Target() {
  // Register the target.
  RegisterTargetMachine<Z80TargetMachine> X(getTheZ80Target());
  RegisterTargetMachine<Z80TargetMachine> Y(getTheEZ80Target());

  PassRegistry &PR = *PassRegistry::getPassRegistry();
  initializeZ80PreLegalizerCombinerPass(PR);
  initializeGlobalISel(PR);
  initializeZ80PostLegalizerCombinerPass(PR);
  initializeZ80PostSelectCombinerPass(PR);
  initializeZ80MachineEarlyOptimizationPass(PR);
  initializeZ80MachinePreRAOptimizationPass(PR);
  initializeZ80PrepareLiveRangesPass(PR);
  initializeZ80MachineLateOptimizationPass(PR);
  initializeZ80BranchSelectorPass(PR);
  initializeZ80RepeatedStoreOptPass(PR);
  initializeZ80ExIncOptPass(PR);
  initializeZ80RegisterAllocatorPass(PR);
  initializeZ80AlternateRegAllocatorPass(PR);
  initializeZ80BankRegionAllocatorPass(PR);
  initializeZ80InterruptStatePass(PR);
  initializeZ80LateCopyPropagationPass(PR);
  initializeZ80StackStreamPass(PR);
}


MachineFunctionInfo *Z80TargetMachine::createMachineFunctionInfo(
    BumpPtrAllocator &Allocator, const Function &F,
    const TargetSubtargetInfo *STI) const {
  return Z80MachineFunctionInfo::create<Z80MachineFunctionInfo>(Allocator, F,
                                                                STI);
}

static Reloc::Model getEffectiveRelocModel(std::optional<Reloc::Model> RM) {
  return RM.value_or(Reloc::Static);
}

/// Create a Z80 target.
///
Z80TargetMachine::Z80TargetMachine(const Target &T, const Triple &TT,
                                   StringRef CPU, StringRef FS,
                                   const TargetOptions &Options,
                                   std::optional<Reloc::Model> RM,
                                   std::optional<CodeModel::Model> CM,
                                   CodeGenOptLevel OL, bool JIT)
    : CodeGenTargetMachineImpl(T, TT, CPU, FS, Options,
                               getEffectiveRelocModel(RM),
                               getEffectiveCodeModel(CM, CodeModel::Small), OL),
      TLOF(std::make_unique<Z80ELFTargetObjectFile>()) {
  initAsmInfo();
  setMachineOutliner(true);

  setGlobalISel(true);
  setGlobalISelAbort(GlobalISelAbortMode::Enable);
}

void Z80TargetMachine::reset() {
  SubtargetMap.clear();
  FastCalls.clear();
}

const Z80Subtarget *
Z80TargetMachine::getSubtargetImpl(const Function &F) const {
  Attribute CPUAttr = F.getFnAttribute("target-cpu");
  Attribute TuneAttr = F.getFnAttribute("tune-cpu");
  Attribute FSAttr = F.getFnAttribute("target-features");

  StringRef CPU = CPUAttr.isValid() ? CPUAttr.getValueAsString() : TargetCPU;
  if (CPU.empty())
    CPU = TargetTriple.getArchName();
  StringRef TuneCPU = TuneAttr.isValid() ? TuneAttr.getValueAsString() : CPU;
  if (TuneCPU.empty())
    TuneCPU = CPU;
  if (Z80_MC::isTimingOnlyCPU(CPU) || Z80_MC::isTimingOnlyCPU(TuneCPU))
    reportFatalUsageError("GBZ80 supports timing analysis only");
  StringRef FS = FSAttr.isValid() ? FSAttr.getValueAsString() : TargetFS;

  SmallString<512> Key;
  Key.reserve(CPU.size() + 5 + TuneCPU.size() + FS.size());
  Key += CPU;
  Key += "tune=";
  Key += TuneCPU;
  Key += FS;

  auto &I = SubtargetMap[Key];
  if (!I) {
    I = std::make_unique<Z80Subtarget>(TargetTriple, CPU, TuneCPU, FS, *this);
  }
  return I.get();
}

//===----------------------------------------------------------------------===//
// Pass Pipeline Configuration
//===----------------------------------------------------------------------===//

namespace {
/// Z80 Code Generator Pass Configuration Options.
class Z80PassConfig : public TargetPassConfig {
public:
  Z80PassConfig(Z80TargetMachine &TM, PassManagerBase &PM)
      : TargetPassConfig(TM, PM) {}

  Z80TargetMachine &getZ80TargetMachine() const {
    return getTM<Z80TargetMachine>();
  }

  void addIRPasses() override;
  void addCodeGenPrepare() override;
  bool addIRTranslator() override;
  void addPreLegalizeMachineIR() override;
  bool addLegalizeMachineIR() override;
  void addPreRegBankSelect() override;
  bool addRegBankSelect() override;
  bool addGlobalInstructionSelect() override;
  void addMachineSSAOptimization() override;
  void addFastRegAlloc() override;
  FunctionPass *createTargetRegisterAllocator(bool Optimized) override;
  void addRegAssignAndRewriteOptimized() override;
  void addMachineLateOptimization() override;
  void addPreEmitPass() override;
  void addPreEmitPass2() override;
  void addPostRewrite() override;

  std::unique_ptr<CSEConfigBase> getCSEConfig() const override;
};
} // end anonymous namespace

TargetPassConfig *Z80TargetMachine::createPassConfig(PassManagerBase &PM) {
  return new Z80PassConfig(*this, PM);
}

void Z80PassConfig::addIRPasses() {
  if (getOptLevel() != CodeGenOptLevel::None) {
    addPass(createZ80StatePromotion(getZ80TargetMachine()));
    // Set counter widths before loop strength reduction chooses recurrences.
    addPass(createZ80NarrowCounters(getZ80TargetMachine()));
  }
  TargetPassConfig::addIRPasses();
}

void Z80PassConfig::addCodeGenPrepare() {
  TargetPassConfig::addCodeGenPrepare();
  if (getOptLevel() != CodeGenOptLevel::None) {
    addPass(createZ80PrivateMemory());
    addPass(createZ80InlineBankUpdates());
    addPass(createZ80PrepareLoops(getZ80TargetMachine()));
    addPass(createZ80PrepareAddresses(getZ80TargetMachine()));
    addPass(createZ80PrepareDispatch(getZ80TargetMachine()));
    addPass(createZ80FastCallPlanner(getZ80TargetMachine()));
  }
}

bool Z80PassConfig::addIRTranslator() {
  addPass(new IRTranslatorLegacy(getOptLevel()));
  return false;
}

void Z80PassConfig::addPreLegalizeMachineIR() {
  bool IsOptNone = getOptLevel() == CodeGenOptLevel::None;
  addPass(createZ80PreLegalizeCombiner(IsOptNone));
}

bool Z80PassConfig::addLegalizeMachineIR() {
  addPass(new LegalizerLegacy);
  return false;
}

void Z80PassConfig::addPreRegBankSelect() {
  // For now we don't add this to the pipeline for -O0. We could do in future
  // if we split the combines into separate O0/opt groupings.
  bool IsOptNone = getOptLevel() == CodeGenOptLevel::None;
  if (!IsOptNone) {
    addPass(createZ80EarlyIncrementalLoadingPass());
    addPass(createZ80PostLegalizeCombiner(IsOptNone));
  }
}

bool Z80PassConfig::addRegBankSelect() {
  addPass(new RegBankSelectLegacy);
  return false;
}

bool Z80PassConfig::addGlobalInstructionSelect() {
  addPass(new InstructionSelectLegacy);
  addPass(createZ80SelfOrAndOptPass());
  addPass(createZ80UnrollLd());
  return false;
}

void Z80PassConfig::addMachineSSAOptimization() {
  addPass(createZ80PostSelectCombiner());
  TargetPassConfig::addMachineSSAOptimization();
  addPass(createZ80MachineEarlyOptimizationPass());
  addPass(createZ80BlitFolder());
  addPass(createZ80RegisterOptPass());
  addPass(createZ80RepeatedStoreOptPass());
  addPass(&DeadMachineInstructionElimID);
}

void Z80PassConfig::addFastRegAlloc() {
  // FastRegAlloc can't handle the register pressure on the Z80
  if (usingDefaultRegAlloc())
    addOptimizedRegAlloc();
  else
    TargetPassConfig::addFastRegAlloc();
}

void Z80PassConfig::addRegAssignAndRewriteOptimized() {
  addPass(createZ80MachinePreRAOptimizationPass());
  addPass(createZ80PrepareLiveRangesPass());
  TargetPassConfig::addRegAssignAndRewriteOptimized();
  // Assign spill lifetimes to banks before stack coloring combines unrelated
  // objects, potentially of different widths, into the same memory slot.
  addPass(createZ80AlternateRegAllocator());
}

FunctionPass *Z80PassConfig::createTargetRegisterAllocator(bool Optimized) {
  return Optimized ? createZ80RegisterAllocator()
                   : TargetPassConfig::createTargetRegisterAllocator(false);
}

void Z80PassConfig::addMachineLateOptimization() {
  TargetPassConfig::addMachineLateOptimization();
  addPass(createZ80MachineLateOptimizationPass());
  addPass(createZ80DanglingRegPass());
  addPass(createZ80IncrementalLoadingPass());
}

void Z80PassConfig::addPreEmitPass() {
  TargetPassConfig::addPreEmitPass();
  addPass(createZ80DanglingRegPass());
  addPass(createZ80ExIncOptPass());
}

void Z80PassConfig::addPreEmitPass2() {
  TargetPassConfig::addPreEmitPass2();
  // IPRA needs the logical register definitions. Expanding a bank region
  // introduces paired EXX instructions that define even the untouched pairs.
  addPass(createZ80BankRegionAllocator());
  if (getZ80TargetMachine().getMCSubtargetInfo().hasFeature(
          Z80::FeatureWholeProgramInterruptABI)) {
    addPass(createZ80InterruptState());
    addPass(createZ80LateCopyPropagation());
    addPass(createZ80InlineLeaf());
    // The module pass ends the call graph traversal. Resume it for emission
    // so unreachable internal functions skipped by IPRA stay uncompiled.
    if (requiresCodeGenSCCOrder())
      addPass(new DummyCGSCCPass);
  } else {
    addPass(createZ80LateCopyPropagation());
  }
  addPass(createZ80StackStream());
  addPass(createZ80BranchSelectorPass());
}

void Z80PassConfig::addPostRewrite() {
  TargetPassConfig::addPostRewrite();
  addPass(createZ80PostRewritePass());
  addPass(createZ80StaticStackPass());
  addPass(createZ80DanglingRegPass());
}

std::unique_ptr<CSEConfigBase> Z80PassConfig::getCSEConfig() const {
  return getStandardCSEConfigForOpt(TM->getOptLevel());
}
