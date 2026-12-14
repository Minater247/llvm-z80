#ifndef LLVM_LIB_TARGET_Z80_Z80INSTRINFO_H
#define LLVM_LIB_TARGET_Z80_Z80INSTRINFO_H

#include "Z80RegisterInfo.h"
#include "MCTargetDesc/Z80BaseInfo.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/IR/InstrTypes.h"
#include <optional>

#define GET_INSTRINFO_HEADER
#include "Z80GenInstrInfo.inc"

namespace llvm {
namespace Z80 {
/// Return the encoded size or T-state cost of a bank-capable pair addition.
/// Src must be BC/DE or their alternate pairs. Dst may be any bank-capable
/// pair.
unsigned bankAddCost(MCRegister Dst, MCRegister Src, bool Bytes);

/// Return whether an alternate pair save or restore needs an exchange before
/// and after the stack operation, respectively.
std::pair<bool, bool> bankStackExchanges(const MachineInstr &MI);

/// Return whether MI occupies the interrupt delay slot after EI.
bool followsEI(const MachineInstr &MI);
} // namespace Z80

class Z80Subtarget;

namespace Z80 {
// Z80 specific condition code. These correspond to Z80_*_COND in
// Z80InstrInfo.td. They must be kept in synch.
enum CondCode {
	COND_NZ = 0,
	COND_Z = 1,
	COND_NC = 2,
	COND_C = 3,
	LAST_SIMPLE_COND = COND_C,

	COND_PO = 4,
	COND_PE = 5,
	COND_P = 6,
	COND_M = 7,
	LAST_VALID_COND = COND_M,

	COND_INVALID
};

CondCode GetBranchConditionForPredicate(CmpInst::Predicate Pred,
																				bool &IsSigned, bool &IsSwapped,
																				bool &IsConst);

/// Return the inverse branch condition, such as COND_NZ for COND_Z.
CondCode GetOppositeBranchCondition(CondCode CC);

CondCode parseConstraintCode(StringRef Constraint);

bool splitReg(unsigned ByteSize, unsigned Opc8, unsigned Opc16, unsigned Opc24,
							unsigned &RC, unsigned &LoOpc, unsigned &LoIdx, unsigned &HiOpc,
							unsigned &HiIdx, unsigned &HiOff, bool Has16BitEZ80Ops);
} // namespace Z80


class Z80InstrInfo final : public Z80GenInstrInfo {
	Z80Subtarget &Subtarget;
	const Z80RegisterInfo RI;

	void anchor();

public:
	explicit Z80InstrInfo(Z80Subtarget &STI);

	/// Return the register information for this instruction set.
	const Z80RegisterInfo &getRegisterInfo() const { return RI; }

  /// Preserve the entry ordering of copies from physical ABI inputs.
  bool isSchedulingBoundary(const MachineInstr &MI,
                            const MachineBasicBlock *MBB,
                            const MachineFunction &MF) const override;

	int getSPAdjust(const MachineInstr &MI) const override;

	MachineInstr &applySPAdjust(MachineInstr &MI) const;

	int64_t getFrameAdjustment(const MachineInstr &MI) const {
		assert(isFrameInstr(MI) && "Not a frame instruction");
		int64_t Amount = getFrameSize(MI) -
										 MI.getOperand(MI.getNumExplicitOperands() - 1).getImm();
		return isFrameSetup(MI) ? -Amount : Amount;
	}

	bool shouldSink(const MachineInstr &MI) const override;
	unsigned getInstSizeInBytes(const MachineInstr &MI) const override;

  unsigned getTailMergeSize(const MachineFunction &MF) const override;

  bool isFunctionSafeToOutlineFrom(MachineFunction &MF,
                                   bool OutlineFromLinkOnceODRs) const override;
  bool shouldOutlineFromFunctionByDefault(MachineFunction &MF) const override;
  outliner::InstrType getOutliningTypeImpl(const MachineModuleInfo &MMI,
                                           MachineBasicBlock::iterator &It,
                                           unsigned Flags) const override;
  std::optional<std::unique_ptr<outliner::OutlinedFunction>>
  getOutliningCandidateInfo(const MachineModuleInfo &MMI,
                            std::vector<outliner::Candidate> &Candidates,
                            unsigned MinRepeats) const override;
  void buildOutlinedFrame(MachineBasicBlock &MBB, MachineFunction &MF,
                          const outliner::OutlinedFunction &OF) const override;
  MachineBasicBlock::iterator
  insertOutlinedCall(Module &M, MachineBasicBlock &MBB,
                     MachineBasicBlock::iterator &It, MachineFunction &MF,
                     outliner::Candidate &C) const override;

  /// Return the encoded size of a pseudo expanded during assembly emission.
  /// Other instructions have no size supplied by this query.
  std::optional<unsigned> getEmissionPseudoSize(const MachineInstr &MI) const;

  /// Return the dead primary byte explicitly supplied to an AF' transfer.
  /// An invalid register requests a temporary preserved through the stack.
  static MCRegister getAFTransferScratch(const MachineInstr &MI);

	// Branch analysis.
	bool analyzeBranch(MachineBasicBlock &MBB, MachineBasicBlock *&TBB,
										 MachineBasicBlock *&FBB,
										 SmallVectorImpl<MachineOperand> &Cond,
										 bool AllowModify) const override;

	unsigned removeBranch(MachineBasicBlock &MBB,
												int *BytesRemoved = nullptr) const override;
	unsigned insertBranch(MachineBasicBlock &MBB, MachineBasicBlock *TBB,
												MachineBasicBlock *FBB, ArrayRef<MachineOperand> Cond,
												const DebugLoc &DL,
												int *BytesAdded = nullptr) const override;
	bool reverseBranchCondition(SmallVectorImpl<MachineOperand> &Cond) const
			override;

	void copyRegister(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
										const DebugLoc &DL, Register DstReg, Register SrcReg,
										bool KillSrc = false) const;
	void copyPhysReg(MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
							const DebugLoc &DL, Register DstReg, Register SrcReg,
							bool KillSrc = false, bool RenamableDest = false,
							bool RenamableSrc = false) const override;
	void storeRegToStackSlot(MachineBasicBlock &MBB,
								 MachineBasicBlock::iterator MI, Register SrcReg,
								 bool isKill, int FrameIndex,
								 const TargetRegisterClass *RC,
								 Register VReg,
								 MachineInstr::MIFlag Flags =
								 		MachineInstr::NoFlags) const override;
	Register isStoreToStackSlot(const MachineInstr &MI,
										int &FrameIndex) const override;
        void loadRegFromStackSlot(
            MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
            Register DstReg, int FrameIndex, const TargetRegisterClass *RC,
            Register VReg, unsigned SubReg = 0,
            MachineInstr::MIFlag Flags = MachineInstr::NoFlags) const override;
        Register isLoadFromStackSlot(const MachineInstr &MI,
                                     int &FrameIndex) const override;

        void rewriteFrameIndex(MachineInstr &MI, unsigned FIOperandNum,
												 Register BaseReg, int64_t Offset,
												 RegScavenger *RS = nullptr, int SPAdj = 0) const;

	bool isReMaterializableImpl(const MachineInstr &MI) const
			override;
        bool isIgnorableUse(const MachineInstr &MI,
                            unsigned OpIdx) const override;
        void reMaterialize(
            MachineBasicBlock &MBB, MachineBasicBlock::iterator I,
            Register DstReg, unsigned SubIdx, const MachineInstr &Orig,
            LaneBitmask UsedLanes = LaneBitmask::getAll()) const override;

        bool expandPostRAPseudo(MachineInstr &MI) const override;

        /// For a comparison instruction, return the source registers in SrcReg and
	/// SrcReg2 if having two register operands, and the value it compares against
	/// in CmpValue. Return true if the comparison instruction can be analyzed.
	bool analyzeCompare(const MachineInstr &MI, Register &SrcReg,
											Register &SrcReg2, int64_t &CmpMask,
											int64_t &CmpValue) const override;
	/// Remove a comparison when an earlier instruction supplies the flags needed
	/// by all its consumers. Return true if the comparison was removed.
	bool optimizeCompareInstr(MachineInstr &CmpInstr, Register SrcReg,
														Register SrcReg2, int64_t CmpMask, int64_t CmpValue,
														const MachineRegisterInfo *MRI) const override;

        MachineInstr *optimizeLoadInstr(MachineInstr &MI,
                                        const MachineRegisterInfo *MRI,
                                        Register &FoldAsLoadDefReg,
                                        MachineInstr *&DefMI,
                                        MachineInstr *&CopyMI) const override;

        /// Check whether the target can fold a load that feeds a subreg operand
        /// (or a subreg operand that feeds a store).
        bool isSubregFoldable() const override { return true; }

        MachineInstr *foldMemoryOperandImpl(
            MachineFunction &MF, MachineInstr &MI, ArrayRef<unsigned> Ops,
            int FrameIndex, MachineInstr *&CopyMI, LiveIntervals *LIS = nullptr,
            VirtRegMap *VRM = nullptr) const override;
        MachineInstr *
        foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
                              ArrayRef<unsigned> Ops, MachineInstr &LoadMI,
                              MachineInstr *&CopyMI,
                              LiveIntervals *LIS = nullptr,
                              VirtRegMap *VRM = nullptr) const override;

      private:
        bool isRegisterOperandSubClassEq(const MachineOperand &RegMO,
																	 const TargetRegisterClass &RC) const;
	void updateOperandRegConstraints(MachineFunction &MF,
																	 MachineInstr &NewMI) const;
	MachineInstr *foldMemoryOperandImpl(MachineFunction &MF, MachineInstr &MI,
																			unsigned OpNum,
																			ArrayRef<MachineOperand> MOs,
																			MachineBasicBlock::iterator InsertPt,
																			unsigned Size = 0) const;

	/// Return whether the registers can be exchanged directly with EX DE,HL.
	/// Accept the DE/HL pair in either order and in either word mode.
	bool canExchange(MCRegister RegA, MCRegister RegB) const;

	/// Return whether the operand and following operands reference the stack
	/// frame. Set FrameIndex to the referenced object on success.
	bool isFrameOperand(const MachineInstr &MI, unsigned int Op,
											int &FrameIndex) const;

	void expandLoadStoreWord(const TargetRegisterClass *ARC, unsigned AOpc,
													 const TargetRegisterClass *ORC, unsigned OOpc,
													 MachineInstr &MI, unsigned RegIdx) const;
};

} // namespace llvm

#endif
