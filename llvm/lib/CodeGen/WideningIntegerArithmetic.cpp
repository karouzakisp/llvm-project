//===- WideningIntegerArithmetic.cpp - Widening Integer Arithmetic Pass
//----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
/// \file
/// This file implements the new Sign Extension Elimination pass.
/// First, widening integer solutions are computed for each Value of interest
/// They hold the fillType and other relevant fields.
/// The first part of the algorithm implemented here is described in the paper
/// "Widening Integer Arithmetic, Kevin Redwine and Norman Ramsey, CC 2004"
///
///
/// A brief overview of the whole algorithm:
/// First, we compute various solutions for a given value V
/// that represent the possible widths of V for example, (i16, i32, i64)
/// and for a given width W, we have a matching fillType
///
/// A fillType indicates for an operand what it produces and accepts in its
/// upper bits
///
/// An operand has a fillType only if it is widenable, i.e,
/// if by applying the operator to a wider value,
/// we can simulate the operator applied to narrow values.
///
/// wide value: [ fillType bits ][ original bits ]
///
/// SIGN: [ b b b b b b b ][ b . . . . . . . ]
/// ZEROS: [ 0 0 0 0 0 0 0 ][ . . . . . . . . ]
/// ANYTHING: [ ? ? ? ? ? ? ? ? ][ . . . . . . . . ]
///
/// For example since the OR instruction can produce a ZERO when operands are
/// zero-filled, 8-bit OR can be implemented as a 16-bit OR.
//
/// x narrow: 1010 0101
/// y narrow: 0001 1000
/// result narrow: 1011 1101

/// zext(x) to i16: 0000 0000 1010 0101
/// zext(y) to i16: 0000 0000 0001 1000
/// -------------------
/// or result i16: 0000 0000 1011 1101

/// This clearly explains why the low bits do not change, if we have a fillType.
/// Then we can simulate the narrow operator with a wider one.

/// In terms of using a different simpler definition for the fillType,
/// we know that operators represent the truth of mathematics.
/// So, if we use the KnownBits of LLVM and see that the upper bits of the
/// operands of the OR are ZERO, then we can infer that OR will produce zero in
/// its upper bits.
///
/// Secondly, after we are done finding solutions for every value V of interest
/// we create extension plans that express how are we going to
/// rewrite a particular graph.
/// The algorithm uses a simple worklist algorithm
/// to find a suitable fillType for each value in the worklist
/// for the given lattice we are examining.
///
/// An example lattice is given below
///
///
///             g[n+1]
///            /  |   \
///      z[n+1]   |   s[n+1]
///        |     g[n]    |
///        |    / .   \  |
///        |  /   .    \ |
///       z[n]    .     s[n]
///        .      .      .
///        .      .      .
///        .      .      .
///       z[1]   g[1]   s[1]
///
/// g: represents Anything
/// s: represents Sign
/// z: represents Zeros
///
/// If we have found more than one legal fillType during the graph build.
/// We aren't sure before building the graph which one will be legal at the end.
///
/// In order to handle graphs with cycles ie, removing extensions
/// inside loops, the algorithm tries to propagate an available fillType
/// to the operands of an instruction, that checks if we have violation
/// on operands and users constraints.
///
///
/// Finally, we use the Rebuilder to rewrite the IR
/// and remove any extensions we have proved that are legal.
///
///

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/CodeGen/ISDOpcodes.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/CodeGen/TargetLowering.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/CodeGen/ValueTypes.h"
#include "llvm/CodeGen/WideningIntegerArithmeticInfo.h"
#include "llvm/CodeGenTypes/MachineValueType.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constant.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"
#include "llvm/IR/Use.h"
#include "llvm/IR/User.h"
#include "llvm/IR/Value.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/InstructionCost.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/TypeSize.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/WIA.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "widening-integer-arithmetic"

static cl::opt<bool>
    DisableWIA("disable-wia", cl::Hidden,
               cl::desc("Disable Widening Integer Arithmetic"));

namespace {

TTI::TargetCostKind TTICostKind = llvm::TargetTransformInfo::TCK_CodeSize;
using FillTuple = std::tuple<IntegerFillType, IntegerFillType, IntegerFillType>;
using WIATuplesMap = DenseMap<std::pair<Instruction *, IntegerFillType>,
                              SmallVector<FillTuple, 4>>;

/// @brief
/// Holds the pending cleanups of the Allocator
/// otherwise we can get leaks.
class SolutionArena {
  struct PendingClean {
    void *Ptr;
    // function ref is not owning, so we can't use it here
    void (*Destroy)(void *);
  };

  BumpPtrAllocator Allocator;
  SmallVector<PendingClean, 16> PendingCleanups;

public:
  template <typename T, typename... Args> T *allocateSolution(Args &&...args) {
    void *Mem = Allocator.Allocate(sizeof(T), llvm::Align(alignof(T)));
    T *Sol = new (Mem) T(std::forward<Args>(args)...);
    // Save constructed items here otherwise we can get leaks
    PendingCleanups.push_back(PendingClean{
        Sol, [](void *Ptr) { std::destroy_at(static_cast<T *>(Ptr)); }});
    return Sol;
  }
  void Reset() {
    for (const PendingClean &Cleanup : llvm::reverse(PendingCleanups))
      Cleanup.Destroy(Cleanup.Ptr);

    PendingCleanups.clear();
    Allocator.Reset();
  }

  ~SolutionArena() { Reset(); }
};

template <typename T, typename... Args>
static T *allocateSolution(SolutionArena &Arena, Args &&...args) {
  return Arena.allocateSolution<T>(std::forward<Args>(args)...);
}

/// @brief This WIA class implements the type rules from the paper
/// Widening Integer Arithmetic, CC 2004, Kevin Redwine and Norman Ramsey
/// At the end we have for every instruction some solutions containing some
/// metadata The most useful ones are those two : (UpdatedWidth, fillType)
/// UpdatedWidth : the new width of the Instruction I.
/// FillType: Denotes how are the upper bits filled with that UpdatedWidth.
class WideningIntegerArithmetic {
  const TargetLowering *TLI = nullptr;
  const TargetTransformInfo *TTI = nullptr;
  const DataLayout *DL = nullptr;
  LLVMContext *Ctx = nullptr;
  LoopInfo *LI = nullptr;
  DominatorTree *DT = nullptr;
  AssumptionCache *AC = nullptr;

public:
  bool run(Function &F, const TargetLowering *TLI,
           const TargetTransformInfo *TTI, const DataLayout *DL, LoopInfo *LI,
           DominatorTree *DT, AssumptionCache *AC,
           ArrayRef<Instruction *> RewriteCandidates);

public:
  using FillTypeSet = ArrayRef<FillTuple>;
  static FillTypeSet getFillRules(unsigned Opcode);

private:
  // Prefer SExt if the current target prefers it,
  // Otherwise prefer ZExt.
  IntegerFillType ExtensionChoice;

  // This contains a mapping from Values to Numbers.
  // An instruction with 0 Number returns
  // !hasAppropriateType || hasNonIntegerOps --> true.
  DenseMap<const Value *, unsigned> ValueNum;

  // Which instructions we might change, meaning we can
  // change their type or remove them entierely.
  SmallPtrSet<Instruction *, 32> TouchedInsts;
  // Checks whether an Instruction in the Function F is visited and solved`
  BitVector SolvedInstructions;
  // Checks if a value is inside the worklist.
  BitVector InsideWorklist;

  // For every Value *V, holds all the available solutions
  // that we calculate with the WIA class.
  DenseMap<Value *, SmallVector<WideningIntegerSolutionInfo *, 8>>
      AvailableSolutions;

  // Get all the filltypes for the given Instruction.
  FillTypeSet getFillTypes(Instruction *Instr);

  // For a given Instruction cache the fillTypes so we can avoid
  // repeated queries.
  DenseMap<uint32_t, IntegerFillType> FillTypeCache;
  // Used to compute the key for the FillTypeCache.
  uint32_t makeFillKey(IntegerFillType LeftF, IntegerFillType RightF,
                       unsigned int Opc, uint8_t Flags);
  // Get the ISD opcode for this Instruction to access the fillTypes of it.
  unsigned getFillRuleKey(Instruction *I);

  // Try to find the FillType of Binop by traversing all the calculated
  // fillTypes of Binop named AvailableFillTypes. The Left and Right fillTypes
  // are what the ops of the binop have as fillTypes. Flags represent the
  // wrapFlags(nsw, nuw), that can help us choose a fillType if they are
  // present.
  IntegerFillType getOrNullFillType(Instruction *Binop,
                                    FillTypeSet AvailableFillTypes,
                                    IntegerFillType Left, IntegerFillType Right,
                                    uint8_t Flags);

  // Use a BumpPtr Allocator for efficiency when allocating WIA solutions.
  SolutionArena SolutionAllocator;

  // Use a forward analysis using the WIA paper to get all the FillTypes of
  // all the relevant instructions for the function F.
  bool visitWidening(Function &F);

  // Number operands of Instruction I, so we can use BitVectors to query
  // all the relevant instructions, this can help with compile time.
  void numberOperands(Instruction *I, unsigned int &ValuesSize);

  // Identify Values or Instructions that are not of interest for this
  // pass. Their type should stay the same.
  bool shouldIgnoreValue(Value *V);

  // implement the forward analysis to calculate all the FillType information
  // for all the relevant instructions.
  void processWorklist(SmallVectorImpl<Value *> &Worklist);

  // visit an Instruction from the worklist and try to calculate
  // all the relevant WIA solutions for that Instruction.
  bool solveInst(Value *PopVal, SmallVectorImpl<Value *> &Worklist);

  // Try to push Value V into the Worklist.
  void pushToWorklist(Value *V, SmallVectorImpl<Value *> &Worklist);

  // What extension the target prefers? RISC-V prefers sext over zext.
  // Most of the other targets prefer zext over sext.
  void setFillType(Type *IType);

  // Check if we have at least one solution for the Value V.
  bool isPartiallySolved(Value *V);

  // Checks if we are done solving Value V.
  bool isSolved(Value *V);

  // Checks if we have a solution for V for a given width.
  bool isSolvedForWidth(Value *V, unsigned int Width);

  // get the width of a value or the icmp compare width.
  unsigned short getWidthOrICmpWidth(const WideningIntegerSolutionInfo *Sol);

  // Checks if V is inside the worklist.
  bool isInWorklist(Value *V);

  // Try to add the GeneratedSol of V into the list of all the Solutions for V.
  // For this to happen the GeneratedSol must not be redundant given
  // the IsRedundant method defined in the WIA header file.
  bool addNonRedundant(Value *V, WideningIntegerSolutionInfo *GeneratedSol);

  // Solve that particular Instruction getting all available Widths
  // and all available filltypes.
  bool visitInstruction(Instruction *I, SmallVectorImpl<Value *> &Worklist);
  // Combine sols used for binops and icmps to take their operands
  // into account when solving that binop or icmp.
  bool combineSols(Instruction *Binop, SmallVectorImpl<Value *> &Worklist);

  // Try to create drop ext sols for Instr at various widths.
  bool visitDropExt(Instruction *Instr, SmallVectorImpl<Value *> &Worklist);

  // Try to create drop trunc sols for Instr at various widths.
  bool visitDropTrunc(Instruction *Instr, SmallVectorImpl<Value *> &Worklist);

  // Create constant solutions at various legal widths.
  bool visitConstant(ConstantInt *CI);

  // Create select solutions at various legal widths.
  bool visitSelect(Instruction *Instr);

  // Create undef sols at all widths.
  bool visitUndef(Value *V);

  // Create PHi solution only at the default width.
  // For other widths we prove legality at the other classes.
  bool visitPhi(Instruction *Instr);

  // check if N0 has a drop trunc solution then a drop ext from a zext
  // we can drop both the trunc and the zext of the load only
  // if it has range metadata.
  bool canDropTruncZext(Instruction *Instr, Value *N0, unsigned short NewWidth);

  // Clear all relevant tables.
  void clearTables();

  // Push all users of V into the worklist and mark them as unsolved.
  void pushUsersToWorklist(Value *V, SmallVectorImpl<Value *> &Worklist);

  // Check if the operands of PopVal are solved, this is used
  // for the forward analysis when solving to get all legal widths
  // and all the legal FillTypes for all the instructions.
  bool checkOperands(Value *PopVal, SmallVectorImpl<Value *> &Worklist);

  // Get a solution with a match at the requested width.
  // If no width is found, it creates a default sol.
  // Legality is checked at a later stage.
  // The function can return a nullptr if we didn't find a
  // solution at the requested width.
  WideningIntegerSolutionInfo *getMatchingWidthSol(
      Value *V,
      const DenseMap<Value *, SmallVector<WideningIntegerSolutionInfo *, 8>>
          &AvailableSolutions,
      unsigned short Width);

  // Check if V has no integer ops, so that this value can be rejected
  // by joining a relevant region of interest.
  bool hasNonIntegerOps(Value *V);

  // If we find an Inst that is already extended we delete our saved
  // extensions for that Inst.
  void deleteSolsForKind(Instruction *I, WIAKind Kind);

  // Check if this Instr is a Extension or a Trunc.
  bool isExtOrTrunc(Value *Instr);

  // Check if this solution is of Trunc ty.
  bool isTruncKind(WideningIntegerSolutionInfo *Solution);

  // Check if Ty is of Ptr type.
  bool isPtrType(Type *Ty);

  // Get the scalar bits of that type.
  unsigned short getTypeScalarBits(Type *Ty);

  // Identify values that are sinks. These values consume a value of interest
  // But usually they don't produce a value of interest. So the users
  // of that value should not be pulled past the inspected region.
  bool isSink(Value *V);

  // Identify values that are sources. Thse values can produce
  // a value of interest. But their operands are not of interest.
  bool isSource(Value *V);

  // Look for Narrow ICmps that have constant as op1
  // and Add/Sub as Op0, those can generate redundant cast instruction.
  // On signed ICmps we try to promote those by proving no wrap on the add/sub.
  bool LookICmpRegion(Value *V);

  // Check if this region is appropriate to run the WIA analysis.
  bool isAppropriateValue(Value *V);

  enum class RegionResult { Rejected, Accepted };

  // Collect a region around the extension to possibly promote it later on.
  RegionResult
  CollectRelevantRegion(Instruction *Ext,
                        SmallPtrSetImpl<Instruction *> *Region,
                        const SmallPtrSetImpl<Instruction *> &Relevant,
                        const SmallPtrSetImpl<Instruction *> &FailedValues);

  // Put into the worklist all of the relevant regions that are of
  // interest to be solved by the WIA function.
  void buildWorklist(Function &F, SmallVectorImpl<Value *> &Worklist);

  std::vector<unsigned short> IntegerSizes = {8, 16, 32, 64};

  // ZEROS to zext opcode and SIGN to sext opcode.
  unsigned getExtensionChoice(enum IntegerFillType ExtChoice);

  // used to speed up the worklist loop.
  unsigned ValueToNum(const Value *V) const { return ValueNum.lookup(V); }

  // Return a default fillType for V, most of the time ANYTHING or Top.
  // This can later be refined to SIGN or ZERO.
  IntegerFillType getDefaultFillType(Value *V);

  // Cache KnownBits to avoid repeated queries.
  llvm::DenseMap<Value *, KnownBits> KnownBitsCache;

  // Cache known bits to avoid repeated queries on the same Value.
  void getKnownBitsCached(Value *V, KnownBits &KB);

  // Try to get the payload bits for the Value V, the bits that are
  // considered to be the data bits, not the extended or upper bits.
  short int getKnownFillTypeWidth(Value *V, KnownBits &Known);
  unsigned short getKnownFillTypeWidthCached(Value *V);

  // use KnownBits to determine a FillType
  IntegerFillType determineFill(KnownBits &K, unsigned short PayloadW);

  // Checks if V has a appropriate type for this pass
  // Or this value is not of any interest at all.
  bool hasAppropriateType(Value *V);

  // Prefer Sign or Zeros over Anything.
  bool satisfiesFill(IntegerFillType Actual, IntegerFillType Needed);

  // Create a solution for V with width as the current bitwidth of V.
  bool createDefaultSol(Value *V);

  // Return the WIA kind for a specific opcode.
  WIAKind getKindForOpcode(unsigned Opcode);

  // Check if we have a solution for V at a specific Width and Fill
  bool hasPromotionSolution(Value *V, unsigned Width, IntegerFillType Fill);

  // For a given Instruction I with a specific result with a FillType
  // named ResultFill, produce a fill requirement for each operand
  // if we have more than one choice defer the choice for later,
  // at the PromoteConstraintSolver.
  bool chooseFillTuple(Instruction *I, IntegerFillType ResultFill,
                       SmallVectorImpl<IntegerFillType> &,
                       SmallVectorImpl<FillTuple> *GeneratedTuples = nullptr);

  // For Instruction I with result having fill ResultFill,
  // collect all the legal fillType combinations for all the operands.
  void collectLegalFillTuples(Instruction *I, IntegerFillType ResultFill,
                              SmallVectorImpl<FillTuple> &AllOpFillTuples);

  // Check if V is no negative, this can be helpful in many places.
  bool isKnownNonNeg(Value *V);

  // Get the extension cost from SrcTy to DstTy.
  InstructionCost getExtTTICost(Type *SrcTy, Type *DstTy, IntegerFillType Fill);

  static constexpr unsigned ICMP_CONSTANT = 2000;
};

} // end anonymous namespace

// Try to get a Loop Carried Phi.
static Loop *getLoopCarriedPhiLoop(PHINode *Phi, LoopInfo *LI) {
  if (!LI)
    return nullptr;

  Loop *L = LI->getLoopFor(Phi->getParent());
  if (!L || L->getHeader() != Phi->getParent())
    return nullptr;

  for (unsigned I = 0, Inc = Phi->getNumIncomingValues(); I != Inc; ++I)
    if (L->contains(Phi->getIncomingBlock(I)))
      return L;

  return nullptr;
}

static bool isSupportedScalarIntType(Type *Ty) {
  if (!Ty->isIntegerTy())
    return false;
  unsigned Width = Ty->getIntegerBitWidth();
  return Width <= 64 && llvm::isPowerOf2_32(Width);
}

// From those places we can possibly remove a cast.
static bool isWIARoot(const Instruction &I) {
  // The initial implementation starts from sign and zero extensions.
  if (!isa<SExtInst, ZExtInst>(I))
    return false;

  if (isa<SExtInst, ZExtInst, TruncInst>(I) &&
      (!isSupportedScalarIntType(I.getType()) ||
       !isSupportedScalarIntType(I.getOperand(0)->getType())))
    return false;

  // Those casts don't produce a plan so there not candidates.
  if (isa<SExtInst, ZExtInst>(I) && I.hasOneUse() &&
      isa<ReturnInst>(*I.user_begin()) &&
      isa<Argument, ICmpInst>(I.getOperand(0)))
    return false;

  if (isa<SExtInst, ZExtInst, TruncInst>(I))
    return true;

  return false;
}

// Assign operand fillTypes for Instruction I.
static void assignOpFills(const Instruction *I, IntegerFillType Left,
                          IntegerFillType Right,
                          SmallVectorImpl<IntegerFillType> &OpFills) {
  // Select's operands start at index 1
  unsigned FirstOp = isa<SelectInst>(I) ? 1 : 0;
  assert(I->getNumOperands() >= FirstOp + 2 && "Expected two data operands");

  OpFills.assign(I->getNumOperands(), ANYTHING);
  OpFills[FirstOp] = Left;
  OpFills[FirstOp + 1] = Right;
}

bool WideningIntegerArithmetic::addNonRedundant(
    Value *V, WideningIntegerSolutionInfo *GeneratedSol) {
  bool WasRedundant = false;
  SmallVector<WideningIntegerSolutionInfo *, 8> &Solutions =
      AvailableSolutions[V];
  if (Solutions.size() >= 8)
    return false;

  for (const auto *It = Solutions.begin(); It != Solutions.end();) {
    int IsRedundant = (*It)->IsRedudant((*GeneratedSol));
    if (IsRedundant == -1) { // GeneratedSol is redudant
      WasRedundant = true;
      ++It;
    } else if (IsRedundant == 1) { // Sol is redudant
      It = Solutions.erase(It);
    } else { // ret == 0 no redudant found
      ++It;
    }
  }
  if (!WasRedundant) {
    AvailableSolutions[V].push_back(GeneratedSol);
    return true;
  }
  return false;
}

bool WideningIntegerArithmetic::isPtrType(Type *Ty) {
  return Ty->isPointerTy();
}

bool WideningIntegerArithmetic::isPartiallySolved(Value *V) {
  return !AvailableSolutions[V].empty();
}

bool WideningIntegerArithmetic::visitConstant(ConstantInt *CI) {
  auto &Sols = AvailableSolutions[CI];
  if (!Sols.empty())
    return false;

  static constexpr unsigned PossibleWidths[] = {1, 8, 16, 32, 64};
  unsigned FillTypeWidth;
  IntegerFillType FillCI;
  if (CI->isNegative()) {
    FillCI = SIGN;
    FillTypeWidth = CI->getValue().getSignificantBits();
  } else {
    FillCI = ZEROS;
    FillTypeWidth = CI->getValue().getActiveBits();
  }
  InstructionCost ZeroCost(0);
  for (auto Width : PossibleWidths) {
    if ((FillCI == SIGN && CI->getValue().isSignedIntN(Width)) ||
        (FillCI == ZEROS && CI->getValue().isIntN(Width))) {
      auto *Sol = allocateSolution<WIA_CONSTANT>(
          SolutionAllocator, CONSTANT_INT_OPC, CONSTANT_INT_OPC, FillCI,
          FillTypeWidth, Width, Width, ZeroCost, CI);
      Sols.push_back(Sol);
    }
  }
  return false;
}

bool WideningIntegerArithmetic::visitUndef(Value *V) {
  if (isPartiallySolved(V)) {
    return false;
  }
  for (auto W : IntegerSizes) {
    auto *Sol = allocateSolution<WideningIntegerSolutionInfo>(
        SolutionAllocator, CONSTANT_INT_OPC, CONSTANT_INT_OPC, ANYTHING, W, W,
        W, 0, llvm::WIAK_UNKNOWN, V);
    AvailableSolutions[V].push_back(Sol);
  }
  return false;
}

bool WideningIntegerArithmetic::hasAppropriateType(Value *V) {
  auto *Ty = V->getType();
  if (auto *I = dyn_cast<Instruction>(V)) {
    switch (I->getOpcode()) {
    case Instruction::PtrToInt:
    case Instruction::InsertValue:
    case Instruction::Select:
      return isSupportedScalarIntType(Ty);

    case Instruction::FCmp:
      return false;

    case Instruction::ICmp: {
      auto *CmpI = cast<ICmpInst>(I);
      return isSupportedScalarIntType(CmpI->getOperand(0)->getType());
    }

    case Instruction::Ret: {
      auto *RI = cast<ReturnInst>(I);
      if (Value *RetVal = RI->getReturnValue())
        return isSupportedScalarIntType(RetVal->getType());
      return false;
    }

    case Instruction::FPToSI:
    case Instruction::FPToUI:
      return isSupportedScalarIntType(Ty);

    case Instruction::SIToFP:
    case Instruction::UIToFP:
    case Instruction::IntToPtr:
    case Instruction::FPExt:
    case Instruction::FPTrunc:
    case Instruction::AddrSpaceCast:
      return false;

    case Instruction::BitCast: {
      auto *CI = cast<BitCastInst>(I);
      auto *Op0 = CI->getOperand(0);
      if (isa<ExtractValueInst>(Op0) || isa<ConstantInt>(Op0)) {
        return false;
      }
      return isSupportedScalarIntType(CI->getDestTy()) &&
             isSupportedScalarIntType(CI->getSrcTy());
    }

    case Instruction::Trunc:
    case Instruction::ZExt:
    case Instruction::SExt: {
      auto *CI = cast<CastInst>(I);
      auto *SrcTy = CI->getSrcTy();
      auto *DstTy = CI->getDestTy();
      auto *Op0 = CI->getOperand(0);
      if (isa<InsertElementInst>(Op0) || isa<ExtractValueInst>(Op0) ||
          isa<ConstantInt>(Op0) || isa<CallInst>(Op0) || isa<InvokeInst>(Op0)) {
        return false;
      }
      if (SrcTy->isVectorTy() || DstTy->isVectorTy()) {
        return false;
      }
      if (llvm::isPowerOf2_32(SrcTy->getIntegerBitWidth()) &&
          llvm::isPowerOf2_32(DstTy->getIntegerBitWidth())) {
        return isSupportedScalarIntType(SrcTy) &&
               isSupportedScalarIntType(DstTy) && hasAppropriateType(Op0);
      }
      return false;
    }

    case Instruction::Load:
      return isSupportedScalarIntType(Ty);

    case Instruction::Store: {
      auto *SI = cast<StoreInst>(I);
      return isSupportedScalarIntType(SI->getValueOperand()->getType());
    }

    case Instruction::Switch:
    case Instruction::UncondBr:
    case Instruction::CondBr:
      return true;

    default:
      break;
    }
  }

  if (Ty->isIntegerTy())
    return isSupportedScalarIntType(Ty);

  return false;
}

IntegerFillType WideningIntegerArithmetic::getDefaultFillType(Value *V) {
  if (auto *I = dyn_cast<Instruction>(V)) {
    unsigned Opcode = I->getOpcode();
    switch (Opcode) {
    case Instruction::SExt:
      return llvm::SIGN;
    case Instruction::ZExt:
      return llvm::ZEROS;
    }
  }
  return llvm::ANYTHING;
}

bool WideningIntegerArithmetic::hasNonIntegerOps(Value *V) {
  if (auto *I = dyn_cast<Instruction>(V)) {
    switch (I->getOpcode()) {
    case Instruction::Load:
    case Instruction::Select:
      return !V->getType()->isIntegerTy();

    case Instruction::Store:
      return !cast<StoreInst>(V)->getValueOperand()->getType()->isIntegerTy();

    case Instruction::ICmp:
    case Instruction::PtrToInt:
    case Instruction::FPToSI:
    case Instruction::FPToUI:
      return false;

    case Instruction::Call:
    case Instruction::Invoke:
      return !I->getType()->isIntegerTy();

    case Instruction::Switch: {
      auto *SI = cast<SwitchInst>(I);
      return !SI->getCondition()->getType()->isIntegerTy();
    }

    default:
      if (isExtOrTrunc(V)) {
        return false;
      }

      // Fallback: check operand types
      for (Value *Op : I->operand_values()) {
        if (!Op->getType()->isIntegerTy() ||
            Op->getType()->isFPOrFPVectorTy()) {
          return true;
        }
      }
      break;
    }
  }

  return false;
}

bool WideningIntegerArithmetic::shouldIgnoreValue(Value *V) {
  if (V->getType()->isFloatingPointTy()) {
    return true;
  }
  if (!hasAppropriateType(V)) {
    return true;
  }
  if (auto *I = dyn_cast<Instruction>(V)) {
    auto Opc = I->getOpcode();
    switch (Opc) {
    case Instruction::GetElementPtr:
      return true;
    case Instruction::UncondBr:
    case Instruction::CondBr:
      return false;
    default:
      return hasNonIntegerOps(I);
    }
  }
  return false;
}

unsigned short WideningIntegerArithmetic::getTypeScalarBits(Type *Ty) {
  if (isPtrType(Ty)) {
    return DL->getPointerTypeSizeInBits(Ty);
  }
  if (Ty->isIntegerTy()) {
    return Ty->getScalarSizeInBits();
  }
  // for cmpxchg and others that have {i64, i1} type we just return the ptr size
  // in bits. since we do not touch those instructions.
  // TODO: check if can ignore them in the future.
  return DL->getPointerSizeInBits();
}

/// Return the solution kind for an IR opcode.
WIAKind WideningIntegerArithmetic::getKindForOpcode(unsigned Opcode) {
  switch (Opcode) {
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::Mul:
  case Instruction::UDiv:
  case Instruction::SDiv:
  case Instruction::URem:
  case Instruction::SRem:
  case Instruction::LShr:
  case Instruction::AShr:
  case Instruction::Shl:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
    return WIAK_BINOP;
  case Instruction::ZExt:
  case Instruction::SExt:
    return WIAK_DROP_EXT;
  case Instruction::Trunc:
    return WIAK_NOOP;
  case Instruction::Load:
    return WIAK_LOAD;
  case Instruction::PHI:
    return WIAK_PHI;
  case Instruction::ICmp:
    return WIAK_ICMP;
  default:
    return WIAK_UNKNOWN;
  }
}

bool WideningIntegerArithmetic::isExtOrTrunc(Value *V) {
  if (auto *I = dyn_cast<Instruction>(V)) {
    unsigned Opc = I->getOpcode();
    return Opc == Instruction::ZExt || Opc == Instruction::SExt ||
           Opc == Instruction::Trunc;
  }
  return false;
}

bool WideningIntegerArithmetic::isTruncKind(
    WideningIntegerSolutionInfo *Solution) {
  if ((Solution->getKind() == llvm::WIAK_DROP_LOCOPY ||
       Solution->getKind() == llvm::WIAK_DROP_LOIGNORE))
    return true;

  return false;
}
WideningIntegerSolutionInfo *WideningIntegerArithmetic::getMatchingWidthSol(
    Value *V,
    const DenseMap<Value *, SmallVector<WideningIntegerSolutionInfo *, 8>>
        &AvailableSolutions,
    unsigned short Width) {
  auto SolsIt = AvailableSolutions.find(V);
  if (SolsIt == AvailableSolutions.end()) {
    createDefaultSol(V);
  }
  SolsIt = AvailableSolutions.find(V);

  assert(SolsIt != AvailableSolutions.end() && "Didnt find Value on map..");
  const auto &Sols = SolsIt->getSecond();
  auto *SolIt = std::find_if(Sols.begin(), Sols.end(),
                             [&](const WideningIntegerSolutionInfo *Sol) {
                               return Sol->getUpdatedWidth() == Width;
                             });
  if (SolIt == Sols.end())
    return nullptr;

  return *SolIt;
}

static bool isExtOpcode(Instruction *Instr) {
  switch (Instr->getOpcode()) {
  case Instruction::ZExt:
  case Instruction::SExt:
    return true;
  }
  return false;
}

bool WideningIntegerArithmetic::satisfiesFill(IntegerFillType Actual,
                                              IntegerFillType Needed) {

  if (Actual == UNDEFINED || Needed == UNDEFINED)
    return false;

  if (Actual == PENDING || Needed == PENDING)
    return false;

  // a rule requiring garbage accepts any valid actual fill.
  if (Needed == ANYTHING)
    return true;

  return Actual == Needed;
}

// prefer SIGN or ZEROS over Garbage
static IntegerFillType chooseBestFill(IntegerFillType Curr,
                                      IntegerFillType Candidate) {
  if (Curr == UNDEFINED)
    return Candidate;

  if (Candidate == UNDEFINED)
    return Curr;

  if (Curr == PENDING && Candidate == PENDING)
    return PENDING;

  if (Curr == PENDING)
    return Candidate == ANYTHING ? PENDING : Candidate;

  if (Candidate == PENDING)
    return Curr == ANYTHING ? PENDING : Curr;

  if (Curr == Candidate)
    return Curr;

  if (Curr == ANYTHING)
    return Candidate;

  if (Candidate == ANYTHING)
    return Curr;

  return UNDEFINED;
}

bool WideningIntegerArithmetic::isKnownNonNeg(Value *V) {

  if (isa<ZExtInst>(V))
    return true;

  if (auto *C = dyn_cast<ConstantInt>(V))
    return !C->isNegative();

  if (auto *BO = dyn_cast<BinaryOperator>(V)) {
    if (auto *C = dyn_cast<ConstantInt>(BO->getOperand(1))) {
      if (BO->getOpcode() == Instruction::And && !C->isNegative())
        return true;

    }
  }

  BinaryOperator *Binop = nullptr;
  Value *Start = nullptr, *Step = nullptr;
  if (auto *Phi = dyn_cast<PHINode>(V)) {
    if (!matchSimpleRecurrence(Phi, Binop, Start, Step))
      return false;
  } else if (auto *BO = dyn_cast<BinaryOperator>(V);
             BO && BO->getOpcode() == Instruction::Add &&
             BO->hasNoSignedWrap()) {
    PHINode *Phi = nullptr;
    if (!matchSimpleRecurrence(BO, Phi, Start, Step))
      return false;
    Binop = BO;
  } else {
    return false;
  }

  if (Binop->getOpcode() != Instruction::Add || !Binop->hasNoSignedWrap())
    return false;

  auto *StartC = dyn_cast<ConstantInt>(Start);
  auto *StepC = dyn_cast<ConstantInt>(Step);
  // if we have found a recurrence and it started from non negative
  // number with a non negative step and it doesn't wrap
  // we can prove no negative.
  return StartC && StepC && !StartC->isNegative() && !StepC->isNegative();
}

void WideningIntegerArithmetic::getKnownBitsCached(Value *V, KnownBits &KB) {
  auto It = KnownBitsCache.find(V);
  if (It != KnownBitsCache.end()) {
    KB = It->second;
    return;
  }
  KnownBits Known = computeKnownBits(V, *DL);
  KnownBitsCache[V] = Known;
  KB = Known;
  return;
}

unsigned short
WideningIntegerArithmetic::getKnownFillTypeWidthCached(Value *V) {
  KnownBits KB;
  getKnownBitsCached(V, KB);
  unsigned short Width = getKnownFillTypeWidth(V, KB);
  return Width;
}

short int WideningIntegerArithmetic::getKnownFillTypeWidth(Value *V,
                                                           KnownBits &Known) {

  if (Known.isUnknown()) {
    auto *Ty = V->getType();
    if (isPtrType(Ty)) {
      return DL->getPointerTypeSizeInBits(Ty);
    }
    return V->getType()->getScalarSizeInBits();
  }
  if (Known.isNonNegative()) {
    return Known.countMaxActiveBits();
  }
  return Known.countMaxSignificantBits();
}

IntegerFillType
WideningIntegerArithmetic::determineFill(KnownBits &Kb,
                                         unsigned short PayloadW) {
  unsigned int N = Kb.getBitWidth();
  // NOTE: no upper bits here payload n is the same as the bitwidth.
  if (N == PayloadW) {
    return ANYTHING;
  }

  // if the max active bits are less than n,
  // we can use ZEXT here
  if (Kb.countMaxActiveBits() <= PayloadW)
    return ZEROS;

  // Similarly for signed bits.
  if (Kb.countMaxSignificantBits() <= PayloadW)
    return SIGN;

  return ANYTHING;
}

bool WideningIntegerArithmetic::createDefaultSol(Value *VI) {

  if (VI == nullptr) {
    return false;
  }
  if (auto *RI = dyn_cast<ReturnInst>(VI)) {
    if (!RI->getReturnValue())
      return false;
  }

  enum WIAKind Kind = WIAK_UNKNOWN;
  AvailableSolutions.try_emplace(VI);
  if (auto *CI = dyn_cast<ConstantInt>(VI)) {
    bool CChanged = visitConstant(CI);
    return CChanged;
  }
  if (isa<UndefValue>(VI)) {
    return visitUndef(VI);
  }
  auto FillType = getDefaultFillType(VI);
  bool Changed = false;
  unsigned Opcode = 0, NewOpcode = 0;
  unsigned OldWidth = 0, UpdatedWidth = 0;
  unsigned Cost = 0;
  Value *N0;
  if (auto *Instr = dyn_cast<Instruction>(VI)) {
    Opcode = Instr->getOpcode();
    N0 = Instr->getOperand(0);
    Kind = getKindForOpcode(Opcode);

    if (isExtOpcode(Instr)) {
      Kind = WIAK_DROP_EXT;
      OldWidth = Instr->getType()->getScalarSizeInBits();
      UpdatedWidth = N0->getType()->getScalarSizeInBits();
    } else if (Opcode == Instruction::Trunc) {
      UpdatedWidth = N0->getType()->getScalarSizeInBits();
      OldWidth = Instr->getType()->getScalarSizeInBits();
      Kind = WIAK_NOOP;
    }
  }
  unsigned short FillTypeWidth = VI->getType()->getScalarSizeInBits();
  unsigned short InstrWidth;
  if (NewOpcode == 0) {
    NewOpcode = Opcode;
  }
  InstrWidth = getTypeScalarBits(VI->getType());
  OldWidth = InstrWidth;
  UpdatedWidth = UpdatedWidth == 0 ? InstrWidth : UpdatedWidth;
  if (auto *Icmp = dyn_cast<ICmpInst>(VI)) {
    int Op0Width;
    Value *N0 = Icmp->getOperand(0);
    auto *N0Ty = N0->getType();
    if (isPtrType(N0Ty)) {
      Op0Width = DL->getPointerTypeSizeInBits(N0Ty);
      FillTypeWidth = InstrWidth;
    } else {
      Op0Width = N0Ty->getIntegerBitWidth();
      FillTypeWidth = Op0Width;
    }
    unsigned short IcmpWidth = Op0Width;
    auto *IcmpSol = allocateSolution<WIA_ICMP>(
        SolutionAllocator, Opcode, NewOpcode, ExtensionChoice, FillTypeWidth,
        OldWidth, UpdatedWidth, 0, VI);
    IcmpSol->setUpdatedIcmpWidth(IcmpWidth);
    AvailableSolutions[VI].push_back(IcmpSol);
    Changed = true;
  } else if (Kind != WIAK_NOOP) {
    if (Kind == WIAK_DROP_EXT) {
      if (isa<LoadInst>(N0)) {
        FillType = llvm::ANYTHING;
      }
      if (!llvm::isPowerOf2_32(UpdatedWidth)) {
        Kind = WIAK_NOOP;
        auto OldWidthTemp = OldWidth;
        OldWidth = UpdatedWidth;
        UpdatedWidth = OldWidthTemp;
      }
    }
    if (Kind == WIAK_LOAD) {
      FillType = llvm::ANYTHING;
      if (isPtrType(VI->getType())) {
        FillTypeWidth = InstrWidth;
      } else {
        FillTypeWidth = VI->getType()->getIntegerBitWidth();
      }
    }
    if (Kind == WIAK_DROP_EXT)
      FillTypeWidth = N0->getType()->getScalarSizeInBits();

    auto *DefaultSol = allocateSolution<WideningIntegerSolutionInfo>(
        SolutionAllocator, Opcode, NewOpcode, FillType, FillTypeWidth, OldWidth,
        UpdatedWidth, Cost, Kind, VI);
    if (Kind == WIAK_DROP_EXT) {
      unsigned short MatchingWidth = UpdatedWidth;
      if (isa<LoadInst>(N0)) {
        MatchingWidth = N0->getType()->getScalarSizeInBits();
      }
      auto *MatchingSol =
          getMatchingWidthSol(N0, AvailableSolutions, MatchingWidth);
      if (MatchingSol != nullptr) {
        DefaultSol->addOperand(
            getMatchingWidthSol(N0, AvailableSolutions, MatchingWidth));
        AvailableSolutions[VI].push_back(DefaultSol);
      }
    } else {
      AvailableSolutions[VI].push_back(DefaultSol);
    }
  } else {
    WideningIntegerSolutionInfo *NoopSol = allocateSolution<WIA_NOOP>(
        SolutionAllocator, Opcode, Opcode, FillType, FillTypeWidth,
        UpdatedWidth, OldWidth, 0, VI);
    auto *MatchingSol = getMatchingWidthSol(N0, AvailableSolutions, OldWidth);
    if (MatchingSol != nullptr) {
      NoopSol->addOperand(
          getMatchingWidthSol(N0, AvailableSolutions, OldWidth));
      AvailableSolutions[VI].push_back(NoopSol);
      Changed = true;
    } else {
      Changed = false;
    }
  }
  return Changed;
}

WideningIntegerArithmetic::FillTypeSet
WideningIntegerArithmetic::getFillTypes(Instruction *Instr) {
  return getFillRules(getFillRuleKey(Instr));
}

uint32_t WideningIntegerArithmetic::makeFillKey(IntegerFillType LeftF,
                                                IntegerFillType RightF,
                                                unsigned int Opc,
                                                uint8_t Flags) {
  uint32_t Key =
      (static_cast<uint32_t>(Opc) << 12) | (static_cast<uint32_t>(Flags) << 4) |
      (static_cast<uint32_t>(LeftF) << 2) | static_cast<uint32_t>(RightF);
  return Key;
}

unsigned WideningIntegerArithmetic::getFillRuleKey(Instruction *I) {
  if (auto *CI = dyn_cast<ICmpInst>(I))
    return ICMP_CONSTANT + CI->getPredicate();
  return TLI->InstructionOpcodeToISD(I->getOpcode());
}

WideningIntegerArithmetic::FillTypeSet
WideningIntegerArithmetic::getFillRules(unsigned Opcode) {
  static constexpr FillTuple Any[] = {{ANYTHING, ANYTHING, ANYTHING}};
  static constexpr FillTuple And[] = {{SIGN, SIGN, SIGN},
                                      {ZEROS, ANYTHING, ZEROS},
                                      {ANYTHING, ZEROS, ZEROS},
                                      {ANYTHING, ANYTHING, ANYTHING}};
  static constexpr FillTuple OrXor[] = {{SIGN, SIGN, SIGN},
                                        {ZEROS, ZEROS, ZEROS},
                                        {ANYTHING, ANYTHING, ANYTHING}};
  static constexpr FillTuple Cmp[] = {{SIGN, SIGN, ZEROS},
                                      {ZEROS, ZEROS, ZEROS}};
  static constexpr FillTuple SignedCmp[] = {{SIGN, SIGN, ZEROS}};

  switch (Opcode) {
  case ISD::ADD:
  case ISD::SUB:
    return Any;
  case ISD::AND:
    return And;
  case ISD::OR:
  case ISD::XOR:
    return OrXor;
  case ICMP_CONSTANT + CmpInst::ICMP_EQ:
  case ICMP_CONSTANT + CmpInst::ICMP_NE:
  case ICMP_CONSTANT + CmpInst::ICMP_UGE:
  case ICMP_CONSTANT + CmpInst::ICMP_UGT:
  case ICMP_CONSTANT + CmpInst::ICMP_ULE:
  case ICMP_CONSTANT + CmpInst::ICMP_ULT:
    return Cmp;
  case ICMP_CONSTANT + CmpInst::ICMP_SGE:
  case ICMP_CONSTANT + CmpInst::ICMP_SGT:
  case ICMP_CONSTANT + CmpInst::ICMP_SLE:
  case ICMP_CONSTANT + CmpInst::ICMP_SLT:
    return SignedCmp;
  default:
    return {};
  }
}

IntegerFillType WideningIntegerArithmetic::getOrNullFillType(
    Instruction *Binop, FillTypeSet AvailableFillTypes,
    IntegerFillType LeftFillType, IntegerFillType RightFillType,
    uint8_t Flags) {
  unsigned int Opc = getFillRuleKey(Binop);

  const auto &Key = makeFillKey(LeftFillType, RightFillType, Opc, Flags);
  const auto &FillIt = FillTypeCache.find(Key);
  if (FillIt != FillTypeCache.end())
    return FillIt->second;

  IntegerFillType Result = UNDEFINED;

  for (const auto &[RequiredLeft, RequiredRight, Res] : AvailableFillTypes) {

    if (!satisfiesFill(LeftFillType, RequiredLeft))
      continue;

    if (!satisfiesFill(RightFillType, RequiredRight))
      continue;

    Result = chooseBestFill(Result, Res);
  }

  // check nowrap flags here
  IntegerFillType FlagResult = UNDEFINED;
  if (LeftFillType == RightFillType) {
    if ((Flags & 1) && LeftFillType == ZEROS)
      FlagResult = ZEROS;
    else if ((Flags & 2) && LeftFillType == SIGN)
      FlagResult = SIGN;
  }

  if (FlagResult != UNDEFINED)
    Result = chooseBestFill(Result, FlagResult);

  FillTypeCache[Key] = Result;
  return Result;
}

void WideningIntegerArithmetic::setFillType(Type *IType) {
  Type *Ty32 = IntegerType::get(*Ctx, 32);
  Type *Ty64 = IntegerType::get(*Ctx, 64);
  EVT VT32 = TLI->getValueType(*DL, Ty32);
  EVT VT64 = TLI->getValueType(*DL, Ty64);

  if (TLI->isSExtCheaperThanZExt(VT32, VT64)) {
    ExtensionChoice = SIGN;
  } else {
    ExtensionChoice = ZEROS;
  }
}

bool WideningIntegerArithmetic::visitSelect(Instruction *Instr) {
  auto *SI = dyn_cast<SelectInst>(Instr);
  auto *TrueVal = SI->getTrueValue();
  auto *FalseVal = SI->getFalseValue();
  auto &Sols0 = AvailableSolutions[TrueVal];
  auto &Sols1 = AvailableSolutions[FalseVal];

  if (Sols0.empty() || Sols1.empty())
    return false;

  int TrueValPayLoad = getKnownFillTypeWidthCached(TrueVal);
  int FalseValPayLoad = getKnownFillTypeWidthCached(FalseVal);
  int BiggestPayload = std::max(TrueValPayLoad, FalseValPayLoad);
  auto Opcode = SI->getOpcode();
  auto OldWidth = SI->getType()->getScalarSizeInBits();
  bool Changed = false;
  for (auto *LeftSol : Sols0) {
    auto LeftFill = LeftSol->getFillType();
    for (auto *RightSol : Sols1) {
      if (LeftFill != RightSol->getFillType())
        continue;

      auto RightSolWidth = RightSol->getUpdatedWidth();
      if (LeftSol->getUpdatedWidth() != RightSolWidth)
        continue;

      auto *SISol = allocateSolution<WIA_SELECT>(
          SolutionAllocator, Opcode, Opcode, LeftFill, BiggestPayload, OldWidth,
          RightSolWidth, std::max(LeftSol->getCost(), RightSol->getCost()),
          Instr);
      Changed |= addNonRedundant(Instr, SISol);
    }
  }
  return Changed;
}

unsigned short WideningIntegerArithmetic::getWidthOrICmpWidth(
    const WideningIntegerSolutionInfo *Sol) {
  unsigned short Width;
  if (const auto *ICmpSol = dyn_cast<WIA_ICMP>(Sol)) {
    Width = ICmpSol->getUpdatedIcmpWidth();
  } else
    Width = Sol->getUpdatedWidth();
  return Width;
}

bool WideningIntegerArithmetic::isSolvedForWidth(Value *V, unsigned int Width) {
  auto It = AvailableSolutions.find(V);
  if (It == AvailableSolutions.end())
    return false;

  bool IsICmpOp = isa<ICmpInst>(V);
  for (auto *Sol : It->second) {
    if (IsICmpOp && Sol->getUpdatedWidth() == Width)
      return true;
    if (getWidthOrICmpWidth(Sol) == Width)
      return true;
  }
  return false;
}

void WideningIntegerArithmetic::numberOperands(Instruction *I,
                                               unsigned int &ValuesSize) {
  auto Ops = I->operand_values();
  auto Opc = I->getOpcode();
  if (Opc == Instruction::CondBr || Opc == Instruction::UncondBr)
    return;

  for (Value *V : Ops) {
    if (isa<BasicBlock>(V)) {
      continue;
    }
    Type *VTy = V->getType();
    if (!VTy->isIntegerTy()) {
      continue;
    }
    if (isa<ExtractValueInst>(V)) {
      continue;
    }

    auto Num = ValueToNum(V);
    if (Num == 0) {
      if (auto *C = dyn_cast<ConstantInt>(V)) {
        visitConstant(C);
      }
      ++ValuesSize;
      ValueNum.insert({V, ValuesSize});
    }
  }
}

bool WideningIntegerArithmetic::LookICmpRegion(Value *V) {
  auto *ICmp = dyn_cast<ICmpInst>(V);
  if (!ICmp)
    return false;

  Type *OpTy = ICmp->getOperand(0)->getType();
  // Look for narrow integer comparisons.
  if (!isSupportedScalarIntType(OpTy))
    return false;

  unsigned Width = OpTy->getScalarSizeInBits();
  return Width > 1 && Width <= 32;
}

bool WideningIntegerArithmetic::isSource(Value *V) {
  if (isa<LoadInst>(V) || isa<Argument>(V) || isa<ConstantInt>(V) ||
      isa<UndefValue>(V) || isa<PoisonValue>(V)) {
    return true;
  }
  if (auto *CB = dyn_cast<CallBase>(V)) {
    return CB->getType()->isIntegerTy();
  }

  return false;
}

bool WideningIntegerArithmetic::isSink(Value *V) {
  return isa<StoreInst>(V) || isa<ReturnInst>(V) || isa<SwitchInst>(V) ||
         isa<CondBrInst>(V) || isa<CallBase>(V) || isa<GetElementPtrInst>(V) ||
         isa<IntToPtrInst>(V) || isa<ICmpInst>(V);
}

bool WideningIntegerArithmetic::isInWorklist(Value *V) {
  auto VNum = ValueToNum(V);
  auto IsVisited = InsideWorklist.test(VNum);
  return IsVisited;
}

void WideningIntegerArithmetic::pushToWorklist(
    Value *V, SmallVectorImpl<Value *> &Worklist) {
  if (auto *I = dyn_cast<Instruction>(V)) {
    if (!TouchedInsts.contains(I)) {
      return;
    }
  }
  auto VNum = ValueToNum(V);
  if (InsideWorklist.test(VNum) == false) {
    InsideWorklist.set(VNum);
    Worklist.push_back(V);
  }
}

bool WideningIntegerArithmetic::isAppropriateValue(Value *V) {
  return (hasAppropriateType(V) && !hasNonIntegerOps(V)) ||
         isa<CondBrInst, UncondBrInst>(V);
}

WideningIntegerArithmetic::RegionResult
WideningIntegerArithmetic::CollectRelevantRegion(
    Instruction *Ext, SmallPtrSetImpl<Instruction *> *Region,
    const SmallPtrSetImpl<Instruction *> &Relevant,
    const SmallPtrSetImpl<Instruction *> &FailedValues) {

  SmallVector<Value *, 32> Worklist;
  SmallPtrSet<Value *, 32> Visited;

  auto AddAppropriateInst = [&](Value *V) {
    auto *I = dyn_cast<Instruction>(V);
    if (I && FailedValues.contains(I))
      return false;
    if (I && Relevant.contains(I))
      return true;
    if (Visited.count(V))
      return true;
    if (isAppropriateValue(V)) {
      Worklist.push_back(V);
      Visited.insert(V);
      return true;
    }
    return false;
  };

  if (!isAppropriateValue(Ext->getOperand(0)))
    return RegionResult::Rejected;

  if (!AddAppropriateInst(Ext))
    return RegionResult::Rejected;

  while (!Worklist.empty()) {

    Value *V = Worklist.pop_back_val();

    if (auto *I = dyn_cast<Instruction>(V)) {
      if (I->isAtomic())
        return RegionResult::Rejected;
      if (Region)
        Region->insert(I);
    }

    bool IsSource = isSource(V);
    bool IsSink = isSink(V);
    // if it's an inside node or an icmp inst inspect the ops.
    if ((!IsSource && !IsSink) || LookICmpRegion(V)) {
      if (auto *I = dyn_cast<Instruction>(V)) {
        for (auto &U : I->operands()) {
          if (!AddAppropriateInst(U)) {
            return RegionResult::Rejected;
          }
        }
      }
    }
    // Add the appropriate users of the source
    // to the worklist.
    if (!IsSink || IsSource) {
      if (!V->hasUseList())
        continue;

      for (Use &U : V->uses()) {
        if (!AddAppropriateInst(U.getUser())) {
          return RegionResult::Rejected;
        }
      }
    }
  }
  return RegionResult::Accepted;
}

void WideningIntegerArithmetic::buildWorklist(
    Function &F, SmallVectorImpl<Value *> &Worklist) {
  if (llvm::none_of(instructions(F), [&](Instruction &I) {
        return isExtOpcode(&I) || LookICmpRegion(&I);
      }))
    return;

  ReversePostOrderTraversal<Function *> RPOT(&F);

  unsigned ValuesSize = 0;
  SmallVector<Instruction *, 8> Seeds;
  for (auto &B : RPOT) {
    for (Instruction &I : *B) {
      if (isAppropriateValue(&I)) {
        ValuesSize += ValueNum.try_emplace(&I, ValuesSize + 1).second;
        numberOperands(&I, ValuesSize);
      }
      if (isExtOpcode(&I) || LookICmpRegion(&I))
        Seeds.push_back(&I);
    }
  }

  if (Seeds.empty())
    return;

  SmallPtrSet<Instruction *, 32> Relevant;
  SmallPtrSet<Instruction *, 32> FailedValues;
  // Start from every extension and try to build the relevant region
  // that we need to solve for fillTypes.
  for (Instruction *Ext : Seeds) {
    if (Relevant.contains(Ext))
      continue;

    SmallPtrSet<Instruction *, 32> Region;
    if (CollectRelevantRegion(Ext, &Region, Relevant, FailedValues) !=
        RegionResult::Accepted) {
      FailedValues.insert(Ext);
      continue;
    }
    Relevant.insert_range(Region);
  }

  if (Relevant.empty())
    return;

  SmallVector<Instruction *, 32> RelevantVec;
  for (BasicBlock *BB : RPOT)
    for (Instruction &I : *BB)
      if (Relevant.contains(&I))
        RelevantVec.push_back(&I);

  if (RelevantVec.size() != Relevant.size()) {
    DenseMap<Instruction *, unsigned> RPOIndex;
    unsigned Rank = 0;
    for (BasicBlock *BB : RPOT)
      for (Instruction &I : *BB)
        RPOIndex[&I] = ++Rank;

    RelevantVec.assign(Relevant.begin(), Relevant.end());
    llvm::sort(RelevantVec, [&](Instruction *A, Instruction *B) {
      return RPOIndex[A] < RPOIndex[B];
    });
  }

  InsideWorklist.resize(ValuesSize + 1);
  SolvedInstructions.resize(ValuesSize + 1);
  // Worklist is LIFO, so we push in reverse RPO.
  // Ops are getting processed before their users.
  for (Instruction *I : llvm::reverse(RelevantVec)) {
    TouchedInsts.insert(I);
    pushToWorklist(I, Worklist);
  }
  AvailableSolutions.reserve(ValuesSize);
  KnownBitsCache.reserve(ValuesSize);
}

bool WideningIntegerArithmetic::isSolved(Value *V) {
  return SolvedInstructions.test(ValueToNum(V));
}

void WideningIntegerArithmetic::deleteSolsForKind(Instruction *I,
                                                  WIAKind Kind) {
  auto SolsIt = AvailableSolutions.find(I);
  if (SolsIt != AvailableSolutions.end()) {
    auto &Sols = SolsIt->getSecond();
    Sols.erase(std::remove_if(Sols.begin(), Sols.end(),
                              [&](const WideningIntegerSolutionInfo *Sol) {
                                return Sol->getKind() == Kind;
                              }),
               Sols.end());
  }
}

bool WideningIntegerArithmetic::checkOperands(
    Value *PopVal, SmallVectorImpl<Value *> &Worklist) {
  auto *I = dyn_cast<Instruction>(PopVal);
  if (!I || isa<CondBrInst, UncondBrInst>(I))
    return true;

  bool OpsSolved = true;
  if (isExtOpcode(I)) {
    auto *Op = I->getOperand(0);
    // Don't try to widen already widened loads
    if (auto *LI = dyn_cast<LoadInst>(Op)) {
      deleteSolsForKind(LI, WIAK_WIDEN);
    }
    // Similarly for truncs if they are already widened
    if (auto *TI = dyn_cast<TruncInst>(Op)) {
      auto *InnerOp = TI->getOperand(0);
      if (auto *LI = dyn_cast<LoadInst>(InnerOp)) {
        deleteSolsForKind(LI, WIAK_WIDEN);
      }
    }
  }

  for (Value *V : I->operand_values()) {
    if (!V->getType()->isIntegerTy() || isa<BasicBlock>(V))
      continue;

    if (isa<ExtractValueInst>(V))
      createDefaultSol(V);

    if (auto *Gep = dyn_cast<GetElementPtrInst>(V)) {
      for (auto &Gop : Gep->operands()) {
        Value *GopVal = Gop.get();
        if (hasAppropriateType(GopVal)) {
          pushToWorklist(GopVal, Worklist);
        }
      }
    }
    bool HasApprTy = hasAppropriateType(V);
    unsigned short ReqWidth = V->getType()->getScalarSizeInBits();

    bool WidthSolved =
        getMatchingWidthSol(V, AvailableSolutions, ReqWidth) != nullptr;
    bool PartiallySolved = isPartiallySolved(V);
    if (!HasApprTy && !PartiallySolved) {
      createDefaultSol(V);
      OpsSolved = false;
    } else if ((!PartiallySolved || !WidthSolved) && HasApprTy) {
      if (!PartiallySolved) {
        createDefaultSol(V);
      }

      if (!isInWorklist(V)) {
        pushToWorklist(V, Worklist);
      }
      OpsSolved = false;
    }
  }
  return OpsSolved;
}

void WideningIntegerArithmetic::pushUsersToWorklist(
    Value *V, SmallVectorImpl<Value *> &Worklist) {

  if (auto *I = dyn_cast<Instruction>(V)) {
    for (auto *U : I->users()) {
      if (U == I) {
        continue;
      }
      pushToWorklist(U, Worklist);
      // We need to reset here because we might need to resolve
      // the user we just pushed to the worklist.
      SolvedInstructions.reset(ValueToNum(U));
    }
  }
}

void WideningIntegerArithmetic::clearTables() {
  AvailableSolutions.clear();
  SolvedInstructions.clear();
  InsideWorklist.clear();
  ValueNum.shrink_and_clear();
  KnownBitsCache.clear();
  SolutionAllocator.Reset();
  TouchedInsts.clear();
  FillTypeCache.clear();
}

void WideningIntegerArithmetic::collectLegalFillTuples(
    Instruction *I, IntegerFillType ResultFill,
    SmallVectorImpl<FillTuple> &AllOpFillTuples) {

  AllOpFillTuples.clear();
  std::optional<bool> IsINonNeg;

  auto AddTuple = [&](IntegerFillType L, IntegerFillType R,
                      IntegerFillType Produced) {
    if (!satisfiesFill(Produced, ResultFill)) {
      // SExt and ZExt can produce the same upper bits
      // if I is no negative.
      bool IsDiffFill = (Produced == ZEROS && ResultFill == SIGN) ||
                        (Produced == SIGN && ResultFill == ZEROS);
      if (!IsDiffFill)
        return;

      if (!IsINonNeg.has_value())
        IsINonNeg = isKnownNonNeg(I);

      if (!*IsINonNeg)
        return;
    }
    FillTuple T = {L, R, Produced};
    if (!llvm::is_contained(AllOpFillTuples, T))
      AllOpFillTuples.emplace_back(T);
  };

  if (I->getOpcode() == Instruction::Select) {
    AddTuple(SIGN, SIGN, SIGN);
    AddTuple(ZEROS, ZEROS, ZEROS);
    AddTuple(ANYTHING, ANYTHING, ANYTHING);
  }

  switch (I->getOpcode()) {
  case Instruction::Add:
  case Instruction::Sub: {
    if (I->hasNoUnsignedWrap() && ResultFill == ZEROS) {
      AddTuple(ZEROS, ZEROS, ZEROS);
    }
    if (I->hasNoSignedWrap() && ResultFill == SIGN) {
      AddTuple(SIGN, SIGN, SIGN);
    }
    break;
  }

  default:
    break;
  }

  const auto &Rules = getFillTypes(I);
  for (const auto &[L, R, Res] : Rules) {
    // Res comes from the Rules of the paper
    AddTuple(L, R, Res);
  }
}

bool WideningIntegerArithmetic::chooseFillTuple(
    Instruction *I, IntegerFillType ResultFill,
    SmallVectorImpl<IntegerFillType> &OpsFills,
    SmallVectorImpl<FillTuple> *GeneratedTuples) {

  if (GeneratedTuples)
    GeneratedTuples->clear();

  OpsFills.assign(I->getNumOperands(), ANYTHING);
  if (I->getOpcode() == Instruction::PHI) {
    OpsFills.assign(I->getNumOperands(), ResultFill);
    return true;
  }
  if (I->getOpcode() == Instruction::Trunc) {
    OpsFills[0] = ResultFill;
    return true;
  }

  SmallVector<FillTuple, 4> LocalTuples;
  auto &AllOpFillTuples = GeneratedTuples ? *GeneratedTuples : LocalTuples;
  collectLegalFillTuples(I, ResultFill, AllOpFillTuples);

  if (AllOpFillTuples.empty())
    return false;

  if (AllOpFillTuples.size() == 1) {
    const auto &[L, R, Produced] = AllOpFillTuples.front();
    assignOpFills(I, L, R, OpsFills);
  } else {
    // if we have more than one OpFills to select,
    // delay that choice to the PromoteConstraintSolver
    // as here it's very complex to check for this.
    // If we have the graph already built, it's easier
    // to find a suitable fillType.
    assignOpFills(I, PENDING, PENDING, OpsFills);
  }
  return true;
}

unsigned
WideningIntegerArithmetic::getExtensionChoice(enum IntegerFillType ExtChoice) {
  return ExtChoice == SIGN ? Instruction::SExt : Instruction::ZExt;
}

bool WideningIntegerArithmetic::visitPhi(Instruction *Instr) {
  auto It = AvailableSolutions.find(Instr);
  if (It == AvailableSolutions.end()) {
    createDefaultSol(Instr);
    return true;
  }
  return false;
}

bool WideningIntegerArithmetic::combineSols(
    Instruction *Instr, SmallVectorImpl<Value *> &Worklist) {
  bool Changed = false;
  Value *OP0 = Instr->getOperand(0);
  Value *OP1 = Instr->getOperand(1);
  auto &Sols0 = AvailableSolutions[OP0];
  auto &Sols1 = AvailableSolutions[OP1];
  unsigned Opcode = Instr->getOpcode();

  if (Sols0.empty() || Sols1.empty())
    return false;

  ICmpInst *ICmpInstr = nullptr;
  Type *I1Ty = nullptr;
  if (Opcode == Instruction::ICmp) {
    ICmpInstr = dyn_cast<ICmpInst>(Instr);
    I1Ty = Type::getInt1Ty(*Ctx);
  }

  uint8_t WrapFlags = 0;
  if (auto *OBO = dyn_cast<OverflowingBinaryOperator>(Instr)) {
    if (OBO->hasNoUnsignedWrap())
      WrapFlags |= 1;
    if (OBO->hasNoSignedWrap())
      WrapFlags |= 2;
  }
  const auto &OperandFillTypes = getFillTypes(Instr);
  unsigned short FillTypeWidth = getKnownFillTypeWidthCached(Instr);
  KnownBits KB;
  getKnownBitsCached(Instr, KB);

  IntegerFillType InstFill = determineFill(KB, FillTypeWidth);

  for (WideningIntegerSolutionInfo *LeftSolution : Sols0) {
    unsigned short LeftUpdWidth = LeftSolution->getUpdatedWidth();
    if (LeftUpdWidth == 0 || LeftUpdWidth < FillTypeWidth)
      continue;
    for (WideningIntegerSolutionInfo *RightSolution : Sols1) {
      unsigned short RightUpdWidth = RightSolution->getUpdatedWidth();
      if ((LeftUpdWidth != RightUpdWidth) || RightUpdWidth == 0)
        continue;
      IntegerFillType Fill = InstFill;
      if (InstFill == ANYTHING) {
        auto LeftFill = LeftSolution->getFillType();
        auto RightFill = RightSolution->getFillType();
        // Infer the ResultFill from the stored
        // (leftFill, RightFill, ResultFill) rules,
        // using the operand fills and the NoWrapFlags.
        Fill = getOrNullFillType(Instr, OperandFillTypes, LeftFill, RightFill,
                                 WrapFlags);
      }

      if (Fill == UNDEFINED) {
        continue;
      }
      EVT NewVT = EVT::getIntegerVT(*Ctx, LeftUpdWidth);
      auto InstOpc = Instr->getOpcode();
      auto Opc = TLI->InstructionOpcodeToISD(Opcode);
      auto TLIOpLegal =
          TLI->isOperationLegalOrCustomOrPromote(Opc, NewVT) ||
          TLI->getTypeAction(*Ctx, NewVT) == TargetLowering::TypePromoteInteger;
      if (!TLIOpLegal && InstOpc != Instruction::ICmp) {
        continue;
      }
      if (InstOpc == Instruction::ICmp) {
        auto Op0VT =
            TLI->getValueType(*DL, Type::getIntNTy(*Ctx, LeftUpdWidth));
        if (!TLI->isTypeLegal(Op0VT)) {
          continue;
        }
      }

      InstructionCost Cost = 0;
      unsigned short UpdatedWidth = LeftUpdWidth;
      auto *UpdatedWidthTy = Type::getIntNTy(*Ctx, UpdatedWidth);
      if (!isa<ICmpInst>(Instr)) {
        Cost = TTI->getArithmeticInstrCost(Opcode, UpdatedWidthTy, TTICostKind);
        unsigned short OldWidth = Instr->getType()->getIntegerBitWidth();
        auto *Sol = allocateSolution<WIA_BINOP>(
            SolutionAllocator, Opcode, Opcode, Fill, FillTypeWidth, OldWidth,
            UpdatedWidth, Cost, Instr);
        Sol->addOperand(LeftSolution);
        Sol->addOperand(RightSolution);
        if (addNonRedundant(Instr, Sol)) {
          Changed = true;
        }
      } else {
        Value *VI = dyn_cast<Value>(Instr);
        Cost = TTI->getCmpSelInstrCost(Instruction::ICmp, UpdatedWidthTy, I1Ty,
                                       ICmpInstr->getPredicate(), TTICostKind);
        auto *Sol =
            allocateSolution<WIA_ICMP>(SolutionAllocator, Opcode, Opcode, Fill,
                                       FillTypeWidth, 1, 1, Cost, VI);
        Sol->setUpdatedIcmpWidth(LeftUpdWidth);
        Sol->addOperand(LeftSolution);
        Sol->addOperand(RightSolution);
        if (addNonRedundant(Instr, Sol))
          Changed = true;
      }
    }
  }
  if (AvailableSolutions[Instr].empty()) {
    createDefaultSol(Instr);
    Changed = true;
  }
  return Changed;
}

bool WideningIntegerArithmetic::visitDropExt(
    Instruction *Instr, SmallVectorImpl<Value *> &Worklist) {
  Value *N0 = Instr->getOperand(0);
  unsigned int OldWidth = N0->getType()->getScalarSizeInBits();
  if (!isSolvedForWidth(N0, OldWidth)) {
    pushToWorklist(N0, Worklist);
    return false;
  }
  unsigned ExtensionOpc = getExtensionChoice(ExtensionChoice);
  unsigned int ExtendedWidth = Instr->getType()->getScalarSizeInBits();
  auto *OldTy = Type::getIntNTy(*Ctx, OldWidth);
  auto *ExtTy = Type::getIntNTy(*Ctx, ExtendedWidth);
  if (!llvm::isPowerOf2_32(ExtendedWidth) || !llvm::isPowerOf2_32(OldWidth)) {
    return false;
  }

  bool Added = false;
  // For Overflowing operators we cannot drop an extension
  // if we can't prove a no-wrap.
  if (auto *Binop = dyn_cast<OverflowingBinaryOperator>(N0)) {
    bool MissingNoWrap = (isa<SExtInst>(Instr) && !Binop->hasNoSignedWrap()) ||
                         (isa<ZExtInst>(Instr) && !Binop->hasNoUnsignedWrap());
    if (MissingNoWrap) {
      auto *Sol = allocateSolution<WIA_NOOP>(
          SolutionAllocator, Instr->getOpcode(), ExtensionOpc, ExtensionChoice,
          ExtendedWidth, OldWidth, ExtendedWidth, 0, Instr);
      auto *MatchingSol = getMatchingWidthSol(N0, AvailableSolutions, OldWidth);
      if (MatchingSol != nullptr) {
        Sol->addOperand(MatchingSol);
        Added = addNonRedundant(Instr, Sol);
      }
      return false;
    }
  }
  // Add a no-op sol, meaning we just keep the extension
  // In a case we can't drop it later on.
  unsigned short FillTypeWidth = getKnownFillTypeWidthCached(N0);
  WideningIntegerSolutionInfo *WidenSol = allocateSolution<WIA_NOOP>(
      SolutionAllocator, Instr->getOpcode(), Instr->getOpcode(),
      ExtensionChoice, FillTypeWidth, OldWidth, ExtendedWidth, 0, Instr);
  auto *MatchingSol = getMatchingWidthSol(N0, AvailableSolutions, OldWidth);
  if (MatchingSol != nullptr) {
    WidenSol->addOperand(MatchingSol);
    Added = addNonRedundant(Instr, WidenSol);
  }
  auto ExtCost = TTI->getCastInstrCost(
      Instr->getOpcode() == Instruction::SExt ? Instruction::SExt
                                              : Instruction::ZExt,
      ExtTy, OldTy, TTI::CastContextHint::None, TTICostKind);
  if (isa<LoadInst>(N0))
    ExtCost = 0;

  bool Changed = Added;
  Value *VInstr = dyn_cast<Value>(Instr);
  SmallVector<WideningIntegerSolutionInfo *, 8> &ExprSolutions =
      AvailableSolutions[N0];
  for (WideningIntegerSolutionInfo *Solution : ExprSolutions) {
    if (Solution->getKind() == WIAK_DROP_EXT ||
        Solution->getKind() == WIAK_WIDEN ||
        Solution->getNewOpcode() == FILL_INST_OPC) {
      continue;
    }
    if (Solution->getUpdatedWidth() == ExtendedWidth &&
        !isTruncKind(Solution)) {
      continue;
    }
    // We assume we can drop the extension and we will later see if it's needed.
    unsigned short FillTypeWidth = Solution->getFillTypeWidth();
    if (FillTypeWidth > OldWidth && !isTruncKind(Solution)) {
      continue;
    }
    auto Cost = Solution->getCost();
    if (Cost < 0) {
      Cost = 0;
    }
    WideningIntegerSolutionInfo *Expr = allocateSolution<WIA_DROP_EXT>(
        SolutionAllocator, Instr->getOpcode(), Solution->getNewOpcode(),
        Solution->getFillType(), FillTypeWidth, ExtendedWidth /*OldWidth*/,
        Solution->getUpdatedWidth() /*NewWidth*/, Cost - ExtCost, Instr);
    Expr->addOperand(Solution);
    Changed |= addNonRedundant(VInstr, Expr);
    for (auto NewWidth : IntegerSizes) {
      // try to find extra casts to a new width
      if (NewWidth >= FillTypeWidth && NewWidth != OldWidth &&
          NewWidth != ExtendedWidth) {
        auto NoopOldWidth = Solution->getWidth();
        if (isa<ICmpInst>(N0)) {
          NoopOldWidth = 1;
        }
        auto *Sol = allocateSolution<WIA_NOOP>(
            SolutionAllocator, Instr->getOpcode(), Instr->getOpcode(),
            ExtensionChoice, FillTypeWidth, NoopOldWidth, NewWidth, Cost,
            VInstr);
        Sol->addOperand(Solution);
        Changed |= addNonRedundant(VInstr, Sol);
      }
    }
  }
  return Changed;
}

bool WideningIntegerArithmetic::canDropTruncZext(Instruction *Instr, Value *N0,
                                                 unsigned short NewWidth) {
  bool CanDrop = true;
  if (isa<LoadInst>(N0) && NewWidth == 8) {
    auto *SolIt = std::find_if(AvailableSolutions[N0].begin(),
                               AvailableSolutions[N0].end(),
                               [&](const WideningIntegerSolutionInfo *Sol) {
                                 return Sol->getUpdatedWidth() == 8 &&
                                        Sol->getKind() == WIAK_DROP_EXT &&
                                        Sol->getOpcode() == Instruction::ZExt;
                               });
    bool SolExists = SolIt != AvailableSolutions[N0].end();

    if (MDNode *RangeMD = Instr->getMetadata(LLVMContext::MD_range)) {
      unsigned NumOperands = RangeMD->getNumOperands();
      for (unsigned I = 0; I + 1 < NumOperands; I += 2) {
        ConstantInt *Low =
            mdconst::dyn_extract<ConstantInt>(RangeMD->getOperand(I));
        ConstantInt *High =
            mdconst::dyn_extract<ConstantInt>(RangeMD->getOperand(I + 1));
        if (Low && High) {
          auto HighNum = High->getValue().getZExtValue();
          if (HighNum > 2 && SolExists) {
            CanDrop = false;
            break;
          }
        }
      }
    }
  }
  return CanDrop;
}

bool WideningIntegerArithmetic::visitDropTrunc(
    Instruction *Instr, SmallVectorImpl<Value *> &Worklist) {

  Value *N0 = Instr->getOperand(0);
  Value *VInstr = dyn_cast<Value>(Instr);
  auto NarrowTy = Instr->getType();
  auto WideTy = N0->getType();
  unsigned short TruncatedWidth = NarrowTy->getScalarSizeInBits();
  if (!llvm::isPowerOf2_32(TruncatedWidth)) {
    return false;
  }
  unsigned int WideWidth = N0->getType()->getScalarSizeInBits();
  if (!isSolvedForWidth(N0, WideWidth)) {
    pushToWorklist(N0, Worklist);
    return false;
  }

  auto ExprSolutionsIt = AvailableSolutions.find(N0);
  bool Changed = false;
  // NewWidth is the width of the value before the truncation
  auto *DstTy = N0->getType();
  unsigned short NewWidth = DstTy->getScalarSizeInBits();
  unsigned short FillTypeWidth = getKnownFillTypeWidthCached(Instr);
  WideningIntegerSolutionInfo *NoTruncSol = allocateSolution<WIA_NOOP>(
      SolutionAllocator, Instr->getOpcode(), Instr->getOpcode(),
      ExtensionChoice, FillTypeWidth, NewWidth, TruncatedWidth, 0, Instr);
  auto *MatchingSol = getMatchingWidthSol(N0, AvailableSolutions, WideWidth);
  if (MatchingSol != nullptr) {
    NoTruncSol->addOperand(MatchingSol);
    Changed |= addNonRedundant(Instr, NoTruncSol);
  }

  bool CanDrop = canDropTruncZext(Instr, N0, NewWidth);
  if (!CanDrop)
    return Changed;

  SmallVector<WideningIntegerSolutionInfo *, 8> &ExprSolutions =
      ExprSolutionsIt->getSecond();
  auto TruncCost =
      TTI->getCastInstrCost(Instruction::Trunc, NarrowTy, WideTy,
                            TTI::CastContextHint::None, TTICostKind);
  for (auto *Sol : ExprSolutions) {
    auto Cost = Sol->getCost();
    if (Cost < 0)
      Cost = 0;
    if (Sol->getFillTypeWidth() > TruncatedWidth)
      continue;

    WideningIntegerSolutionInfo *Expr = allocateSolution<WIA_DROP_LOCOPY>(
        SolutionAllocator, Instr->getOpcode(), Sol->getNewOpcode(),
        Sol->getFillType(), Sol->getFillTypeWidth(), TruncatedWidth,
        Sol->getUpdatedWidth(), Cost - TruncCost, dyn_cast<Value>(Instr));
    Expr->setOperands(Sol->getOperands());
    bool Added = addNonRedundant(VInstr, Expr);
    if (Added) {
      Changed |= Added;
    }
  }
  for (auto *Sol : ExprSolutions) {
    auto Cost = Sol->getCost();
    if (Cost < 0)
      Cost = 0;
    if (Sol->getFillTypeWidth() > TruncatedWidth)
      continue;
    Type *FromTy = Type::getIntNTy(*Ctx, TruncatedWidth);
    Type *ToTy = Type::getIntNTy(*Ctx, NewWidth);
    if (TLI->isTruncateFree(ToTy, FromTy)) {
      Cost = 0;
    } else {
      Cost = Cost - TruncCost;
    }
    WideningIntegerSolutionInfo *Expr = allocateSolution<WIA_DROP_LOIGNORE>(
        SolutionAllocator, Instr->getOpcode(), Sol->getNewOpcode(),
        Sol->getFillType(), Sol->getFillTypeWidth(), TruncatedWidth,
        Sol->getUpdatedWidth(), Cost, Instr);
    Expr->setOperands(Sol->getOperands());
    Changed |= addNonRedundant(VInstr, Expr);
  }
  return Changed;
}

bool WideningIntegerArithmetic::visitInstruction(
    Instruction *Instr, SmallVectorImpl<Value *> &Worklist) {
  unsigned Opcode = Instr->getOpcode();
  if (Instr->isBinaryOp() && Instr->getType()->isIntOrIntVectorTy())
    return combineSols(Instr, Worklist);

  switch (Opcode) {
  case Instruction::ICmp:
    return combineSols(Instr, Worklist);
  case Instruction::ZExt:
  case Instruction::SExt:
    return visitDropExt(Instr, Worklist);
  case Instruction::Trunc:
    return visitDropTrunc(Instr, Worklist);
  case Instruction::PHI:
    return visitPhi(Instr);
  case Instruction::Select:
    return visitSelect(Instr);
  default:
    break;
  }
  unsigned short Width = Instr->getType()->getScalarSizeInBits();
  auto *Sol = allocateSolution<WideningIntegerSolutionInfo>(
      SolutionAllocator, Opcode, Opcode, ANYTHING, 0, Width, Width,
      InstructionCost(0), WIAK_UNKNOWN, Instr);
  return addNonRedundant(Instr, Sol);
}

bool WideningIntegerArithmetic::solveInst(Value *PopVal,
                                          SmallVectorImpl<Value *> &Worklist) {
  bool Changed = false;

  if (auto *I = dyn_cast<Instruction>(PopVal)) {
    switch (I->getOpcode()) {
    case Instruction::UncondBr:
    case Instruction::CondBr:
    case Instruction::Load:
    case Instruction::Call:
    case Instruction::Invoke:
    case Instruction::PtrToInt:
    case Instruction::FPToSI:
    case Instruction::FPToUI:
      // Create the Top solution for some insts we don't change
      Changed = createDefaultSol(PopVal);
      SolvedInstructions.set(ValueToNum(PopVal));
      break;
    default:
      if (isa<IntegerType>(PopVal->getType()) && hasAppropriateType(PopVal)) {
        Changed |= visitInstruction(I, Worklist);
      }
      break;
    }
  }
  if (isa<UndefValue>(PopVal)) {
    Changed |= visitUndef(PopVal);
  }
  if (Changed)
    pushUsersToWorklist(PopVal, Worklist);

  return Changed;
}

void WideningIntegerArithmetic::processWorklist(
    SmallVectorImpl<Value *> &Worklist) {

  while (!Worklist.empty()) {
    auto *PopVal = Worklist.pop_back_val();
    auto VNum = ValueToNum(PopVal);
    InsideWorklist.reset(VNum);
    auto &Sols = AvailableSolutions[PopVal];
    if (shouldIgnoreValue(PopVal)) {
      if (Sols.empty()) {
        createDefaultSol(PopVal);
      }
      SolvedInstructions.set(VNum);
      continue;
    }
    if (isSolved(PopVal)) {
      continue;
    }
    bool OpsSolved = checkOperands(PopVal, Worklist);
    bool Changed = solveInst(PopVal, Worklist);
    // if no new solutions and ops are solved we are done.
    if (!Changed && OpsSolved) {
      SolvedInstructions.set(VNum);
      InsideWorklist.reset(VNum);
    }
  }
}

bool WideningIntegerArithmetic::visitWidening(Function &F) {
  SmallVector<Value *, 128> Worklist;
  // We build the worklist by starting from each extension
  // and inspect only the relevant IR, so we don't use the
  // expensive width solver on unrelated instructions.
  buildWorklist(F, Worklist);
  if (Worklist.empty()) {
    Worklist.clear();
    return true;
  }
  processWorklist(Worklist);
  Worklist.clear();
  return true;
}

// WIA information that later classes need
struct WIAInfo {
  // Check if the given Value has the request Solution
  // with a particular width and fillType
  llvm::function_ref<bool(Value *, unsigned, IntegerFillType)>
      HasAppropriateSolution;

  // This function is of high importance
  // defined in the WIA class as chooseFillTuple
  // Try to find matching fill types when we have a
  // an Instructions with a result filltype
  llvm::function_ref<bool(Instruction *, IntegerFillType,
                          SmallVectorImpl<IntegerFillType> &,
                          SmallVectorImpl<FillTuple> *)>
      ChooseOpsFills;

  // Get the extension TTI cost to go from SrcTy to DstTy
  llvm::function_ref<InstructionCost(Type *, Type *, IntegerFillType)>
      GetExtTTICost;

  // Check if the zero extend from SrcTy to DstTy is free.
  llvm::function_ref<bool(Type *, Type *)> IsZExtFree;

  // Check if the Ext is free
  llvm::function_ref<bool(Instruction *)> IsExtFree;

  // Get the known bits from the cache, do not try to recompute them.
  llvm::function_ref<void(Value *, KnownBits &)> GetKnownBitsCached;

  // Check if Value V is known to be non negative.
  llvm::function_ref<bool(Value *)> IsKnownNonNeg;

};

bool WideningIntegerArithmetic::hasPromotionSolution(Value *V, unsigned Width,
                                                     IntegerFillType Fill) {
  auto SolsIt = AvailableSolutions.find(V);
  if (SolsIt == AvailableSolutions.end())
    return false;

  const auto &Sols = SolsIt->getSecond();

  // ANYTHING is allowed because we check it at a later stage at
  // the PromoteConstraintSolver
  return llvm::any_of(Sols, [=](WideningIntegerSolutionInfo *Sol) {
    return Sol->getUpdatedWidth() == Width &&
           (Sol->getFillType() == Fill ||
            (Fill == ANYTHING && Sol->getFillType() != UNDEFINED));
  });
}

InstructionCost WideningIntegerArithmetic::getExtTTICost(Type *SrcTy,
                                                         Type *DstTy,
                                                         IntegerFillType Fill) {
  if (Fill == ZEROS && TLI && TLI->isZExtFree(SrcTy, DstTy)) {
    return 0;
  }

  unsigned CastOpc = Fill == SIGN ? Instruction::SExt : Instruction::ZExt;

  InstructionCost Cost = TTI->getCastInstrCost(
      CastOpc, DstTy, SrcTy, TTI::CastContextHint::Normal, TTICostKind);

  if (Fill == SIGN && SrcTy->isIntegerTy(32) && DstTy->isIntegerTy(64))
    Cost = std::max(Cost, InstructionCost(1));

  return std::max(Cost, InstructionCost(0));
}

// What to do with an extension?
enum class ExtStrategy {
  KeepExt,            // Keep the extension
  PromoteSource,      // Promote the op of that extension and
                      // all relevant insts.
};

enum BoundaryRewriteKind {
  RepairNarrowValue, // Truncate a promoted value for a use
                     // that needs to stay narrow.
};

// Treat some instructions as boundaries, stop examining users further.
// This can simplify cases but we might lose some opportunities.
struct BoundaryRewrite {
  // The specific operand use to repair
  Use *ExtUse = nullptr;

  // The instruction containing ExtUse
  Instruction *User = nullptr;

  // The action selected by the planner.
  BoundaryRewriteKind Kind;

  // The required type for the replacement.
  Type *ResultTy = nullptr; // for TruncSource/ExtSource.

  // The operand value captured when planning a wide-graph boundary repair.
  Value *OriginalValue =
      nullptr; // The original value we see at the plan phase.

  // As example:
  //
  // Suppose we managed somehow to promote the sum
  // sum = add i16 %x, %y
  // store i16 %sum, ptr %p
  //
  // Then we need to insert a repair to the store.
  //
  // ExtUse: %sum
  // User: The store Instruction.
  // Kind: RepairNarrowValue
  // ResultTy : i16, what the store requires.
  // Original Value: %Sum
};

// when merging fills we can either have a conflict or changed or unchanged
enum class MergeFillResult { Conflict, Unchanged, Changed };

// A structure to hold all specific info about an extension plan.
// This holds analysis data and more
struct ExtRewritePlan {
  ExtStrategy Kind = ExtStrategy::KeepExt;
  // The FillType of op0 of the cast needed for legality purposes.
  IntegerFillType SourcePromoteFill = UNDEFINED;
  unsigned NarrowWidth = 0;
  // The promoted width.
  unsigned WideWidth = 0;

  // Preserve discovery order when inserting promoted operands into the IR.
  SmallSetVector<Instruction *, 8> InstsToPromote;

  // Replace cast instructions with their operand, track them.
  SmallPtrSet<Instruction *, 8> InstsToReplaceWithOperand;

  // Similar for some ext cases.
  SmallPtrSet<Instruction *, 8> ExtsToReplaceWithOperand;

  // What FillType each value requires.
  DenseMap<Value *, IntegerFillType> RequiredFill;

  // Only for constants, they need different fill per use.
  DenseMap<const Use *, IntegerFillType> RequiredOperandFill;

  // Uses that have already DstWidth
  SmallPtrSet<Value *, 8> WideLeaves;

  // Mark loads to be extended.
  DenseMap<Value *, IntegerFillType> LoadsToExtend;

  // Track integer values outside of the promoted graph such as args.
  DenseMap<Value *, IntegerFillType> ExternalOpsToExtend;

  // Mark instructions eligible from being removed.
  SmallVector<Instruction *, 4> InstsToRemove;

  // Treat some instructions as boundaries, we can rewrite them
  // but we don't rewrite their users
  SmallVector<BoundaryRewrite, 4> BoundaryRewrites;

  // Some zext instructions that are removed may need repair
  // with an end mask to mask the promoted value.
  bool NeedsSourcePromoteZExtRepair = false;

  // OP0 of the cast.
  Value *Source = nullptr;

  // The cast instruction.
  Instruction *Ext = nullptr;

};

struct SourcePromoteGraph {

  SourcePromoteGraph() = default;

  // The Cast Instruction
  CastInst *Ext = nullptr;

  // Op0 of the Cast Instruction.
  Value *Source = nullptr;

  // The src width of the cast.
  unsigned SrcWidth;

  // The dst width of the cast.
  unsigned DstWidth;

  // Required fill for Source at DstWidth.
  // Individual operands may require different fills.
  IntegerFillType Fill;

  // Save fillType together with Value or Node Id, this is faster
  // than holding them in different data structures.
  struct NodeState {
    unsigned NodeId;
    IntegerFillType Required : 3;
    IntegerFillType LastProcessedFill : 3;
    bool CompletedOperands : 1;

    constexpr NodeState(unsigned Id = 0, IntegerFillType Fill = ANYTHING)
        : NodeId(Id), Required(Fill), LastProcessedFill(UNDEFINED),
          CompletedOperands(false) {}
  };
  static_assert(sizeof(NodeState) == 8, "keep the original state size");

  using NodeList = SmallVector<std::pair<Value *, unsigned>, 8>;
  NodeList Nodes;

  SmallDenseMap<Value *, NodeState, 16> States;

  bool containsNode(Value *V) const {
    auto It = States.find(V);
    // NodeIds start from 1.
    return It != States.end() && It->second.NodeId != 0;
  }

  void addNode(Value *V) {
    auto &State = States[V];
    if (State.NodeId != 0)
      return;
    State.NodeId = Nodes.size() + 1;
    Nodes.emplace_back(V, State.NodeId);
  }

  IntegerFillType getRequiredFill(Value *V,
                                  IntegerFillType Default = UNDEFINED) const {
    auto It = States.find(V);
    return It == States.end() || It->second.Required == UNDEFINED
               ? Default
               : It->second.Required;
  }

  void setRequiredFill(Value *V, IntegerFillType Fill) {
    States[V].Required = Fill;
  }

  // Non promoted values
  SmallPtrSet<Value *, 8> ExternalLeaves;
  SmallPtrSet<Value *, 8> WideLeaves;

  // casts and truncs
  SmallVector<Instruction *, 4> InstsToRemove;

  // Capture internal casts inside the graph that are
  // eligible to be removed when we are obtaining a wide value.
  // For example, when promoting to i64, zext i8 %x to i32 is being removed and
  // %x is safely extended to i64. The casts include both extensions and
  // trunations.
  SmallPtrSet<Instruction *, 8> InstsToReplaceWithOperand;

  // Capture additional extensions exits whose result already have the
  // destination width zext i32 %v to i64, is being redundant when %v is safely
  // widened to i64.
  SmallPtrSet<Instruction *, 8> ExtsToReplaceWithOperand;

  // Mark loads to be extended.
  DenseMap<Value *, IntegerFillType> LoadsToExtend;

  // Track integer values outside of the promoted graph such as args.
  DenseMap<Value *, IntegerFillType> ExternalOpsToExtend;
  bool NeedsRootZExtRepair = false;

  // Treat some instructions as boundaries, we can rewrite them
  // but we don't rewrite their users
  SmallVector<BoundaryRewrite, 4> BoundaryRewrites;
};

// Separate operations when promoting to different types.
// Each type requires different actions.
enum class SourcePromoteNodeKind {
  Unsupported,
  NormalOp,           // add/sub/mul/and/or/xor/select/phi
  ReplaceWithOperand, // trunc
  Compare,            // icmp
};

// Behavior for users in the source promote plan
enum class UserStrategy { Reject, AcceptAndPush, AcceptNoPush };

class PromoteConstraintSolver;
struct SourcePromoteNewlyExtsInfo;

// For %v = and i16 %x, 255
// zext(v) and sext(v) produce the same bits.
// Try to capture that.
static IntegerFillType mergeValueFills(Value *V, IntegerFillType Curr,
                                       IntegerFillType Candidate,
                                       const WIAInfo &Info) {
  if (((Curr == SIGN && Candidate == ZEROS) ||
       (Curr == ZEROS && Candidate == SIGN)) &&
      Info.IsKnownNonNeg(V))
    return Curr;

  return chooseBestFill(Curr, Candidate);
}

struct WideProfit;
struct SourcePromoteProfitDecision;

/// @brief
/// This class performs an additional analysis for each extension CI.
/// If the extended bits are used downstream it tries to promote all
/// the relevant instructions of CI to a greater width with an
/// appropriate fillType for each instruction.
/// This allows us to legally drop the extension.
class ExtRewritePlanner {
  const TargetTransformInfo *TTI = nullptr;
  const TargetLowering *TLI = nullptr;
  const DataLayout *DL;
  LoopInfo *LI = nullptr;
  WIAInfo WiaInfo;
  bool OptimizeForSize = false;
  WIATuplesMap SharedLegalTuples;

  static constexpr unsigned MaxGraphNodes = 96;

public:
  ExtRewritePlanner(const TargetTransformInfo *TTI, const TargetLowering *TLI,
                    const DataLayout *DL, LoopInfo *LI, WIAInfo WiaInfo,
                    LLVMContext &Ctx, bool OptimizeForSize)
      : TTI(TTI), TLI(TLI), DL(DL), LI(LI), WiaInfo(WiaInfo),
        OptimizeForSize(OptimizeForSize), Ctx(Ctx) {}

  // Analyze functions to determine if we can drop the cast or not.
  // They also provide us a plan on how to drop if we can drop it.
  std::optional<ExtRewritePlan> analyze(Instruction *Ext);
  std::optional<ExtRewritePlan> analyzeExt(CastInst *Ext);

private:
  LLVMContext &Ctx;

  // Count extensions that are folding into a load
  // This matters for some improvements.
  struct ExtLoadMats {
    unsigned Count = 0;
    bool AllInLoadBlock = true;
  };

  // Checks if V is zero above NarrowWidth.
  bool isKnownZeroAbove(Value *V, unsigned NarrowWidth) const;
  // Checks if V is sign extended above NarrowWidth.
  bool isKnownSignExtended(Value *V, unsigned NarrowWidth) const;

  // Find all available integer filltypes for the operands of I
  // having an appropriate ResultFill as a filltype
  bool chooseOpsFills(Instruction *I, IntegerFillType ResultFill,
                      SmallVectorImpl<IntegerFillType> &OpFills);

  // Try to combine the IntegerFillType result from V if it has an existing Fill
  // With what is required at this expression (NewFill).
  MergeFillResult mergeFill(SourcePromoteGraph &G, Value *V,
                            IntegerFillType NewFill);

  // Check if this Fill is not PENDING or UNDEFINED
  bool isResolvedFill(IntegerFillType Fill);

  // Check if an ExtLoad can be free
  bool isExtLoadFree(const LoadInst *Load, Type *ExtTy, IntegerFillType ExtFill,
                     const DataLayout &DL) const;

  // Wide graph functions use when extended bits are used downstream
  SourcePromoteNodeKind getSupportedSourcePromoteKind(Instruction *I);

  // Try to build the promote graph around ext, this allows us to possibly
  // drop the extension if are successful
  bool buildSourcePromoteGraph(CastInst *Ext, SourcePromoteGraph &G);

  // Choose the root fill using extension facts, users, and target costs.
  IntegerFillType selectBestFill(CastInst *Ext);

  // Check if it's profitable to perform the promotion.
  SourcePromoteProfitDecision
  getSourcePromoteProfitDecision(const SourcePromoteGraph &G,
                                 const PromoteConstraintSolver &Solver);

  // Get the profit from the possible WideGraph promotion
  WideProfit getWideGraphProf(const SourcePromoteGraph &G,
                              const PromoteConstraintSolver &Solver);

  // Try to build the graph to be promoted from the Value Source.
  bool tryToBuildSourcePromoteGraphFromValue(Value *Source,
                                             SourcePromoteGraph &G);
  // Helper functions to build the source promote graph.
  // Widening all the relevant instructions to the destination width
  // and updating all the uses.
  bool tryToBuildSourcePromoteGraphFromProducers(CastInst *Ext,
                                                 SourcePromoteGraph &G);
  // For Instruction I, try to add users of I into the worklist
  // to build the source promote graph.
  bool
  tryToBuildSourcePromoteGraphUsers(Instruction *I,
                                    SmallVectorImpl<Instruction *> &Worklist,
                                    SourcePromoteGraph &G);

  // Try to add the Instruction I into the graph
  // We need to be sure that I can be promoted
  // to the G.DstWidth with a fillType of I being ResultFill.
  bool tryToAddSourcePromoteNode(Instruction *I, SourcePromoteGraph &G,
                                 IntegerFillType ResultFill);
  // Try to add a trunc repair if we cannot add this user to the
  // promoted graph.
  bool tryToAddSourcePromoteBoundary(Use &U, SourcePromoteGraph &G);

  // Check if can we add this User to the Worklist.
  UserStrategy getSourcePromoteUserStrategy(Instruction *VUser,
                                            SourcePromoteGraph &G);

  // Return the number of inserted extensions on regular and icmp instructions.
  SourcePromoteNewlyExtsInfo
  getSourcePromoteNewlyExtsInfo(const SourcePromoteGraph &G,
                                const PromoteConstraintSolver &Solver);

  // Create the source promotion plan
  ExtRewritePlan makeSourcePromotePlan(SourcePromoteGraph &G,
                                       PromoteConstraintSolver &Solver);

  // Build an ExtREwritePlan from a SourcePromoteGraph.
  std::optional<ExtRewritePlan> buildSequencePlan(SourcePromoteGraph &PromG);
};

bool ExtRewritePlanner::isKnownSignExtended(Value *V,
                                            unsigned NarrowWidth) const {
  KnownBits Known;
  WiaInfo.GetKnownBitsCached(V, Known);
  unsigned Width = Known.getBitWidth();
  if (NarrowWidth >= Width)
    return true;
  if (NarrowWidth == 0)
    return false;
  // if the minimum sign bits can cover the upper bits we are done.
  if (Known.countMinSignBits() >= Width - NarrowWidth + 1)
    return true;

  return false;
}

bool ExtRewritePlanner::isKnownZeroAbove(Value *V, unsigned NarrowWidth) const {

  KnownBits Known;
  WiaInfo.GetKnownBitsCached(V, Known);
  unsigned Width = Known.getBitWidth();
  APInt RequiredZeros = APInt::getBitsSet(Width, NarrowWidth, Width);
  return (RequiredZeros & ~Known.Zero).isZero();
}

SourcePromoteNodeKind
ExtRewritePlanner::getSupportedSourcePromoteKind(Instruction *I) {
  Type *Ty = I->getType();
  if (I->getOpcode() == Instruction::ICmp)
    return SourcePromoteNodeKind::Compare;

  if (!isSupportedScalarIntType(Ty))
    return SourcePromoteNodeKind::Unsupported;

  switch (I->getOpcode()) {
  case Instruction::Add:
  case Instruction::Sub:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
  case Instruction::PHI:
    return SourcePromoteNodeKind::NormalOp;
  case Instruction::Select:
    if (isSupportedScalarIntType(I->getOperand(1)->getType()))
      return SourcePromoteNodeKind::NormalOp;
    return SourcePromoteNodeKind::Unsupported;
  case Instruction::Trunc:
    return SourcePromoteNodeKind::ReplaceWithOperand;
  }
  return SourcePromoteNodeKind::Unsupported;
}

bool ExtRewritePlanner::isResolvedFill(IntegerFillType Fill) {
  return Fill == SIGN || Fill == ZEROS || Fill == ANYTHING;
}

bool ExtRewritePlanner::chooseOpsFills(
    Instruction *I, IntegerFillType Fill,
    SmallVectorImpl<IntegerFillType> &OpFills) {
  if (isa<PHINode>(I)) {
    OpFills.assign(I->getNumOperands(), Fill);
    return true;
  }

  auto Key = std::make_pair(I, Fill);
  auto It = SharedLegalTuples.find(Key);

  if (It == SharedLegalTuples.end()) {
    SmallVector<FillTuple, 4> Tuples;
    bool Valid = WiaInfo.ChooseOpsFills(I, Fill, OpFills, &Tuples);
    if ((Valid && !Tuples.empty()) ||
        (!Valid && (I->getOpcode() != Instruction::Shl || Fill != ZEROS)))
      SharedLegalTuples.try_emplace(Key, std::move(Tuples));
    return Valid;
  }

  const auto &Tuples = It->second;
  if (Tuples.empty())
    return false;

  OpFills.assign(I->getNumOperands(), ANYTHING);
  if (Tuples.size() == 1) {
    const auto &[L, R, Produced] = Tuples.front();
    assignOpFills(I, L, R, OpFills);
  } else {
    assignOpFills(I, PENDING, PENDING, OpFills);
  }
  return true;
}

MergeFillResult ExtRewritePlanner::mergeFill(SourcePromoteGraph &G, Value *V,
                                             IntegerFillType NewFill) {

  if (NewFill == UNDEFINED)
    return MergeFillResult::Conflict;

  if (NewFill == ANYTHING)
    return MergeFillResult::Unchanged;

  auto It = G.States.try_emplace(V).first;
  if (It->second.Required == UNDEFINED) {
    It->second.Required = NewFill;
    return MergeFillResult::Changed;
  }
  auto OldFill = It->second.Required;
  IntegerFillType Merged = mergeValueFills(V, OldFill, NewFill, WiaInfo);
  if (Merged == UNDEFINED)
    return MergeFillResult::Conflict;

  if (Merged == OldFill)
    return MergeFillResult::Unchanged;

  It->second.Required = Merged;
  return MergeFillResult::Changed;
}

/// Return true if \p Load and \p ExtTy can form an ExtLoad.
/// using extension type \p ExtFill.
/// For example, in AArch64
///   %L = load i8, i8* %ptr
///   %E = zext i8 %L to i32
/// can be lowered into one load instruction
///   ldrb w0, [x0]
bool ExtRewritePlanner::isExtLoadFree(const LoadInst *Load, Type *ExtTy,
                                      IntegerFillType ExtFill,
                                      const DataLayout &DL) const {

  EVT VT = TLI->getValueType(DL, ExtTy);
  EVT LoadVT = TLI->getValueType(DL, Load->getType());

  // If the load has other users and the truncate is not free, the ext
  // probably isn't free.
  if (!Load->hasOneUse() &&
      (TLI->isTypeLegal(LoadVT) || !TLI->isTypeLegal(VT)) &&
      !TLI->isTruncateFree(ExtTy, Load->getType()))
    return false;

  // Check whether the target supports casts folded into loads.
  unsigned LType;
  if (ExtFill == ZEROS || ExtFill == ANYTHING)
    LType = ISD::ZEXTLOAD;
  else if (ExtFill == SIGN) {
    LType = ISD::SEXTLOAD;
  }

  return TLI->isLoadLegal(VT, LoadVT, Load->getAlign(),
                          Load->getPointerAddressSpace(), LType, false);
}

bool ExtRewritePlanner::tryToAddSourcePromoteNode(Instruction *I,
                                                  SourcePromoteGraph &G,
                                                  IntegerFillType ResultFill) {
  IntegerFillType RequiredFill = ResultFill;
  unsigned RequiredWidth = G.DstWidth;

  unsigned Limit = MaxGraphNodes;
  if (G.Nodes.size() >= Limit) {
    return false;
  }

  if (auto *ExtNode = dyn_cast<CastInst>(I);
      ExtNode && (isa<ZExtInst>(ExtNode) || isa<SExtInst>(ExtNode))) {
    if (!isSupportedScalarIntType(ExtNode->getSrcTy()) ||
        !isSupportedScalarIntType(ExtNode->getDestTy())) {
      return false;
    }

    auto ExtDstWidth = ExtNode->getDestTy()->getScalarSizeInBits();
    if (ExtDstWidth > RequiredWidth) {
      return false;
    }

    // A ZExt result is no negative, so sext or zext is fine here.
    IntegerFillType OperandFill = isa<ZExtInst>(ExtNode) ? ZEROS : SIGN;
    bool IsMatchingResultFill = ResultFill == ANYTHING ||
                                ResultFill == OperandFill ||
                                (ResultFill == SIGN && isa<ZExtInst>(ExtNode));

    if (!IsMatchingResultFill) {
      return false;
    }

    if (ExtDstWidth == RequiredWidth) {
      G.WideLeaves.insert(I);
      return true;
    }
    Value *Op = ExtNode->getOperand(0);
    // If the Op isn't in the graph yet, try to extend it
    // if we decide to promote.
    bool IsSupportedOp =
        !isa<ConstantInt>(Op) && !isa<FreezeInst>(Op) && !isa<UndefValue>(Op);
    if (!G.containsNode(Op) && IsSupportedOp) {
      auto [It, Inserted] = G.ExternalOpsToExtend.try_emplace(Op, OperandFill);
      if (!Inserted && It->second != OperandFill)
        return false;
    }
    G.addNode(I);
    G.InstsToReplaceWithOperand.insert(ExtNode);
    return true;
  }

  unsigned int IWidth = I->getType()->getScalarSizeInBits();
  unsigned int OpWidth = IWidth;

  if (auto *ICmp = dyn_cast<ICmpInst>(I)) {
    auto Op0 = ICmp->getOperand(0);
    if (!isSupportedScalarIntType(Op0->getType()))
      return false;

    OpWidth = ICmp->getOperand(0)->getType()->getIntegerBitWidth();
  }

  if (OpWidth > G.DstWidth) {
    return false;
  }

  if (IWidth == G.DstWidth) {
    G.WideLeaves.insert(I);
    return true;
  }

  switch (getSupportedSourcePromoteKind(I)) {
  case SourcePromoteNodeKind::NormalOp:
  case SourcePromoteNodeKind::Compare: {
    // We let PromoteConstraintSolver check for those
    G.addNode(I);
    return true;
  }
  case SourcePromoteNodeKind::ReplaceWithOperand: {
    auto *Trunc = dyn_cast<TruncInst>(I);
    if (!Trunc) {
      // same region can be planned twice, check for any changes here
      return false;
    }
    Value *Op = Trunc->getOperand(0);
    if (!Op->getType()->isIntegerTy()) {
      break;
    }

    if (!isSupportedScalarIntType(Trunc->getType()) ||
        !isSupportedScalarIntType(Op->getType()) ||
        !isSupportedScalarIntType(Type::getIntNTy(Ctx, G.DstWidth))) {
      return false;
    }

    unsigned OpWidth = Op->getType()->getScalarSizeInBits();
    unsigned TruncatedWidth = Trunc->getType()->getScalarSizeInBits();

    if (OpWidth != RequiredWidth) {
      break;
    }

    if (RequiredFill == PENDING) {
      // Let nodes enter the graph, in promoteConstraintSolver
      // we can check for legality, here it's very complex to check.
      G.addNode(I);
      G.InstsToReplaceWithOperand.insert(Trunc);
      return true;
    }

    bool CanReplaceWithOp = false;
    if (RequiredFill == ZEROS)
      CanReplaceWithOp =
          Trunc->hasNoUnsignedWrap() || isKnownZeroAbove(Op, TruncatedWidth);
    else if (RequiredFill == SIGN)
      CanReplaceWithOp =
          Trunc->hasNoSignedWrap() || isKnownSignExtended(Op, TruncatedWidth);

    if (!CanReplaceWithOp) {
      return false;
    }
    G.addNode(I);
    G.InstsToReplaceWithOperand.insert(Trunc);
    return true;
  }
  case SourcePromoteNodeKind::Unsupported: {
    // TODO: add support for other opcodes

    return false;
  }
  }
  return false;
}

UserStrategy
ExtRewritePlanner::getSourcePromoteUserStrategy(Instruction *VUser,
                                                SourcePromoteGraph &G) {
  if (G.containsNode(VUser)) {
    return UserStrategy::AcceptNoPush;
  }
  if (VUser == G.Ext) {
    return UserStrategy::AcceptNoPush;
  }

  if (auto *TI = dyn_cast<TruncInst>(VUser)) {
    Type *SrcTy = TI->getSrcTy();
    if (isSupportedScalarIntType(SrcTy) &&
        SrcTy->getScalarSizeInBits() < G.DstWidth)
      return UserStrategy::Reject;
  }

  if (isa<PHINode>(VUser))
    return UserStrategy::AcceptAndPush;

  if (auto *UserI = dyn_cast<Instruction>(VUser)) {
    switch (getSupportedSourcePromoteKind(UserI)) {
    case SourcePromoteNodeKind::NormalOp:
    case SourcePromoteNodeKind::Compare:
      return UserStrategy::AcceptAndPush;
    default:
      break;
    }
  }
  // can't promote stores, maybe we can truncate.
  if (isa<StoreInst>(VUser) || isa<GetElementPtrInst>(VUser) ||
      isa<CallInst>(VUser)) {
    return UserStrategy::Reject;
  }

  auto *SourceBO = dyn_cast<BinaryOperator>(G.Source);
  bool IsBitwiseSource = SourceBO && SourceBO->isBitwiseLogicOp();

  if (auto *TI = dyn_cast<TruncInst>(VUser);
      TI && !IsBitwiseSource &&
      TI->getType()->getScalarSizeInBits() != G.DstWidth &&
      TI->getSrcTy()->getScalarSizeInBits() > G.DstWidth)
    return UserStrategy::Reject;

  if (auto *Ext = dyn_cast<CastInst>(VUser);
      Ext && isa<SExtInst, ZExtInst>(Ext)) {
    unsigned ExtWidth = Ext->getDestTy()->getScalarSizeInBits();
    // Such a cast is rejected by node admission,
    // so reject it early here.
    if (ExtWidth > G.DstWidth)
      return UserStrategy::Reject;

    if (!isSupportedScalarIntType(Ext->getDestTy()))
      return UserStrategy::Reject;

    if (!IsBitwiseSource && ExtWidth < G.DstWidth &&
        Ext->getOperand(0) == G.Source) {
      Value *Op = Ext->getOperand(0);
      IntegerFillType OperandFill = isa<ZExtInst>(Ext) ? ZEROS : SIGN;
      IntegerFillType Required =
          G.getRequiredFill(Op, ANYTHING); // if we cannot prove compatibility
                                           // with this cast we reject it,
      // it might be handled as a boundary.
      if (mergeValueFills(Op, Required, OperandFill, WiaInfo) == UNDEFINED)
        return UserStrategy::Reject;
    }
  }

  // An unsupported user cannot enter the graph unless it can be kept narrow
  // for a bitwise source, admitted as a cast, or reused as a wide leaf.
  if (auto *UserI = dyn_cast<Instruction>(VUser)) {
    if (!isa<CastInst>(UserI) &&
        UserI->getType()->getScalarSizeInBits() != G.DstWidth &&
        !IsBitwiseSource)
      return UserStrategy::Reject;
  }

  if (isa<CastInst>(VUser) &&
      VUser->getType()->getScalarSizeInBits() > G.DstWidth)
    return UserStrategy::Reject;

  auto DstWidth = G.DstWidth;

  // We start with ANYTHING here.
  // Record it as weak requirement because we found a suitable DstWidth
  // If later someone wants different FillType from VUser it will be
  // become verified by the Constraint Solver.
  if (WiaInfo.HasAppropriateSolution(VUser, DstWidth, ANYTHING)) {
    return UserStrategy::AcceptAndPush;
  }
  return UserStrategy::Reject;
}

bool ExtRewritePlanner::tryToAddSourcePromoteBoundary(Use &U,
                                                      SourcePromoteGraph &G) {
  auto *UI = dyn_cast<Instruction>(U.getUser());
  if (!UI)
    return false;

  Type *UTy = U.get()->getType();
  if (!isSupportedScalarIntType(UTy))
    return false;

  // Only insert a boundary repair
  // when the oldTy is narrower than the promoted width.
  if (UTy->getScalarSizeInBits() >= G.DstWidth)
    return false;

  auto AddBoundaryRepair = [&]() {
    // look if we already have this repair
    for (const BoundaryRewrite &R : G.BoundaryRewrites)
      if (R.ExtUse == &U)
        return true;

    BoundaryRewrite Rewrite;
    Rewrite.ExtUse = &U;
    Rewrite.User = UI;
    Rewrite.Kind = RepairNarrowValue;
    Rewrite.ResultTy = UTy;
    Rewrite.OriginalValue = U.get();
    G.BoundaryRewrites.push_back(Rewrite);

    return true;
  };

  if (isa<TruncInst>(UI))
    return U.getOperandNo() == 0 && AddBoundaryRepair();

  // Instead of rejecting the whole graph,
  // try to accept casts as boundaries if they have a DestTy different
  // than the updated graph width.
  if (isExtOpcode(UI) &&
      cast<CastInst>(UI)->getDestTy()->getScalarSizeInBits() != G.DstWidth)
    return AddBoundaryRepair();

  // Do not steal uses that the graph can remove or promote.
  switch (getSupportedSourcePromoteKind(UI)) {
  case SourcePromoteNodeKind::NormalOp:
  case SourcePromoteNodeKind::Compare:
  case SourcePromoteNodeKind::ReplaceWithOperand:
    return false;
  case SourcePromoteNodeKind::Unsupported:
    break;
  }

  if (isa<StoreInst>(UI))
    return U.getOperandNo() == 0 && AddBoundaryRepair();

  if (isa<ReturnInst>(UI))
    return AddBoundaryRepair();

  if (auto *Cb = dyn_cast<CallBase>(UI)) {
    if (!isa<CallInst>(Cb))
      return false;
    if (Cb->isCallee(&U) || U.getOperandNo() >= Cb->arg_size())
      return false;
    if (Cb->isInlineAsm())
      return false;
    if (auto *CI = dyn_cast<CallInst>(Cb)) {
      if (CI->isMustTailCall())
        return false;
    }
    return AddBoundaryRepair();
  }
  return false;
}

bool ExtRewritePlanner::tryToBuildSourcePromoteGraphUsers(
    Instruction *I, SmallVectorImpl<Instruction *> &Worklist,
    SourcePromoteGraph &G) {
  if (isa<ICmpInst>(I))
    return true;

  for (Use &U : I->uses()) {
    Instruction *VUser = cast<Instruction>(U.getUser());

    if (isa<SelectInst>(VUser) && U.getOperandNo() == 0)
      return false;

    if (auto *CI = dyn_cast<CastInst>(VUser)) {
      if (CI != G.Ext && (isa<ZExtInst>(CI) || isa<SExtInst>(CI)) &&
          CI->getDestTy()->isIntegerTy(G.DstWidth)) {
        G.ExtsToReplaceWithOperand.insert(CI);
        continue;
      }
    }

    UserStrategy Strategy = getSourcePromoteUserStrategy(VUser, G);
    if (Strategy == UserStrategy::Reject && tryToAddSourcePromoteBoundary(U, G))
      continue;

    switch (Strategy) {
    case UserStrategy::Reject: {
      return false;
    }
    case UserStrategy::AcceptAndPush: {
      Worklist.push_back(VUser);
      break;
    }
    case UserStrategy::AcceptNoPush:
      continue;
    }
  }
  return true;
}

// Check if we can widen Use U.
static bool isWidenedOp(const Use &U) {
  const auto *I = cast<Instruction>(U.getUser());

  if (isa<SelectInst>(I))
    return U.getOperandNo() != 0;

  return true;
}

bool ExtRewritePlanner::tryToBuildSourcePromoteGraphFromValue(
    Value *Source, SourcePromoteGraph &G) {
  G.Source = Source;

  auto *SourceI = dyn_cast<Instruction>(Source);
  if (!SourceI) {
    return false;
  }

  SmallVector<Instruction *, 128> Worklist{SourceI};
  G.setRequiredFill(Source, G.Fill);

  bool AllNodesBitwise = llvm::all_of(G.Nodes, [](const auto &Node) {
    auto *BO = dyn_cast<BinaryOperator>(Node.first);
    return BO && BO->isBitwiseLogicOp();
  });

  while (!Worklist.empty()) {
    Instruction *V = Worklist.pop_back_val();
    Instruction *VI = V;

    if (!VI) {
      // constants and args can be extended to Wide Width.
      G.ExternalLeaves.insert(V);
      continue;
    }

    auto StateIt = G.States.find(V);
    unsigned CurrentNodeId =
        StateIt == G.States.end() ? 0 : StateIt->second.NodeId;
    bool InGraph = CurrentNodeId != 0;
    IntegerFillType ResultFill =
        StateIt != G.States.end() && StateIt->second.Required != UNDEFINED
            ? StateIt->second.Required
        : V == G.Source ? G.Fill
                        : ANYTHING;
    // Don't try to recompute something with the same ResultFill
    // If have already recomputed it.
    if (InGraph && StateIt->second.CompletedOperands &&
        StateIt->second.LastProcessedFill == ResultFill)
      continue;

    SmallVector<IntegerFillType, 4> OpNeededFills;
    bool HaveOpFills = false;
    if (!InGraph) {
      auto *SrcBO = dyn_cast<BinaryOperator>(G.Source);
      // If this operation cannot be widened, keep it narrow
      // and extends its result for the promote bitwise users instead.
      bool IsBitwiseG = SrcBO && SrcBO->isBitwiseLogicOp() && AllNodesBitwise;
      // Allow ops to remain narrow if they are inside the graph.
      auto CanKeepNarrowOp = [&] {
        return !isa<FreezeInst, CastInst, LoadInst>(VI) &&
               llvm::none_of(VI->operands(),
                             [&](Value *Op) { return G.containsNode(Op); });
      };

      if (isSupportedScalarIntType(VI->getType()) && VI != G.Source &&
          !isa<PHINode>(VI) &&
          VI->getType()->getScalarSizeInBits() < G.DstWidth &&
          (ResultFill == SIGN || ResultFill == ZEROS) &&
          (IsBitwiseG || CanKeepNarrowOp())) {
        if (!chooseOpsFills(VI, ResultFill, OpNeededFills)) {
          // Preserve narrow computation and extend the result.
          G.ExternalOpsToExtend[VI] = ResultFill;
          continue;
        }
        HaveOpFills = true;
      }

      if (auto *LI = dyn_cast<LoadInst>(VI)) {
        Type *LoadTy = LI->getType();
        if (!isSupportedScalarIntType(LoadTy)) {
          return false;
        }

        auto *ExtTy = Type::getIntNTy(Ctx, G.DstWidth);
        unsigned LoadWidth = LoadTy->getScalarSizeInBits();
        // If this load can be extended and it's not already extended, try to
        // extend it later.
        if (LoadWidth < G.DstWidth && isResolvedFill(ResultFill) &&
            isExtLoadFree(LI, ExtTy, ResultFill, *DL)) {
          G.LoadsToExtend[LI] = ResultFill;
          continue;
        }
        if (LoadWidth == G.DstWidth)
          continue;
      }
      if (!tryToAddSourcePromoteNode(VI, G, ResultFill)) {
        if (auto *LI = dyn_cast<LoadInst>(VI);
            LI && VI != G.Source && isSupportedScalarIntType(LI->getType()) &&
            LI->getType()->getScalarSizeInBits() < G.DstWidth &&
            (ResultFill == SIGN || ResultFill == ZEROS)) {
          // Keep the load narrow and try to extend it,
          // rather than to reject the whole graph.
          // This may be more profitable down the line.
          G.ExternalOpsToExtend[LI] = ResultFill;
          continue;
        }
        return false;
      }

      if (G.WideLeaves.contains(VI))
        continue;

      if (AllNodesBitwise) {
        auto *BO = dyn_cast<BinaryOperator>(VI);
        AllNodesBitwise = BO && BO->isBitwiseLogicOp();
      }
    }

    if (!InGraph && !tryToBuildSourcePromoteGraphUsers(VI, Worklist, G))
      return false;

    // No need to check VIs operands, as this is the wide replacement.
    if (G.InstsToReplaceWithOperand.contains(VI) && ResultFill != PENDING)
      continue;

    // Prune early, avoid unfavorable graphs
    bool FillTuple =
        HaveOpFills || chooseOpsFills(VI, ResultFill, OpNeededFills);
    HaveOpFills |= FillTuple;

    if (!FillTuple) {
      return false;
    }

    for (auto [OpIdx, OpUse] : llvm::enumerate(VI->operands())) {
      Value *Producer = OpUse.get();
      if (!isWidenedOp(OpUse))
        continue;

      if (isa<ConstantInt>(Producer))
        continue;

      IntegerFillType NeededOpFill = OpNeededFills[OpIdx];
      // if it's needed, change PENDING to ANYTHING here
      // Otherwise we might reject a legal graph
      // The PromoteConstraintSolver checks the ANYTHING
      // if it has specific fill requirements and whether
      // we can assign those.
      IntegerFillType GraphOpFill =
          NeededOpFill == PENDING ? ANYTHING : NeededOpFill;

      if (auto *LI = dyn_cast<LoadInst>(Producer)) {

        Type *LoadTy = LI->getType();
        if (!isSupportedScalarIntType(LoadTy)) {
          return false;
        }

        unsigned LoadWidth = LoadTy->getScalarSizeInBits();

        if (LoadWidth < G.DstWidth &&
            (isResolvedFill(NeededOpFill) || NeededOpFill == PENDING)) {
          auto It = G.LoadsToExtend.find(LI);
          auto *ExtTy = Type::getIntNTy(Ctx, G.DstWidth);
          if (It != G.LoadsToExtend.end()) {
            IntegerFillType MergedFill =
                mergeValueFills(LI, It->second, NeededOpFill, WiaInfo);
            if (MergedFill == UNDEFINED) {

              return false;
            }
            It->second = MergedFill;
            continue;
          }

          if (NeededOpFill == PENDING) {
            G.LoadsToExtend[LI] = PENDING;
            continue;
          }
          if (isExtLoadFree(LI, ExtTy, NeededOpFill, *DL)) {
            G.LoadsToExtend[LI] = NeededOpFill;
            continue;
          }
        }
      }

      // Prune early, if I have seen this user again and we cannot
      // match the fillTypes
      MergeFillResult Res = mergeFill(G, Producer, GraphOpFill);
      if (Res == MergeFillResult::Conflict) {

        return false;
      }

      if (auto *ProducerI = dyn_cast<Instruction>(Producer)) {
        if ((!G.containsNode(ProducerI) && !G.WideLeaves.contains(ProducerI)) ||
            Res == MergeFillResult::Changed) {
          Worklist.push_back(ProducerI);
        }
      } else {
        // record external/leaf
        G.ExternalLeaves.insert(Producer);
      }
    }
    // Save the state so we don't need to visit VI again.
    auto &ProcessedState = G.States[VI];
    ProcessedState.LastProcessedFill = ResultFill;
    ProcessedState.CompletedOperands = true;
  }

  for (Value *Leaf : G.ExternalLeaves) {
    IntegerFillType Required = G.getRequiredFill(Leaf);
    if (auto *Arg = dyn_cast<Argument>(Leaf);
        Arg && isSupportedScalarIntType(Leaf->getType()) &&
        Leaf->getType()->getScalarSizeInBits() < G.DstWidth &&
        (Required == SIGN || Required == ZEROS)) {
      // Extend the arg, this may be cheaper.
      G.ExternalOpsToExtend[Leaf] = Required;
      continue;
    }

    if (!isa<ConstantInt>(Leaf)) {
      return false;
    }
  }
  // If it's decided to keep a trunc narrow,
  // do not try to remove it later on.
  for (const BoundaryRewrite &Rewrite : G.BoundaryRewrites) {
    if (Rewrite.Kind == RepairNarrowValue && G.containsNode(Rewrite.User)) {
      return false;
    }
  }
  // Do not make an external op in one case
  // A promoted node in another traversal.
  for (const auto &[V, _] : G.ExternalOpsToExtend) {
    if (G.containsNode(V))
      return false;
  }

  auto IsUserRewritten = [&](Use &U) {
    auto *UI = dyn_cast<Instruction>(U.getUser());
    if (!UI)
      return false;

    if (UI == G.Ext || G.ExtsToReplaceWithOperand.contains(UI))
      return true;

    if (G.containsNode(UI) && !G.WideLeaves.contains(UI))
      return true;

    for (const BoundaryRewrite &Rewrite : G.BoundaryRewrites)
      if (Rewrite.ExtUse == &U)
        return true;

    return false;
  };

  for (Instruction *I : G.InstsToReplaceWithOperand) {
    bool CanRemoveInst = true;
    // An intruction can be removed if we handle all of it's uses
    // otherwise prevent removal.
    for (Use &U : I->uses()) {
      if (!IsUserRewritten(U)) {
        CanRemoveInst = false;
        break;
      }
    }
    // Nested zext/sext is a must remove rewrite: all uses of the cast
    // must be rewritten by this graph.
    // If any outside user remains, keeping the old extension,
    // requires extra boundary repair, for now
    // only truncs keep the relaxed behavior.
    if (!CanRemoveInst) {
      if (isa<SExtInst>(I) || isa<ZExtInst>(I)) {
        return false;
      }
      continue;
    }
    G.InstsToRemove.push_back(I);
  }
  // if we managed to build the wide graph,
  // we can safely remove the extension.
  if (G.Ext)
    G.InstsToRemove.push_back(G.Ext);
  return true;
}

bool ExtRewritePlanner::tryToBuildSourcePromoteGraphFromProducers(
    CastInst *Ext, SourcePromoteGraph &G) {
  return tryToBuildSourcePromoteGraphFromValue(Ext->getOperand(0), G);
}

IntegerFillType ExtRewritePlanner::selectBestFill(CastInst *Ext) {
  IntegerFillType SelectedFill = UNDEFINED;

  SelectedFill = Ext->getOpcode() == Instruction::SExt ? SIGN : ZEROS;
  return SelectedFill;
}

bool ExtRewritePlanner::buildSourcePromoteGraph(CastInst *Ext,
                                                SourcePromoteGraph &G) {
  if (isa<ICmpInst>(Ext->getOperand(0)))
    return false;

  // Currently, only power of 2 types up to 64 bits are supported.
  if (!isSupportedScalarIntType(Ext->getSrcTy()) ||
      !isSupportedScalarIntType(Ext->getDestTy())) {
    return false;
  }

  auto SrcWidth = Ext->getSrcTy()->getScalarSizeInBits();
  auto DstWidth = Ext->getDestTy()->getScalarSizeInBits();
  G.Ext = Ext;
  G.SrcWidth = SrcWidth;
  G.DstWidth = DstWidth;

  G.Fill = selectBestFill(Ext);

  // No reason to build a graph with a Load with same Cast Fill.
  if (isa<LoadInst>(Ext->getOperand(0)) &&
      G.Fill == (isa<SExtInst>(Ext) ? SIGN : ZEROS))
    return false;

  if (tryToBuildSourcePromoteGraphFromProducers(Ext, G))
    return true;

  return false;
}

/// @brief
/// Try to prove that the graph G, is legal and we can actually perform
/// the promotion. If we find a PENDING filltype, this means we were unable
/// to select a suitable fillType because we had more than one choice.
/// We solve this by using an UndoLog and when we try a new choice of
/// that fillType we take a checkpoint or snapshot, so we can go back at it if
/// we didn't manage to prove legality.
class PromoteConstraintSolver {
public:
  enum class FillChoice { Concrete, MultipleChoices, Invalid };

  PromoteConstraintSolver(
      const SourcePromoteGraph &G, const WIAInfo &WiaInfo, const DataLayout &DL,
      LLVMContext &Ctx,
      function_ref<bool(Value *, unsigned)> IsKnownSignExtended,
      WIATuplesMap &SharedTuples)
      : G(G), WiaInfo(WiaInfo), DL(DL), Ctx(Ctx),
        IsKnownSignExtended(IsKnownSignExtended), LegalTuples(SharedTuples) {}
  // Solve the graph, try to prove it's legal to promote
  bool solve();

  // Try to get matching Operand fillTypes of I with a result fillType given as
  // ResultFill.
  FillChoice chooseOpsFills(Instruction *I, IntegerFillType ResultFill,
                            SmallVectorImpl<IntegerFillType> &OpsFills) const;

  // Transfer the final solution after all solver queries are complete.
  void moveSolutionTo(ExtRewritePlan &Plan) {
    Plan.RequiredFill = std::move(RequiredFill);
    Plan.RequiredOperandFill = std::move(RequiredOperandFill);
    Plan.LoadsToExtend = std::move(LoadsToExtend);
  }

  // Those populate maps that are needed by the Rebuilder when the widening
  // is happening.
  const DenseMap<Value *, IntegerFillType> &getRequiredFill() const;
  const DenseMap<const Use *, IntegerFillType> &getRequiredOperandFill() const;

  const DenseMap<Value *, IntegerFillType> &getLoadsToExtend() const;
  const DenseMap<Value *, IntegerFillType> &getExternalOpsToExtend() const;

private:
  const SourcePromoteGraph &G;

  const WIAInfo &WiaInfo;
  const DataLayout &DL;
  LLVMContext &Ctx;

  function_ref<bool(Value *, unsigned)> IsKnownSignExtended;
  using TupleKey = std::pair<Instruction *, IntegerFillType>;
  WIATuplesMap &LegalTuples;
  // The promote state is of type (width, FillType)
  struct PromoteState {
    unsigned Width;
    IntegerFillType Fill;
  };

  // What FillType each value requires.
  DenseMap<Value *, IntegerFillType> RequiredFill;
  DenseMap<const Use *, IntegerFillType> RequiredOperandFill;

  // Store instructions that will need extensions in the rebuilder phase.
  DenseMap<Value *, IntegerFillType> LoadsToExtend;

  // Try to find the fillType requirements for the given expression
  bool computeFillRequirements();

  static constexpr unsigned MaxPendingResolveDepth = 3;
  static constexpr unsigned MaxPendingResolveAttempts = 2;

  // Explore alternative fill tuples within depth and attempts limits.
  // If have more than one legal fill tuple, this can be useful.
  // Because we don't know when we build the graph what to choose.
  bool propagateFillRequirements(
      DenseMap<Value *, IntegerFillType> &ReqFill,
      DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
      SmallSetVector<Value *, 32> &Worklist, unsigned Depth,
      unsigned &Attempts) const;

  enum class PropagationStatus { Done, Conflict, Continue };

  // Used as a return value in the function
  // propagateUntil.
  struct PropagationResult {
    PropagationStatus Status;
    Instruction *I = nullptr;
    IntegerFillType Fill = UNDEFINED;
  };

  // The Undo log is needed when we are trying
  // to use a particular fillType on an expression
  // but that doesn't work anymore and we might have
  // more choices, so we need to go back.
  template <typename T> struct UndoLog {

    struct FillEntry {
      FillEntry(DenseMap<T, IntegerFillType> *Map, T Key,
                IntegerFillType OldFill, bool HadEntry)
          : Map(Map), Key(Key), OldFill(OldFill), Exists(HadEntry) {}

      DenseMap<T, IntegerFillType> *Map;
      T Key;
      IntegerFillType OldFill;
      bool Exists;
    };

    SmallVector<FillEntry, 32> FillEntries;
    bool Recording = false;

    size_t snapshot() {
      Recording = true;
      return FillEntries.size();
    }

    void set(DenseMap<T, IntegerFillType> &FillMap, T Key,
             IntegerFillType NewFill) {
      auto [It, Inserted] = FillMap.try_emplace(Key, NewFill);
      if (!Inserted && It->second == NewFill)
        return;

      recordOldState(FillMap, Key, Inserted ? UNDEFINED : It->second,
                     !Inserted);

      if (!Inserted)
        It->second = NewFill;
    }

    void rollback(size_t Snapshot) {
      assert(Snapshot <= FillEntries.size() && "Invalid undo checkpoint");

      while (FillEntries.size() > Snapshot) {
        auto FillEntry = FillEntries.pop_back_val();
        if (FillEntry.Exists)
          (*FillEntry.Map)[FillEntry.Key] = FillEntry.OldFill;
        else
          FillEntry.Map->erase(FillEntry.Key);
      }
    }

    void recordOldState(DenseMap<T, IntegerFillType> &FillMap, T Key,
                        IntegerFillType OldFill, bool Exists) {
      if (Recording)
        FillEntries.emplace_back(&FillMap, Key, OldFill, Exists);
    }
  };

  // Assume with PENDING that we have a matching Fill but
  // but don't know exactly what, use a Pending decision
  // to help examine things further with a FillType
  // and a restore method if things don't work out.
  struct PendingDecision {
    Instruction *I = nullptr;
    IntegerFillType Fill = UNDEFINED;
    unsigned NextTuple = 0;

    size_t ValueCheckpoint;
    size_t OperandCheckpoint;
    SmallSetVector<Value *, 32> SavedWorklist;

    PendingDecision(Instruction *Inst, IntegerFillType ResultFill,
                    size_t ValueCP, size_t OperandCP,
                    const SmallSetVector<Value *, 32> &Worklist)
        : I(Inst), Fill(ResultFill), ValueCheckpoint(ValueCP),
          OperandCheckpoint(OperandCP), SavedWorklist(Worklist) {}
  };

  // Try to push fillTypes to the operands to see if we can find a legal
  // match for the whole expression.
  PropagationResult
  propagateUntil(DenseMap<Value *, IntegerFillType> &ReqFill,
                 DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
                 UndoLog<Value *> &ValueLog, UndoLog<const Use *> &OperandLog,
                 SmallSetVector<Value *, 32> &Worklist) const;

  // Apply fillTypes to the operands of I and return true if it's legal,
  // false otherwise.
  bool applyOpFills(Instruction *I, ArrayRef<IntegerFillType> OpFills,
                    DenseMap<Value *, IntegerFillType> &ReqFill,
                    DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
                    UndoLog<Value *> &ValueUndo,
                    UndoLog<const Use *> &OperandUndo,
                    SmallSetVector<Value *, 32> &Worklist) const;

  // Checks if we form Value V with a specific Width a suitable FillType Fill.
  bool isMatchingOp(Value *V, unsigned Width, IntegerFillType Fill) const;

  // Prefer Zeros and Sign over Anything
  bool stateSatisfies(PromoteState Actual, PromoteState Needed) const;

  // Check if we have the required Fill for Value
  MergeFillResult requireFill(DenseMap<Value *, IntegerFillType> &ReqFill,
                              Value *V, IntegerFillType Fill,
                              UndoLog<Value *> *ValueUndo = nullptr) const;
};

MergeFillResult PromoteConstraintSolver::requireFill(
    DenseMap<Value *, IntegerFillType> &ReqFill, Value *V, IntegerFillType Fill,
    UndoLog<Value *> *ValueUndo) const {

  assert(Fill != PENDING && "Pending is'not a suitable requirement");

  if (Fill == ANYTHING && &ReqFill == &RequiredFill && G.containsNode(V))
    return MergeFillResult::Unchanged;

  auto [It, Inserted] = ReqFill.try_emplace(V, Fill);
  if (Inserted) {
    if (ValueUndo)
      ValueUndo->recordOldState(ReqFill, V, UNDEFINED, false);
    return MergeFillResult::Changed;
  }

  IntegerFillType OldFill = It->second;
  // If we have already found a fill for V need to merge them together
  // to find a match
  IntegerFillType Merged = mergeValueFills(V, OldFill, Fill, WiaInfo);
  if (Merged == UNDEFINED)
    return MergeFillResult::Conflict;

  if (Merged == OldFill)
    return MergeFillResult::Unchanged;

  if (ValueUndo)
    ValueUndo->recordOldState(ReqFill, V, OldFill, true);

  It->second = Merged;
  return MergeFillResult::Changed;
}

bool PromoteConstraintSolver::stateSatisfies(PromoteState Actual,
                                             PromoteState Needed) const {
  if (Actual.Width != Needed.Width)
    return false;

  if (Actual.Fill == UNDEFINED || Needed.Fill == UNDEFINED ||
      Actual.Fill == PENDING || Needed.Fill == PENDING)
    return false;

  if (Needed.Fill == ANYTHING)
    return true;

  return Actual.Fill == Needed.Fill;
}

PromoteConstraintSolver::FillChoice PromoteConstraintSolver::chooseOpsFills(
    Instruction *I, IntegerFillType ResultFill,
    SmallVectorImpl<IntegerFillType> &OpsFills) const {

  // For PHis and Truncs we can return straight away.
  if (isa<PHINode, TruncInst>(I))
    return WiaInfo.ChooseOpsFills(I, ResultFill, OpsFills, nullptr)
               ? FillChoice::Concrete
               : FillChoice::Invalid;

  auto [It, Inserted] = LegalTuples.try_emplace(TupleKey{I, ResultFill});
  auto &Tuples = It->second;

  if (Inserted) {
    if (!WiaInfo.ChooseOpsFills(I, ResultFill, OpsFills, &Tuples)) {
      // Avoid repeated tuple generation on those.
      if (!I->isBinaryOp() || !I->getType()->isIntegerTy() || I->isShift() ||
          I->isIntDivRem())
        LegalTuples.erase(It);
      return FillChoice::Invalid;
    }

    // intrinsics can return concrete fills without generating tuples.
    if (Tuples.empty()) {
      LegalTuples.erase(It);
      return FillChoice::Concrete;
    }
  } else {
    if (Tuples.empty())
      return FillChoice::Invalid;

    if (Tuples.size() == 1) {
      const auto &[L, R, Produced] = Tuples.front();
      assignOpFills(I, L, R, OpsFills);
    }
  }

  if (Tuples.size() > 1) {
    bool HasNonConstraintTuple =
        llvm::any_of(Tuples, [](const FillTuple &Tuple) {
          return std::get<0>(Tuple) == ANYTHING &&
                 std::get<1>(Tuple) == ANYTHING;
        });

    if (HasNonConstraintTuple) {
      OpsFills.assign(I->getNumOperands(), ANYTHING);
      return FillChoice::Concrete;
    }
    OpsFills.clear();
    return FillChoice::MultipleChoices;
  }

  return FillChoice::Concrete;
}

const DenseMap<Value *, IntegerFillType> &
PromoteConstraintSolver::getRequiredFill() const {
  return RequiredFill;
}

const DenseMap<const Use *, IntegerFillType> &
PromoteConstraintSolver::getRequiredOperandFill() const {
  return RequiredOperandFill;
}

const DenseMap<Value *, IntegerFillType> &
PromoteConstraintSolver::getLoadsToExtend() const {
  return LoadsToExtend;
}

const DenseMap<Value *, IntegerFillType> &
PromoteConstraintSolver::getExternalOpsToExtend() const {
  return G.ExternalOpsToExtend;
}

bool PromoteConstraintSolver::applyOpFills(
    Instruction *I, ArrayRef<IntegerFillType> OpFills,
    DenseMap<Value *, IntegerFillType> &ReqFill,
    DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
    UndoLog<Value *> &ValueUndo, UndoLog<const Use *> &OperandUndo,
    SmallSetVector<Value *, 32> &Worklist) const {

  if (OpFills.size() != I->getNumOperands())
    return false;

  for (const auto &[OpIdx, U] : enumerate(I->operands())) {
    Value *Producer = U.get();

    if (!isWidenedOp(U))
      continue;

    IntegerFillType NeededFill = OpFills[OpIdx];
    // applyOpFills should only apply concrete requirements.
    if (NeededFill == UNDEFINED || NeededFill == PENDING)
      return false;

    // Constants are per use.
    // They don't necessarily share fill requirements
    // for every use even if it's the same constant value.
    if (isa<ConstantInt>(Producer)) {
      OperandUndo.set(ReqOperandFill, &U, NeededFill);
      continue;
    }

    bool IsGraphNode = G.containsNode(Producer);
    if (IsGraphNode && NeededFill == ANYTHING && &ReqFill == &RequiredFill)
      continue;

    if (!IsGraphNode && !G.LoadsToExtend.contains(Producer) &&
        !G.ExternalOpsToExtend.contains(Producer) &&
        !(Producer->getType()->isIntegerTy(G.DstWidth) &&
          WiaInfo.HasAppropriateSolution(Producer, G.DstWidth, NeededFill))) {
      return false;
    }

    MergeFillResult R = requireFill(ReqFill, Producer, NeededFill, &ValueUndo);
    if (R == MergeFillResult::Conflict) {
      return false;
    }

    if (R == MergeFillResult::Unchanged)
      continue;

    if (!IsGraphNode && isa<LoadInst>(Producer)) {
      auto It = G.LoadsToExtend.find(Producer);
      if (It != G.LoadsToExtend.end() &&
          (It->second == ANYTHING || It->second == PENDING))
        continue;
    }

    // We need to revisit if we have a change in the requireFill.
    if (auto *ProducerI = dyn_cast<Instruction>(Producer)) {
      if (R == MergeFillResult::Changed &&
          (G.containsNode(ProducerI) || isa<LoadInst>(ProducerI) ||
           G.InstsToReplaceWithOperand.contains(ProducerI)))
        Worklist.insert(ProducerI);
    }
  }
  return true;
}

PromoteConstraintSolver::PropagationResult
PromoteConstraintSolver::propagateUntil(
    DenseMap<Value *, IntegerFillType> &ReqFill,
    DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
    UndoLog<Value *> &ValueLog, UndoLog<const Use *> &OperandLog,
    SmallSetVector<Value *, 32> &Worklist) const {

  while (!Worklist.empty()) {
    Value *V = Worklist.pop_back_val();

    if (G.ExternalOpsToExtend.contains(V))
      continue;

    bool IsGraphNode = G.containsNode(V);
    if (!IsGraphNode && !G.LoadsToExtend.contains(V)) {
      IntegerFillType Needed = ReqFill.lookup_or(V, UNDEFINED);
      if (!isMatchingOp(V, G.DstWidth, Needed)) {
        return {PropagationStatus::Conflict};
      }
      continue;
    }

    auto *VI = dyn_cast<Instruction>(V);
    if (!VI)
      continue;

    auto LoadIt =
        isa<LoadInst>(VI) ? G.LoadsToExtend.find(VI) : G.LoadsToExtend.end();
    if (LoadIt != G.LoadsToExtend.end()) {
      IntegerFillType GraphLFill = LoadIt->second;
      // Try to find the match with the planned load ext
      // and the fill required by its users.
      auto ReqIt = ReqFill.find(VI);
      IntegerFillType RequiredFill =
          ReqIt == ReqFill.end() ? ANYTHING : ReqIt->second;

      // If we cannot find a fill for the load, just reject it.
      if (GraphLFill == UNDEFINED || RequiredFill == UNDEFINED ||
          RequiredFill == PENDING) {
        return {PropagationStatus::Conflict};
      }

      // GraphLFill and RequiredFill must agree
      IntegerFillType LoadFill =
          mergeValueFills(VI, GraphLFill, RequiredFill, WiaInfo);

      if (LoadFill == UNDEFINED) {
        return {PropagationStatus::Conflict};
      }

      if (LoadFill == PENDING) {
        if (RequiredFill != ANYTHING &&
            (RequiredFill != SIGN && RequiredFill != ZEROS)) {
          return {PropagationStatus::Conflict};
        }
        LoadFill = RequiredFill;
      }
      continue;
    }

    auto ReqIt = ReqFill.find(V);
    if (ReqIt == ReqFill.end() && !IsGraphNode) {
      return {PropagationStatus::Conflict};
    }
    IntegerFillType ResultFill =
        ReqIt == ReqFill.end() ? ANYTHING : ReqIt->second;
    // The Cast will be removed, so it's operand must supply
    // the required fill.
    if (isa<CastInst>(VI) && G.InstsToReplaceWithOperand.contains(VI)) {
      Value *Op0 = VI->getOperand(0);
      IntegerFillType OpFill = ResultFill;
      if (isa<ZExtInst>(VI))
        OpFill = ZEROS;
      else if (isa<SExtInst>(VI))
        OpFill = SIGN;

      if (isa<SExtInst, ZExtInst>(VI)) {
        bool ResultMatches = ResultFill == ANYTHING || ResultFill == OpFill ||
                             (ResultFill == SIGN && isa<ZExtInst>(VI));
        if (!ResultMatches) {
          return {PropagationStatus::Conflict};
        }

        if (!G.containsNode(Op0) && !G.LoadsToExtend.contains(Op0) &&
            !G.ExternalOpsToExtend.contains(Op0) &&
            !isMatchingOp(Op0, G.DstWidth, OpFill)) {
          return {PropagationStatus::Conflict};
        }
      }
      if (auto *Trunc = dyn_cast<TruncInst>(VI)) {
        bool PreservesFill =
            ResultFill == ANYTHING ||
            (ResultFill == SIGN && Trunc->hasNoSignedWrap()) ||
            (ResultFill == ZEROS && Trunc->hasNoUnsignedWrap());

        if (PreservesFill && Op0->getType()->isIntegerTy(G.DstWidth))
          continue;

        if (Op0->getType()->isIntegerTy(G.DstWidth)) {
          unsigned NarrowWidth = Trunc->getType()->getIntegerBitWidth();
          if (ResultFill == SIGN && IsKnownSignExtended(Op0, NarrowWidth))
            continue;

          if (ResultFill == ZEROS) {
            KnownBits Known;
            WiaInfo.GetKnownBitsCached(Op0, Known);
            unsigned ExtraBits = Known.getBitWidth() - NarrowWidth;
            if (Known.countMinLeadingZeros() >= ExtraBits)
              continue;
          }
        }
        return {PropagationStatus::Conflict};
      }

      MergeFillResult R = requireFill(ReqFill, Op0, OpFill, &ValueLog);
      if (R == MergeFillResult::Conflict) {
        return {PropagationStatus::Conflict};
      }
      if (R == MergeFillResult::Changed)
        Worklist.insert(Op0);
      continue;
    }
    SmallVector<IntegerFillType, 6> OpFills;
    FillChoice Choice = chooseOpsFills(VI, ResultFill, OpFills);
    // If we didn't found a fill, try to find a concrete
    // requirement on an icmp with constant
    if (Choice == FillChoice::MultipleChoices) {
      if (auto *Cmp = dyn_cast<ICmpInst>(VI)) {
        Value *Src = Cmp->getOperand(0);
        auto *C = dyn_cast<ConstantInt>(Cmp->getOperand(1));
        if (!C) {
          C = dyn_cast<ConstantInt>(Cmp->getOperand(0));
          Src = Cmp->getOperand(1);
        }

        IntegerFillType Fill = ReqFill.lookup_or(Src, ANYTHING);
        if (G.containsNode(Src) && C && !C->isNegative() &&
            (Fill == SIGN || Fill == ZEROS) && WiaInfo.IsKnownNonNeg(Src) &&
            llvm::is_contained(LegalTuples.at(TupleKey{VI, ResultFill}),
                               FillTuple{Fill, Fill, ZEROS})) {
          assignOpFills(VI, Fill, Fill, OpFills);
          Choice = FillChoice::Concrete;
        }
      }
    }

    if (Choice == FillChoice::Invalid) {
      return {PropagationStatus::Conflict};
    }

    // if we have PENDING, then the operand fills still have a choice
    // between legal fill requirement.
    if (Choice == FillChoice::MultipleChoices)
      return {PropagationStatus::Continue, VI, ResultFill};

    bool Applied = applyOpFills(VI, OpFills, ReqFill, ReqOperandFill, ValueLog,
                                OperandLog, Worklist);
    if (!Applied) {
      return {PropagationStatus::Conflict};
    }
  }
  return {PropagationStatus::Done};
}

bool PromoteConstraintSolver::propagateFillRequirements(
    DenseMap<Value *, IntegerFillType> &ReqFill,
    DenseMap<const Use *, IntegerFillType> &ReqOperandFill,
    SmallSetVector<Value *, 32> &Worklist, unsigned Depth,
    unsigned &Attempts) const {

  if (Depth > MaxPendingResolveDepth) {
    return false;
  }

  // UndoLogs are needed to remove expensive copy operations
  UndoLog<Value *> ValueLog;
  UndoLog<const Use *> OperandLog;

  SmallVector<PendingDecision, 4> Decisions;

  auto Restore = [&](PendingDecision &D, size_t NumTuples) {
    if (D.NextTuple < NumTuples) {
      ValueLog.rollback(D.ValueCheckpoint);
      OperandLog.rollback(D.OperandCheckpoint);
      if (D.NextTuple + 1 == NumTuples)
        Worklist.swap(D.SavedWorklist);
      else
        Worklist = D.SavedWorklist;
    }
  };

  while (true) {

    PropagationResult R = {PropagationStatus::Conflict};

    // continue propagating if we have more room.
    if (Depth + Decisions.size() <= MaxPendingResolveDepth)
      R = propagateUntil(ReqFill, ReqOperandFill, ValueLog, OperandLog,
                         Worklist);

    // Currently we accept the first consistent fill assignment
    // Later on when the cost model is good enough
    // We can compare to find the cheaper assignment.
    // This will have better result in some cases.
    if (R.Status == PropagationStatus::Done) {
      for (const auto &[V, PlannedFill] : G.ExternalOpsToExtend) {
        IntegerFillType Needed = ReqFill.lookup_or(V, ANYTHING);
        if (mergeValueFills(V, PlannedFill, Needed, WiaInfo) == UNDEFINED) {
          R.Status = PropagationStatus::Conflict;
          break;
        }
      }
    }
    if (R.Status == PropagationStatus::Done) {
      return true;
    }

    if (R.Status == PropagationStatus::Continue) {
      ++Attempts;
      if (Attempts > MaxPendingResolveAttempts) {
        return false;
      }
      // Get the operands legal tuples for propagation result
      // that came from the worklist.
      const auto &Tuples = LegalTuples.at(TupleKey{R.I, R.Fill});
      if (!Tuples.empty() &&
          Depth + Decisions.size() < MaxPendingResolveDepth) {
        // Record it as a decision but take a snapshot so we can rollback.
        Decisions.emplace_back(R.I, R.Fill, ValueLog.snapshot(),
                               OperandLog.snapshot(), Worklist);
      }
    }
    // Traverse the decisions so we can propagate the assignment of OpFills.
    while (!Decisions.empty()) {
      PendingDecision &D = Decisions.back();
      const auto &Tuples = LegalTuples.at(TupleKey{D.I, D.Fill});
      size_t TuplesSize = Tuples.size();
      // Undo previous tuple's changes before trying something else.
      if (D.NextTuple != 0 &&
          (D.NextTuple < TuplesSize || Decisions.size() == 1))
        Restore(D, Tuples.size());

      if (D.NextTuple == TuplesSize || D.I->getNumOperands() < 2) {
        Decisions.pop_back();
        continue;
      }

      const auto &[LeftF, RightF, ResF] = Tuples[D.NextTuple];
      ++D.NextTuple;
      // We can stop recording now, no parent left.
      if (Decisions.size() == 1 && D.NextTuple == TuplesSize) {
        ValueLog.Recording = false;
        OperandLog.Recording = false;
      }

      SmallVector<IntegerFillType, 6> OpFills;
      assignOpFills(D.I, LeftF, RightF, OpFills);
      // Impose those tuple's operands requirements throught the Undo Logs.
      // A successful assignment resumes propagation.
      // Otherwise, we try the next tuple.
      bool LegalOps = applyOpFills(D.I, OpFills, ReqFill, ReqOperandFill,
                                   ValueLog, OperandLog, Worklist);
      if (LegalOps) {
        // Propagate this assignment of OpFills before trying something else.
        break;
      }
    }
    if (Decisions.empty()) {
      return false;
    }
  }
}

bool PromoteConstraintSolver::computeFillRequirements() {
  SmallSetVector<Value *, 32> Worklist;
  // Get the Required fill for every node in the graph
  // If we have a conflict reject the whole graph
  // If we have a change push it to the worklist.
  MergeFillResult R = requireFill(RequiredFill, G.Source, G.Fill);
  if (R == MergeFillResult::Conflict) {
    return false;
  }

  for (const auto &[V, _] : G.Nodes)
    if (V != G.Source)
      Worklist.insert(V);

  // Try to find the fill for the operand that will replace the cast.
  for (Instruction *I : G.ExtsToReplaceWithOperand) {
    auto *CI = cast<CastInst>(I);
    IntegerFillType CastFill =
        I->getOpcode() == Instruction::SExt ? SIGN : ZEROS;
    if (auto *ZExt = dyn_cast<ZExtInst>(CI);
        ZExt && ZExt->getSrcTy()->getScalarSizeInBits() == G.SrcWidth &&
        ((G.Fill == SIGN && ZExt->hasNonNeg())))
      CastFill = SIGN;

    // CastFill and RequiredFill for the operand must agree.
    MergeFillResult Required =
        requireFill(RequiredFill, CI->getOperand(0), CastFill);
    if (Required == MergeFillResult::Conflict) {
      return false;
    }
    if (Required == MergeFillResult::Changed && CI->getOperand(0) != G.Source)
      Worklist.insert(CI->getOperand(0));
  }
  // Source has priority, otherwise we might revisit some nodes
  // if they started with anything.
  Worklist.insert(G.Source);

  unsigned Attempts = 0;
  // Propagate the fill requirements to try to remove any pending ones.
  if (!propagateFillRequirements(RequiredFill, RequiredOperandFill, Worklist, 0,
                                 Attempts)) {
    return false;
  }

  for (auto &[V, GFill] : G.LoadsToExtend) {
    auto It = RequiredFill.find(V);
    if (It == RequiredFill.end() || G.ExternalOpsToExtend.contains(V))
      continue;

    IntegerFillType Fill = GFill;
    if (Fill == ANYTHING || Fill == PENDING)
      Fill = It->second;

    if (Fill == ANYTHING)
      Fill = ZEROS;

    if (Fill != SIGN && Fill != ZEROS) {
      return false;
    }
    LoadsToExtend.try_emplace(V, Fill);
  }

  return true;
}

bool PromoteConstraintSolver::solve() {
  if (!computeFillRequirements()) {
    return false;
  }
  return true;
}

bool PromoteConstraintSolver::isMatchingOp(Value *V, unsigned Width,
                                           IntegerFillType Fill) const {
  if (Fill == UNDEFINED || Fill == PENDING)
    return false;

  if (auto *CI = dyn_cast<ConstantInt>(V)) {
    return Width >= CI->getBitWidth() &&
           (Fill == SIGN || Fill == ZEROS || Fill == ANYTHING);
  }

  if (auto *LI = dyn_cast<LoadInst>(V)) {
    unsigned LoadWidth = LI->getType()->getScalarSizeInBits();
    if (Width == G.DstWidth && LoadWidth < Width &&
        (Fill == SIGN || Fill == ZEROS) &&
        (G.LoadsToExtend.contains(V) || G.ExternalOpsToExtend.contains(V)))
      return true;
  }

  PromoteState Needed = {Width, Fill};

  auto It = G.LoadsToExtend.find(V);
  if (It != G.LoadsToExtend.end()) {
    return stateSatisfies({G.DstWidth, It->second}, Needed);
  }

  auto ExtOpIt = G.ExternalOpsToExtend.find(V);
  if (ExtOpIt != G.ExternalOpsToExtend.end())
    return stateSatisfies({G.DstWidth, ExtOpIt->second}, {Width, Fill});

  return V->getType()->isIntegerTy(Width) &&
         WiaInfo.HasAppropriateSolution(V, Width, Fill);
}

ExtRewritePlan
ExtRewritePlanner::makeSourcePromotePlan(SourcePromoteGraph &G,
                                         PromoteConstraintSolver &Solver) {
  ExtRewritePlan Plan;
  Plan.Kind = ExtStrategy::PromoteSource;
  Plan.Ext = G.Ext;
  Plan.Source = G.Source;
  Plan.NarrowWidth = G.SrcWidth;
  Plan.WideWidth = G.DstWidth;
  Solver.moveSolutionTo(Plan);
  Plan.WideLeaves = std::move(G.WideLeaves);
  Plan.ExternalOpsToExtend = std::move(G.ExternalOpsToExtend);

  assert(llvm::none_of(Plan.LoadsToExtend,
                       [](const auto &Entry) {
                         return Entry.second == PENDING ||
                                Entry.second == UNDEFINED;
                       }) &&
         "unresolved load fill reached source-promote plan");

  Plan.BoundaryRewrites = std::move(G.BoundaryRewrites);

  for (auto &Load : Plan.LoadsToExtend) {
    assert(
        (Load.second == SIGN || Load.second == ZEROS) &&
        "Found load supposed to be extended but doesn't have a matching fill");
  }
  Plan.ExtsToReplaceWithOperand = std::move(G.ExtsToReplaceWithOperand);

  for (auto &Entry : G.Nodes) {
    // For the rebuilder.
    Plan.RequiredFill.try_emplace(Entry.first, ANYTHING);

    auto *I = dyn_cast<Instruction>(Entry.first);
    if (!I)
      continue;

    if (G.InstsToReplaceWithOperand.contains(I))
      continue;

    Plan.InstsToPromote.insert(I);
  }

  Plan.SourcePromoteFill = G.Fill;
  Plan.NeedsSourcePromoteZExtRepair = G.NeedsRootZExtRepair;
  Plan.InstsToRemove.append(G.InstsToRemove.begin(), G.InstsToRemove.end());

  for (Instruction *I : Plan.InstsToRemove)
    Plan.InstsToPromote.remove(I);

  Plan.InstsToReplaceWithOperand = std::move(G.InstsToReplaceWithOperand);

  return Plan;
}

static bool isAllOnesConstant(Value *V) {
  auto *C = dyn_cast<ConstantInt>(V);
  return C && C->getValue().isAllOnes();
}

static bool isBitwiseNot(Instruction *I) {
  return I->getOpcode() == Instruction::Xor &&
         (isAllOnesConstant(I->getOperand(0)) ||
          isAllOnesConstant(I->getOperand(1)));
}

static bool isBooleanLike(Instruction *I) {
  if (!I->getType()->isIntegerTy(1))
    return false;

  switch (I->getOpcode()) {
  case Instruction::Select:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
    return true;
  default:
    return false;
  }
}

// Identify byte compare.
static bool isNarrowByteCompare(Instruction *I) {
  auto *Cmp = dyn_cast<ICmpInst>(I);
  if (!Cmp)
    return false;

  Type *OpTy = Cmp->getOperand(0)->getType();
  if (!OpTy->isIntegerTy())
    return false;

  return OpTy->getScalarSizeInBits() <= 8;
}

// Check if the reconstructed RewriteValue has really a SIGN fill
// relative to that narrowWidth.
static bool
hasFreeSignedRepair(const BoundaryRewrite &Rewrite, unsigned NarrowWidth,
                    const DenseMap<Value *, IntegerFillType> &Fills) {
  auto It = Fills.find(Rewrite.OriginalValue);
  return Rewrite.Kind == RepairNarrowValue && Rewrite.ResultTy &&
         Rewrite.ResultTy->isIntegerTy(NarrowWidth) && It != Fills.end() &&
         It->second == SIGN;
}

// Check if the reconstructed RewriteValue has really a ZERO fill
// relative to that narrowWidth
static bool
hasFreeUnsignedRepair(const BoundaryRewrite &Rewrite, unsigned NarrowWidth,
                      const DenseMap<Value *, IntegerFillType> &Fills) {
  auto It = Fills.find(Rewrite.OriginalValue);
  return Rewrite.Kind == RepairNarrowValue && Rewrite.ResultTy &&
         Rewrite.ResultTy->isIntegerTy(NarrowWidth) && It != Fills.end() &&
         It->second == ZEROS;
}

// For the Cost model
struct WideProfit {
  TTI::WIAPromotionInfo Info;

  InstructionCost GreedyProfit = 0;
  InstructionCost GreedyCost = 0;

  InstructionCost TTIOldCost = 0;
  InstructionCost TTINewCost = 0;
};

// Helper struct to make a decision whether to promote or not.
struct SourcePromoteProfitDecision {
  bool Profitable = false;
  WideProfit Profit;
  InstructionCost GreedyDiff = 0;
  // The difference between the TTIOld and TTINew
  InstructionCost TTIDiff = 0;
};

// Useful for the cost model, capture new extensions.
struct SourcePromoteNewlyExtsInfo {
  unsigned NumOfICmpExts = 0;
  unsigned NumOfInsertedExts = 0;
};

SourcePromoteNewlyExtsInfo ExtRewritePlanner::getSourcePromoteNewlyExtsInfo(
    const SourcePromoteGraph &G, const PromoteConstraintSolver &Solver) {
  SourcePromoteNewlyExtsInfo NewlyExtsInfo;
  unsigned NumOfICmpExts = 0;
  unsigned NumOfInsertedExts = 0;
  for (const auto &VI : llvm::make_first_range(G.Nodes)) {
    auto *I = dyn_cast<Instruction>(VI);
    if (!I)
      continue;

    for (auto [OpIdx, OpUse] : enumerate(I->operands())) {
      if (!isWidenedOp(OpUse))
        continue;

      auto OpU = OpUse.get();
      if (isa<ICmpInst>(OpU) && G.containsNode(OpU)) {
        ++NumOfICmpExts;
        ++NumOfInsertedExts;
      }
    }
  }
  NewlyExtsInfo.NumOfICmpExts = NumOfICmpExts;
  NewlyExtsInfo.NumOfInsertedExts = NumOfInsertedExts;
  return NewlyExtsInfo;
}

WideProfit
ExtRewritePlanner::getWideGraphProf(const SourcePromoteGraph &G,
                                    const PromoteConstraintSolver &Solver) {
  WideProfit P;
  auto &Info = P.Info;

  Type *DstTy = Type::getIntNTy(Ctx, G.DstWidth);
  Type *OldTy = Type::getIntNTy(Ctx, G.SrcWidth);
  Type *I1Ty = Type::getInt1Ty(Ctx);
  TTI::TargetCostKind CostKind =
      OptimizeForSize ? TTI::TCK_CodeSize : TTICostKind;

  // Credit removed instructions and a non-empty promoted graph.
  P.GreedyProfit = G.InstsToRemove.size() + G.InstsToReplaceWithOperand.size() +
                   G.ExtsToReplaceWithOperand.size() +
                   (G.Nodes.empty() ? 0 : 1);

  // Ignore negative costs.
  auto Clamp = [](InstructionCost C) {
    if (!C.isValid())
      return C;
    return C < 0 ? InstructionCost(0) : C;
  };

  auto AddTTICost = [&](InstructionCost &Total, InstructionCost C) {
    Total += Clamp(C);
  };

  auto CastCost = [&](unsigned Opc, Type *SrcTy, Type *DstTy,
                      const Instruction *I = nullptr) {
    return Clamp(TTI->getCastInstrCost(
        Opc, DstTy, SrcTy, TTI::CastContextHint::Normal, CostKind, I));
  };

  auto isKnownNonLosingTrunc = [&](TruncInst *Tr, IntegerFillType Fill) {
    KnownBits Known;
    WiaInfo.GetKnownBitsCached(Tr->getOperand(0), Known);
    unsigned ExtraBits =
        Known.getBitWidth() - Tr->getType()->getIntegerBitWidth();
    // Check if the high bits that are being truncated
    // have already the same fill form and they can be recovered
    // by a sext or zext.`
    return Fill == SIGN
               ? Known.countMinSignBits() > ExtraBits
               : Fill == ZEROS && Known.countMinLeadingZeros() >= ExtraBits;
  };

  auto ExistingInstCost = [&](Instruction *I) {
    if (auto *CI = dyn_cast<CastInst>(I)) {
      if (auto *Tr = dyn_cast<TruncInst>(CI)) {
        auto Fill = Solver.getRequiredFill().lookup_or(Tr, UNDEFINED);
        if ((Fill == SIGN || Fill == ZEROS) &&
            isKnownNonLosingTrunc(Tr, Fill)) {
          Info.RemovesFreeExt = true;
          return InstructionCost(0);
        }
      } else if (isa<SExtInst, ZExtInst>(CI)) {
        if (auto *Tr = dyn_cast<TruncInst>(CI->getOperand(0));
            Tr && Tr->getSrcTy() == CI->getDestTy() &&
            isKnownNonLosingTrunc(Tr, isa<SExtInst>(CI) ? SIGN : ZEROS)) {
          Info.RemovesFreeExt = true;
          return InstructionCost(0);
        }
      }

      if ((isa<SExtInst>(CI) || isa<ZExtInst>(CI)) && WiaInfo.IsExtFree(CI)) {
        Info.RemovesFreeExt = true;
        return InstructionCost(0);
      }
      return CastCost(CI->getOpcode(), CI->getSrcTy(), CI->getDestTy(), CI);
    }

    return Clamp(TTI->getInstructionCost(I, CostKind));
  };

  // Get the cost at Type Ty.
  auto GetInstCostAtTy = [&](Instruction *I, Type *Ty) -> InstructionCost {
    if (isa<PHINode>(I))
      return InstructionCost(0);

    switch (I->getOpcode()) {
    case Instruction::Add:
    case Instruction::Sub:
    case Instruction::And:
    case Instruction::Or:
    case Instruction::Xor:
      return Clamp(TTI->getArithmeticInstrCost(I->getOpcode(), Ty, CostKind));
    case Instruction::ICmp: {
      auto *Cmp = cast<ICmpInst>(I);
      return Clamp(TTI->getCmpSelInstrCost(Instruction::ICmp, Ty, I1Ty,
                                           Cmp->getPredicate(), CostKind));
    }
    case Instruction::Select:
      return Clamp(TTI->getCmpSelInstrCost(
          Instruction::Select, Ty, I->getOperand(0)->getType(),
          CmpInst::BAD_ICMP_PREDICATE, CostKind));
    default:
      return InstructionCost::getInvalid();
    }
  };

  SmallPtrSet<Instruction *, 16> Added;
  auto AddOldCost = [&](Instruction *I) {
    // Don't count the same I cost twice.
    if (!Added.insert(I).second)
      return;

    if (isa<SExtInst>(I) || isa<ZExtInst>(I))
      Info.RemovedExtensions.push_back(cast<CastInst>(I));

    AddTTICost(P.TTIOldCost, ExistingInstCost(I));
  };

  // See the cost for the instructions we will remove.
  for (Instruction *I : G.InstsToRemove)
    AddOldCost(I);

  // Similarly, for the extensions.
  for (Instruction *I : G.ExtsToReplaceWithOperand)
    AddOldCost(I);

  auto IsArithmPromotedOpc = [](unsigned Opc) {
    switch (Opc) {
    case Instruction::Add:
    case Instruction::Sub:
    case Instruction::Mul:
    case Instruction::And:
    case Instruction::Or:
    case Instruction::Xor:
    case Instruction::Shl:
    case Instruction::LShr:
    case Instruction::AShr:
      return true;
    default:
      return false;
    }
  };

  for (const auto &Entry : G.Nodes) {
    auto *I = dyn_cast<Instruction>(Entry.first);
    if (!I || G.InstsToReplaceWithOperand.contains(I))
      continue;
    auto Opc = I->getOpcode();
    // On x86 promoting to i16 or i64 can increase code size.
    if (IsArithmPromotedOpc(Opc)) {
      if (G.DstWidth == 16)
        ++Info.NumOfPromotedToI16;
      else if (G.DstWidth == 64)
        ++Info.NumOfPromotedToI64;
    }
    Info.HasPhi |= isa<PHINode>(I);
    if (isBitwiseNot(I))
      ++Info.NumOfPromotedNots;

    Info.HasBool |= G.SrcWidth == 1 && isBooleanLike(I);
    Info.hasByteCmp |= G.DstWidth > 8 && isNarrowByteCompare(I);
    Info.hasMinMax |= isa<MinMaxIntrinsic>(I);
    Info.NumSignedDiv += Opc == Instruction::SDiv ? 1 : 0;
    Info.NumUDiv += Opc == Instruction::UDiv ? 1 : 0;
    Info.NumSignedRem += Opc == Instruction::SRem ? 1 : 0;
    Info.NumURem += Opc == Instruction::URem;

    if (Opc == Instruction::Select)
      ++Info.NumOfPromotedSelect;

    if (auto *Phi = dyn_cast<PHINode>(I)) {
      ++Info.NumOfPromotedPhi;
      Info.MaxPromotedPhiIncValues =
          std::max(Info.MaxPromotedPhiIncValues, Phi->getNumIncomingValues());
    }

    if (Opc == Instruction::And && (isa<ConstantInt>(I->getOperand(0)) ||
                                    isa<ConstantInt>(I->getOperand(1))))
      Info.HasAndWithConstantMask = true;

    if (auto *Cmp = dyn_cast<ICmpInst>(I))
      OldTy = Cmp->getOperand(0)->getType();

    AddTTICost(P.TTIOldCost, GetInstCostAtTy(I, OldTy));
    AddTTICost(P.TTINewCost, GetInstCostAtTy(I, DstTy));

    for (Use &U : I->operands()) {
      if (!isWidenedOp(U))
        continue;

      auto *C = dyn_cast<ConstantInt>(U.get());
      if (!C)
        continue;

      const auto &ReqFills = Solver.getRequiredFill();
      const auto &OpFills = Solver.getRequiredOperandFill();

      auto It = OpFills.find(&U);
      IntegerFillType Fill = It != OpFills.end()
                                 ? It->second
                                 : ReqFills.lookup_or(U.get(), G.Fill);

      if (Fill == ANYTHING)
        Fill = C->isNegative() ? SIGN : ZEROS;

      APInt WideImm = Fill == SIGN ? C->getValue().sext(G.DstWidth)
                                   : C->getValue().zext(G.DstWidth);
      // Count constant materlization cost, sometimes this isn't free.
      AddTTICost(P.TTIOldCost, TTI->getIntImmCostInst(
                                   I->getOpcode(), U.getOperandNo(),
                                   C->getValue(), C->getType(), CostKind, I));

      AddTTICost(P.TTINewCost,
                 TTI->getIntImmCostInst(I->getOpcode(), U.getOperandNo(),
                                        WideImm, DstTy, CostKind));
    }
  }

  // Follow casts to find uses that request a wide value
  auto CountExtLoadsMats = [&](Value *Load) {
    ExtLoadMats Mats;
    SmallVector<Value *, 8> Worklist = {Load};
    SmallPtrSet<Value *, 8> Visited;
    auto *LI = dyn_cast<LoadInst>(Load);

    auto RecordMaterialization = [&](Use &U, Instruction *User) {
      ++Mats.Count;
      BasicBlock *BB = User->getParent();
      if (auto *Phi = dyn_cast<PHINode>(User))
        BB = Phi->getIncomingBlock(U.getOperandNo());

      Mats.AllInLoadBlock &= LI && BB == LI->getParent();
    };

    while (!Worklist.empty()) {
      Value *V = Worklist.pop_back_val();
      if (!Visited.insert(V).second)
        continue;

      if (!V->hasUseList())
        continue;

      for (Use &U : V->uses()) {
        auto *UI = dyn_cast<Instruction>(U.getUser());
        if (!UI || (isa<SelectInst>(UI) && U.getOperandNo() == 0))
          continue;

        if (UI == G.Ext || G.ExtsToReplaceWithOperand.contains(UI))
          RecordMaterialization(U, UI);
        else if (G.InstsToReplaceWithOperand.contains(UI))
          Worklist.push_back(UI);
        else if (G.containsNode(UI))
          RecordMaterialization(U, UI);
        else if (llvm::any_of(
                     G.BoundaryRewrites, [&](const BoundaryRewrite &R) {
                       return R.Kind == RepairNarrowValue && R.ExtUse == &U;
                     })) {
          RecordMaterialization(U, UI);
        }
      }
    }
    return Mats;
  };

  // Predict load extension folding.
  auto CanFoldExtLoad = [&](Value *Load, const ExtLoadMats &Mats,
                            IntegerFillType Fill) {
    const auto *LI = dyn_cast<LoadInst>(Load);

    if (!LI)
      return false;

    bool isSharedFree =
        Fill == ZEROS && TTI->isLoadExtFreeForMultipleUses(
                             LI, DstTy, Instruction::ZExt, Mats.AllInLoadBlock);

    if (Mats.Count != 1 && !isSharedFree)
      return false;

    for (User *U : Load->users()) {
      auto *UI = dyn_cast<Instruction>(U);
      if (!UI)
        return false;

      if (UI == G.Ext || G.containsNode(UI) ||
          G.InstsToReplaceWithOperand.contains(UI))
        continue;

      if (isSharedFree) {
        // Accept supported surviving users.
        // The graph can remain wide and the ext is folded onto the load.
        auto *ZExt = dyn_cast<ZExtInst>(UI);
        if (ZExt && ZExt->getDestTy()->getIntegerBitWidth() <= G.DstWidth)
          continue;

        if (isa<PHINode>(UI))
          continue;

        auto Opc = UI->getOpcode();
        if (Opc == Instruction::Add || Opc == Instruction::Sub)
          continue;

        if (const auto *ICmp = dyn_cast<ICmpInst>(UI))
          if (!ICmp->isSigned())
            continue;

        if (isa<SwitchInst>(UI))
          continue;
      }

      return false;
    }

    if (isSharedFree)
      return true;

    return true;
  };

  // Charge load extensions costs.
  for (const auto &[V, Fill] : Solver.getLoadsToExtend()) {
    auto Mats = CountExtLoadsMats(V);
    unsigned MatCount = Mats.Count;

    unsigned ExtOpc = Fill == SIGN ? Instruction::SExt : Instruction::ZExt;
    bool FoldedFree = CanFoldExtLoad(V, Mats, Fill);
    InstructionCost LeafCost = 0;
    if (!FoldedFree)
      LeafCost = WiaInfo.GetExtTTICost(V->getType(), DstTy, Fill);

    InstructionCost MeasuredCost = 0;
    if (!FoldedFree) {
      MeasuredCost = CastCost(ExtOpc, V->getType(), DstTy);
      MeasuredCost *= static_cast<int64_t>(MatCount);
      AddTTICost(P.TTINewCost, MeasuredCost);
    }
    Info.ExtendedLoads.push_back(
        {cast<LoadInst>(V), ExtOpc, MatCount, MeasuredCost});

    P.GreedyCost += MatCount * LeafCost;
    if (Fill == SIGN) {
      ++Info.NumOfSignExtLoads;
      Info.NumOfSignExtLoadMats += MatCount;
    } else if (Fill == ZEROS)
      ++Info.NumOfZExtLoads;
  }

  // Capture costs for external ops that we need to extend.
  for (const auto &[V, Fill] : Solver.getExternalOpsToExtend()) {
    auto Mats = CountExtLoadsMats(V);
    unsigned MatCount = Mats.Count;
    if (CanFoldExtLoad(V, Mats, Fill) &&
        isExtLoadFree(cast<LoadInst>(V), DstTy, Fill, *DL))
      continue;

    unsigned ExtOpc = Fill == SIGN ? Instruction::SExt : Instruction::ZExt;
    if (auto *Arg = dyn_cast<Argument>(V)) {
      if (TLI && TLI->isArgumentExtensionFree(*Arg, DstTy, ExtOpc))
        continue;
    }

    // if the V is already sign extended, don't insert a sext.
    if (auto *Call = dyn_cast<CallInst>(V);
        Call && !isa<IntrinsicInst>(Call) && !Call->isInlineAsm() &&
        Fill == SIGN && Call->hasRetAttr(Attribute::SExt) &&
        (Call->getCallingConv() == CallingConv::C ||
         Call->getCallingConv() == CallingConv::Fast) &&
        TLI && TLI->isSExtFree(Call->getType(), DstTy))
      continue;

    auto ExtOpCost = WiaInfo.GetExtTTICost(V->getType(), DstTy, Fill);
    P.GreedyCost += MatCount * ExtOpCost;

    InstructionCost Cost = CastCost(ExtOpc, V->getType(), DstTy);
    Cost *= static_cast<int64_t>(MatCount);
    AddTTICost(P.TTINewCost, Cost);
  }

  // Count zero fill pressure, this matters for RV64, because
  // a zext ins't free on RV64.
  unsigned ZeroFillPressure = 0;
  if (G.Fill == ZEROS) {
    const auto &RequiredFill = Solver.getRequiredFill();
    for (const auto &Entry : G.Nodes) {
      auto *I = dyn_cast<Instruction>(Entry.first);
      if (!I || isa<ICmpInst>(I) || G.InstsToReplaceWithOperand.contains(I))
        continue;

      auto It = RequiredFill.find(I);
      if (It != RequiredFill.end() && It->second == ZEROS)
        ++ZeroFillPressure;
    }
  }

  bool NeedsSignedZExtRepair = false;

  // A promoted signed value may need to preserve the original zext.
  if (auto *ZExt = dyn_cast_if_present<ZExtInst>(G.Ext)) {
    bool AcceptsSign = G.Fill == SIGN && (ZExt->hasNonNeg());
    NeedsSignedZExtRepair =
        G.NeedsRootZExtRepair || (G.Fill != ZEROS && !AcceptsSign);
  }

  if (NeedsSignedZExtRepair) {
    ++P.GreedyCost;
    ++Info.NumBoundaryRepairs;
    AddTTICost(P.TTINewCost,
               TTI->getArithmeticInstrCost(Instruction::And, DstTy, CostKind));
  }

  Type *SrcTy = Type::getIntNTy(Ctx, G.SrcWidth);
  // If G.Fill == ZEROS avoid creating srli/slli pairs on RV64
  // model it with ZeroFillPressure
  if (G.Fill == ZEROS && G.SrcWidth == 32 && G.DstWidth > 32 &&
      (G.Nodes.size() > 1 || isa<PHINode>(G.Source)) &&
      !WiaInfo.IsZExtFree(SrcTy, DstTy))
    P.GreedyCost += ZeroFillPressure;

  // Account for uses outside the graph that must maintain their narrow type.
  for (const BoundaryRewrite &Rewrite : G.BoundaryRewrites) {
    if (Rewrite.Kind != RepairNarrowValue || !Rewrite.ResultTy)
      continue;
    ++Info.NumBoundaryRepairs;

    auto *CI = dyn_cast<CastInst>(Rewrite.User);
    if (CI && isExtOpcode(CI) &&
        CI->getDestTy()->getScalarSizeInBits() != G.DstWidth) {
      // Account for boundary cast cost
      InstructionCost OldExitCost =
          WiaInfo.IsExtFree(CI)
              ? InstructionCost(0)
              : CastCost(CI->getOpcode(), CI->getSrcTy(), CI->getDestTy(), CI);
      InstructionCost NewExitCost =
          CastCost(CI->getOpcode(), CI->getSrcTy(), CI->getDestTy());
      InstructionCost NewBoundaryCost =
          CastCost(Instruction::Trunc, DstTy, Rewrite.ResultTy) + NewExitCost;
      if (!OldExitCost.isValid() || !NewBoundaryCost.isValid()) {
        P.TTINewCost = InstructionCost::getInvalid();
        return P;
      }
      if (NewBoundaryCost > OldExitCost)
        ++P.GreedyCost;

      AddTTICost(P.TTIOldCost, OldExitCost);
      AddTTICost(P.TTINewCost, NewBoundaryCost);
      continue;
    }

    bool IsNsw =
        hasFreeSignedRepair(Rewrite, G.SrcWidth, Solver.getRequiredFill());
    if (auto *Trunc = dyn_cast<TruncInst>(Rewrite.OriginalValue))
      IsNsw |= Trunc->hasNoSignedWrap() &&
               G.InstsToReplaceWithOperand.contains(Trunc) &&
               Trunc->getSrcTy() == DstTy &&
               Trunc->getDestTy() == Rewrite.ResultTy;

    bool HasZeroFill =
        hasFreeUnsignedRepair(Rewrite, G.SrcWidth, Solver.getRequiredFill());

    auto *CB = dyn_cast<CallBase>(Rewrite.User);
    auto *SI = dyn_cast<StoreInst>(Rewrite.User);

    bool IsNarrowBoundary = (CB && CB->isArgOperand(Rewrite.ExtUse)) ||
                            (SI && Rewrite.ExtUse == &SI->getOperandUse(0));
    // If we are going to truncate something
    // ensure it's not a loop counter, otherwise LSR
    // might create a new loop counter for that loop
    // and that can increase the register pressure.
    if (IsNarrowBoundary) {
      auto *Phi = dyn_cast<PHINode>(Rewrite.OriginalValue);
      Loop *L = Phi ? getLoopCarriedPhiLoop(Phi, LI) : nullptr;
      BinaryOperator *Update = nullptr;
      Value *Start = nullptr, *Step = nullptr;
      bool IsLoopCounterArg = L && IsNarrowBoundary &&
                              L->contains(Rewrite.User->getParent()) &&
                              G.containsNode(Phi) &&
                              matchSimpleRecurrence(Phi, Update, Start, Step) &&
                              G.containsNode(Update);
      if (IsLoopCounterArg) {
        auto *StepC = dyn_cast<ConstantInt>(Step);
        unsigned UpdateOpc = Update->getOpcode();
        // Recognize a fixed nonzero increment or decrement
        IsLoopCounterArg =
            StepC && !StepC->isZero() &&
            (UpdateOpc == Instruction::Add ||
             (UpdateOpc == Instruction::Sub && Update->getOperand(0) == Phi));
      }

      // This can increase register pressure because LSR
      // might create a new counter if we truncate a loop counter
      // So, reject it.
      if (IsLoopCounterArg)
        P.GreedyCost += InstructionCost(2);
    }

    bool FreeRepair = false;
    if (auto *CB = dyn_cast<CallBase>(Rewrite.User);
        CB && CB->isArgOperand(Rewrite.ExtUse)) {

      unsigned ArgNo = CB->getArgOperandNo(Rewrite.ExtUse);
      if (IsNsw)
        FreeRepair = TLI->isOutgoingArgumentTruncateFree(*CB, ArgNo, DstTy,
                                                         Instruction::SExt);
      if (!FreeRepair && HasZeroFill)
        FreeRepair = TLI->isOutgoingArgumentTruncateFree(*CB, ArgNo, DstTy,
                                                         Instruction::ZExt);
    }
    if (!FreeRepair) {
      P.GreedyCost += isa_and_nonnull<CallBase>(Rewrite.User) ? 2 : 1;
      AddTTICost(P.TTINewCost,
                 CastCost(Instruction::Trunc, DstTy, Rewrite.ResultTy));
    }
  }
  return P;
}

static bool isUsedAsCallArg(Instruction *I) {
  for (Use &U : I->uses()) {
    if (auto *CB = dyn_cast<CallBase>(U.getUser()))
      if (CB->isArgOperand(&U) && !isa<IntrinsicInst>(CB))
        return true;
  }
  return false;
}

SourcePromoteProfitDecision ExtRewritePlanner::getSourcePromoteProfitDecision(
    const SourcePromoteGraph &G, const PromoteConstraintSolver &Solver) {
  SourcePromoteProfitDecision D;
  if (G.InstsToRemove.empty()) {
    return D;
  }

  if (G.Nodes.empty() && Solver.getLoadsToExtend().empty()) {
    return D;
  }

  D.Profit = getWideGraphProf(G, Solver);
  WideProfit &P = D.Profit;

  if (!P.TTIOldCost.isValid() || !P.TTINewCost.isValid()) {
    return D;
  }

  if (!P.GreedyCost.isValid()) {
    return D;
  }

  TTI::WIAPromotionInfo &Info = P.Info;
  Info.SrcWidth = G.SrcWidth;
  Info.DstWidth = G.DstWidth;
  Info.NumPromotedInsts = G.Nodes.size();
  Info.NumExtsRemoved = G.InstsToRemove.size();
  Info.NumInstsToReplaceWithOperand = G.InstsToReplaceWithOperand.size();
  Info.IsSourcePhiOrSelect =
      isa<PHINode>(G.Source) || isa<SelectInst>(G.Source);

  auto IsFreeWideBoolExt = [&](Instruction *I) {
    auto *CI = dyn_cast<CastInst>(I);
    return CI && (isa<SExtInst>(CI) || isa<ZExtInst>(CI)) &&
           CI->getSrcTy()->isIntegerTy(1) && CI->getDestTy()->isIntegerTy() &&
           CI->getDestTy()->getScalarSizeInBits() > 8 && WiaInfo.IsExtFree(CI);
  };

  Info.RemovesBoolExt =
      llvm::any_of(G.InstsToRemove, IsFreeWideBoolExt) ||
      llvm::any_of(G.ExtsToReplaceWithOperand, IsFreeWideBoolExt);

  bool RemovesExtCallArg = llvm::any_of(G.InstsToRemove, [](Instruction *I) {
    return isa<CastInst>(I) && isUsedAsCallArg(I);
  });

  Info.RemovesExtCallArg = RemovesExtCallArg;

  auto [ICmpExts, InsertedExts] = getSourcePromoteNewlyExtsInfo(G, Solver);

  bool TinyExtLoadOnly = G.Nodes.empty() && G.InstsToRemove.size() == 1 &&
                         G.InstsToReplaceWithOperand.empty() &&
                         Solver.getLoadsToExtend().size() == 1 &&
                         InsertedExts == 0;

  Info.NumOfInsertedExts = InsertedExts;

  InstructionCost ExtraTargetPromotionBenefit =
      TTI->getWIAPromotionBenefit(Info, TTI::TCK_CodeSize);
  int ExtraTargetGreedyProfit =
      TTI->getWIAPromotionProfitBonus(Info, TTI::TCK_CodeSize);

  if (!ExtraTargetPromotionBenefit.isValid()) {
    return D;
  }

  // TTI isn't accurate always, so we use our own GreedyProfit
  // together with TTI, so can have a better chance of a correct choice.
  D.GreedyDiff = P.GreedyProfit - P.GreedyCost + ExtraTargetGreedyProfit;

  if (D.GreedyDiff <= -1) {
    return D;
  }

  InstructionCost TargetPromotionCost =
      TTI->getWIAPromotionCost(Info, TTI::TCK_CodeSize);

  if (!TargetPromotionCost.isValid()) {
    return D;
  }

  InstructionCost PreTTIDiff =
      P.TTIOldCost - (P.TTINewCost + TargetPromotionCost);

  if (TinyExtLoadOnly && PreTTIDiff <= 0) {
    D.TTIDiff = PreTTIDiff;
    return D;
  }

  InstructionCost NewTargetCost =
      P.TTINewCost + TargetPromotionCost - ExtraTargetPromotionBenefit;

  D.TTIDiff = (P.TTIOldCost - NewTargetCost);

  // If the both costs agree and the old TTICost is greater than
  // the new target cost we can perform the transformation.
  if (D.GreedyDiff >= 2 && D.TTIDiff > 0) {
    D.Profitable = true;
    return D;
  } else if (D.TTIDiff < 0) {
    return D;
  }

  // If we have an greedy choice but we remove a free cast
  // do not account as profitable, this may lose some cases.
  D.Profitable = D.GreedyDiff >= 1 && Info.RemovesFreeExt == false;
  return D;
}

std::optional<ExtRewritePlan>
ExtRewritePlanner::buildSequencePlan(SourcePromoteGraph &PromG) {
  if ((PromG.InstsToRemove.empty()) ||
      (PromG.Nodes.empty() && PromG.LoadsToExtend.empty())) {
    return std::nullopt;
  }

  auto IsKnownSignExtended = [this](Value *V, unsigned Width) {
    return isKnownSignExtended(V, Width);
  };

  PromoteConstraintSolver Solver(PromG, WiaInfo, *DL, Ctx, IsKnownSignExtended,
                                 SharedLegalTuples);
  bool Solved = Solver.solve();
  if (!Solved)
    return std::nullopt;

  SourcePromoteProfitDecision Decision =
      getSourcePromoteProfitDecision(PromG, Solver);

  if (!Decision.Profitable)
    return std::nullopt;

  return makeSourcePromotePlan(PromG, Solver);
}

std::optional<ExtRewritePlan> ExtRewritePlanner::analyzeExt(CastInst *Ext) {

  if (!isSupportedScalarIntType(Ext->getSrcTy()) ||
      !isSupportedScalarIntType(Ext->getDestTy()))
    return std::nullopt;

  auto *Op0 = Ext->getOperand(0);

  unsigned SrcWidth = Ext->getSrcTy()->getScalarSizeInBits();
  unsigned DstWidth = Ext->getDestTy()->getScalarSizeInBits();

  // Those are getting rejected later on single use sext(load)
  // onto a gep instruction, return early here.
  if (isa<LoadInst>(Op0) && Ext->hasOneUse() &&
      isa<GetElementPtrInst>(*Ext->user_begin()) &&
      selectBestFill(Ext) == (isa<SExtInst>(Ext) ? SIGN : ZEROS))
    return std::nullopt;

  SourcePromoteGraph PromG;
  PromG.Ext = Ext;
  PromG.Source = Ext->getOperand(0);
  PromG.SrcWidth = SrcWidth;
  PromG.DstWidth = DstWidth;
  if (!buildSourcePromoteGraph(Ext, PromG))
    return std::nullopt;

  if (auto Plan = buildSequencePlan(PromG))
    return Plan;

  return std::nullopt;
}

std::optional<ExtRewritePlan> ExtRewritePlanner::analyze(Instruction *I) {
  return analyzeExt(cast<CastInst>(I));
}

namespace {

// This struct helps us when we are doing the rewriting of the IR
// It is used in the Rebuilder class.
struct GraphRewriteContext {
public:
  GraphRewriteContext(const ExtRewritePlan &Plan) : Plan(Plan) {}

  Instruction *Ext = nullptr;
  IntegerFillType Fill = IntegerFillType::UNDEFINED;
  const ExtRewritePlan &Plan;
  Type *NewTy = nullptr;

  // Map old Values to the new values.
  DenseMap<Value *, Value *> OldToNew;
};

/// @brief
/// Rewrite widening/narrowing plans and mark
/// unused instructions for removal.
class Rebuilder {
public:
  Rebuilder(Module &M, const DataLayout *DL, DominatorTree *DT,
            AssumptionCache *AC)
      : Ctx(M.getContext()), DL(DL), DT(DT), AC(AC), Builder(M) {}

  bool applyPlan(Instruction *Instr, const ExtRewritePlan &Plan);
  bool eraseMarkedInstructions();

private:
  LLVMContext &Ctx;
  const DataLayout *DL;
  DominatorTree *DT;
  AssumptionCache *AC;
  IRBuilder<> Builder;

  // Instructions that are proved to be redundant and can be removed.
  SmallPtrSet<Instruction *, 8> InstsToRemove;

  // --- Functions for wide graph plan

  // Plans are collect before rewriting starts.
  // Applying an earlier plan can sometimes a plan can rewrite IR
  // referenced by a later plan. So, check that before applying the plan.
  bool canApplyWideGraphPlan(Instruction *Instr, const ExtRewritePlan &Plan);

  // Check if we can form V to a Wide Width mentioned in ExtRewritePlan.
  bool canGetWidePlanValue(Value *V, Instruction *Cast,
                           const ExtRewritePlan &Plan);

  // Apply the wide graph plan, promoting relevant instructions
  // in the ExtRewritePlan.
  bool applyWideGraphPlan(Instruction *Instr, const ExtRewritePlan &Plan);

  // Try to get the Wide Value for V, relevant to the Ctx, with an
  // apppopriate fillType OpFill.
  Value *getWideValue(Value *V, GraphRewriteContext &Ctx,
                      IntegerFillType OpFill);

  // Create a wide constant for C, relevant to the Ctx, with an
  // appropriate fillType RequiredFill.
  Value *createWideConstant(ConstantInt *C, GraphRewriteContext &Ctx,
                            IntegerFillType RequiredFill);

  // When we have a ZExt Cast Instruction and the graph fill is
  // Sign for some reason, we need to insert a mask to zero fill
  // the upper bits if those are not proved zero.
  Value *repairSourcePromoteSignedZExt(Value *WideV, CastInst *Ext,
                                       GraphRewriteContext &Ctx);

  // Get the required fill for V, relevant to the Ctx.
  IntegerFillType getRequiredFillForWideValue(Value *V,
                                              GraphRewriteContext &Ctx);

  // Get the required fill for U, relevant to the Ctx.
  IntegerFillType getRequiredFillForWideUse(Use *U, GraphRewriteContext &Ctx);
};

} // end anonymous namespace

Value *Rebuilder::getWideValue(Value *V, GraphRewriteContext &Ctx,
                               IntegerFillType RequiredFill) {

  auto CreateExt = [&](Value *Op, IntegerFillType Fill) -> Value * {
    if (Fill == SIGN) {
      return Builder.CreateSExt(Op, Ctx.NewTy);
    } else if (Fill == ZEROS) {
      auto *Ext = Ctx.Ext;
      bool HasNoNeg = Ext && isa<ZExtInst>(Ext) &&
                      cast<ZExtInst>(Ext)->hasNonNeg() &&
                      Op == Ext->getOperand(0);
      return Builder.CreateZExt(Op, Ctx.NewTy, "", HasNoNeg);
    }
    return nullptr;
  };

  bool ToExtend = Ctx.Plan.LoadsToExtend.contains(V) ||
                  Ctx.Plan.ExternalOpsToExtend.contains(V);

  // We already have the new wide value, so we can just return it.
  if (!ToExtend && Ctx.OldToNew.contains(V))
    return Ctx.OldToNew[V];

  // If this is the ext we will drop, return the wide value
  // of the op0.
  if (V == Ctx.Ext && isa<CastInst>(V))
    return getWideValue(Ctx.Ext->getOperand(0), Ctx, Ctx.Fill);

  auto LoadExtIt = Ctx.Plan.LoadsToExtend.find(V);
  if (LoadExtIt != Ctx.Plan.LoadsToExtend.end()) {
    auto Fill = LoadExtIt->second;
    Value *WideV = CreateExt(V, Fill);
    return WideV;
  }

  auto ExtOpIt = Ctx.Plan.ExternalOpsToExtend.find(V);
  if (ExtOpIt != Ctx.Plan.ExternalOpsToExtend.end()) {
    auto Fill = ExtOpIt->second;
    Value *WideV = CreateExt(V, Fill);
    return WideV;
  }

  if (Ctx.Plan.WideLeaves.contains(V))
    return V;

  if (auto *CI = dyn_cast<ConstantInt>(V))
    return createWideConstant(CI, Ctx, RequiredFill);

  auto I = dyn_cast<Instruction>(V);
  if (I && Ctx.Plan.InstsToReplaceWithOperand.contains(I)) {
    IntegerFillType OpFill = RequiredFill;
    // Widen the operand according the removed cast fillType.
    if (isa<ZExtInst>(I))
      OpFill = ZEROS;
    else if (isa<SExtInst>(I))
      OpFill = SIGN;
    return getWideValue(I->getOperand(0), Ctx, OpFill);
  }
  // Note this can break if we support vector types.
  if (V->getType() == Ctx.NewTy)
    return V;

  if (I && isa<ICmpInst>(I) && Ctx.Plan.InstsToPromote.contains(I)) {
    if (RequiredFill == SIGN) {
      return Builder.CreateSExt(I, Ctx.NewTy);
    } else if (RequiredFill == ZEROS || RequiredFill == ANYTHING) {
      return Builder.CreateZExt(I, Ctx.NewTy);
    }
    return nullptr;
  }

  if (I && Ctx.Plan.InstsToPromote.contains(I)) {
    // It will be promoted to WideTy.
    return I;
  }
  return nullptr;
}

Value *Rebuilder::createWideConstant(ConstantInt *C, GraphRewriteContext &Ctx,
                                     IntegerFillType Fill) {
  auto WideWidth = Ctx.NewTy->getIntegerBitWidth();

  if (Fill == ANYTHING)
    Fill = C->isNegative() ? SIGN : ZEROS;

  if (Fill == SIGN)
    return ConstantInt::get(Ctx.NewTy, C->getValue().sext(WideWidth));

  assert(Fill == ZEROS && " cannot widen constant with invalid fill");
  return ConstantInt::get(Ctx.NewTy, C->getValue().zext(WideWidth));
}

Value *Rebuilder::repairSourcePromoteSignedZExt(Value *WideV, CastInst *Ext,
                                                GraphRewriteContext &Ctx) {
  auto *ZExt = dyn_cast<ZExtInst>(Ext);
  if (!ZExt)
    return WideV;

  if (Ctx.Fill == ZEROS)
    return WideV;

  if (!Ctx.Plan.NeedsSourcePromoteZExtRepair && Ctx.Fill == SIGN) {
    if (ZExt->hasNonNeg())
      return WideV;

  }

  unsigned SrcWidth = Ctx.Plan.NarrowWidth;
  unsigned DstWidth = Ctx.Plan.WideWidth;

  APInt HighMask = APInt::getHighBitsSet(DstWidth, DstWidth - SrcWidth);
  SimplifyQuery SQ(*DL, DT, AC, Ext);

  if (MaskedValueIsZero(WideV, HighMask, SQ))
    return WideV;
  // Insert a Mask to the preserve zero on the upper bits
  APInt LowMask = APInt::getLowBitsSet(DstWidth, SrcWidth);
  return Builder.CreateAnd(WideV, ConstantInt::get(Ctx.NewTy, LowMask));
}

bool Rebuilder::canGetWidePlanValue(Value *V, Instruction *Cast,
                                    const ExtRewritePlan &Plan) {

  if (!V)
    return false;

  auto *I = dyn_cast<Instruction>(V);

  if (I && InstsToRemove.contains(I))
    return false;

  if (I && Plan.InstsToReplaceWithOperand.contains(I)) {
    // if we want to replace the cast, we must get the wide value
    // from the operand of the cast.
    return canGetWidePlanValue(I->getOperand(0), Cast, Plan);
  }

  Type *WideType = IntegerType::getIntNTy(Ctx, Plan.WideWidth);

  // For completeness
  if (V == Cast && isa<CastInst>(Cast))
    return canGetWidePlanValue(Cast->getOperand(0), Cast, Plan);

  if (V->getType() == WideType)
    return true;

  unsigned Width = V->getType()->getIntegerBitWidth();
  // To extend we should start from a smaller width than WideWidth.
  if (Plan.LoadsToExtend.contains(V) || Plan.ExternalOpsToExtend.contains(V))
    return Width <= Plan.WideWidth;

  if (Plan.WideLeaves.contains(V))
    return Width == Plan.WideWidth;

  // PromotedInsts will end up at the WideWidth ty.
  if (I && Plan.InstsToPromote.contains(I))
    return Width <= Plan.WideWidth;

  if (auto *C = dyn_cast<ConstantInt>(V))
    return C->getBitWidth() <= Plan.WideWidth;

  return false;
};

IntegerFillType Rebuilder::getRequiredFillForWideUse(Use *U,
                                                     GraphRewriteContext &Ctx) {
  auto It = Ctx.Plan.RequiredOperandFill.find(U);
  if (It != Ctx.Plan.RequiredOperandFill.end())
    return It->second;
  return getRequiredFillForWideValue(U->get(), Ctx);
}

IntegerFillType
Rebuilder::getRequiredFillForWideValue(Value *V, GraphRewriteContext &Ctx) {
  auto It = Ctx.Plan.RequiredFill.find(V);
  if (It != Ctx.Plan.RequiredFill.end())
    return It->second;
  return Ctx.Fill;
}

bool Rebuilder::canApplyWideGraphPlan(Instruction *Ext,
                                      const ExtRewritePlan &Plan) {
  if (!Plan.Source || InstsToRemove.contains(Ext) ||
      !Plan.Source->getType()->isIntegerTy(Plan.NarrowWidth))
    return false;

  if (!canGetWidePlanValue(Plan.Source, Ext, Plan))
    return false;

  auto *CI = dyn_cast<CastInst>(Ext);
  if (CI && CI->getOperand(0) != Plan.Source)
    return false;

  auto HandleUses = [&](Instruction *I) -> bool {
    for (Use &U : I->uses()) {
      // Check if something has been modified by an overlapping plan and bail.
      // This is possible because we collect all of the plans first.
      // And we do all the rewrites afterwards, selecting what is
      // considered best by each plan. Solving them together is way more
      // complex.
      auto *UI = dyn_cast<Instruction>(U.getUser());
      if (UI && !(Plan.InstsToPromote.contains(UI) && isWidenedOp(U)) &&
          llvm::none_of(Plan.BoundaryRewrites,
                        [&](const BoundaryRewrite &Rewrite) {
                          return Rewrite.Kind == RepairNarrowValue &&
                                 Rewrite.ExtUse == &U;
                        }) &&
          !((UI == Ext) && isa<CastInst>(Ext)) &&
          !(Plan.ExtsToReplaceWithOperand.contains(UI)) &&
          !(llvm::is_contained(Plan.InstsToRemove, UI)) &&
          !(InstsToRemove.contains(UI)))
        return false;
    }
    return true;
  };

  // Check if insts to promote have already been changed
  for (const auto &I : Plan.InstsToPromote) {

    for (auto &Op : I->operands()) {
      if (!isWidenedOp(Op))
        continue;

      // Phi incoming extensions are inserted before the pred's
      // terminator. An invoke produce its result only after
      // leaving its block. Inserting the extension before
      // will use that result before being defined.
      if (auto *Phi = dyn_cast<PHINode>(I)) {
        // Incoming extensions need an insertion point in the predecessor.
        if (!Phi->getIncomingBlock(Op.getOperandNo())->hasInsertionPt())
          return false;

        // These results are unavailable before their defining terminator.
        if (isa<InvokeInst, CallBrInst>(Op.get()) &&
            !Op->getType()->isIntegerTy(Plan.WideWidth))
          return false;
      }

      if (!canGetWidePlanValue(Op.get(), Ext, Plan))
        return false;
    }

    if (!isa<ICmpInst>(I) && !HandleUses(I))
      return false;
  }

  for (Instruction *I : Plan.InstsToReplaceWithOperand) {
    if (InstsToRemove.contains(I) || !HandleUses(I))
      return false;
  }

  // Similarly, check for any changes here and in the
  // later loops.
  for (const BoundaryRewrite &Rewrite : Plan.BoundaryRewrites) {
    if (Rewrite.Kind != RepairNarrowValue)
      continue;
    if (!Rewrite.ExtUse || !Rewrite.User || !Rewrite.ResultTy)
      return false;
    if (!Rewrite.OriginalValue)
      return false;
    if (Rewrite.ExtUse->get() != Rewrite.OriginalValue)
      return false;
    if (!canGetWidePlanValue(Rewrite.OriginalValue, Ext, Plan))
      return false;
  }
  for (auto I : Plan.ExtsToReplaceWithOperand) {
    if (InstsToRemove.contains(I))
      return false;

    auto *CI = cast<CastInst>(I);
    if (!CI->getDestTy()->isIntegerTy(Plan.WideWidth))
      return false;

    IntegerFillType OpFill =
        Plan.RequiredFill.lookup_or(CI->getOperand(0), UNDEFINED);

    if (auto *ZExt = dyn_cast<ZExtInst>(I);
        ZExt && OpFill == SIGN && !ZExt->hasNonNeg()) {
      SimplifyQuery SQ(*DL, DT, AC, ZExt);
      if (!isKnownNonNegative(ZExt->getOperand(0), SQ))
        return false;
    }

    if (!canGetWidePlanValue(CI->getOperand(0), Ext, Plan))
      return false;
  }

  return true;
}

bool Rebuilder::applyWideGraphPlan(Instruction *Ext,
                                   const ExtRewritePlan &Plan) {

  // Some other func may have already removed this ext.
  if (!canApplyWideGraphPlan(Ext, Plan))
    return false;

  unsigned WideWidth = Plan.WideWidth;
  auto WideType = Type::getIntNTy(Ctx, WideWidth);

  GraphRewriteContext WideCtx(Plan);
  WideCtx.Ext = Ext;
  WideCtx.NewTy = WideType;
  WideCtx.Fill = Plan.SourcePromoteFill;

  auto CanMaintainWrap = [&](Instruction *I, uint8_t Flag) -> bool {
    unsigned Opc = I->getOpcode();
    if (Opc != Instruction::Add && Opc != Instruction::Sub)
      return false;

    // The signed range requires NarrowWidth < WideWidth.
    // I's currentType is the NarrowWidth.
    if (I->getType()->getIntegerBitWidth() >= Plan.WideWidth)
      return false;

    auto Op0Fill = getRequiredFillForWideUse(&I->getOperandUse(0), WideCtx);
    if (Op0Fill == UNDEFINED)
      return false;
    auto Op1Fill = getRequiredFillForWideUse(&I->getOperandUse(1), WideCtx);
    if (Op1Fill == UNDEFINED)
      return false;

    if (Op0Fill != SIGN || Op1Fill != SIGN)
      return false;

    // if ops are sign extended in the narrow width
    // we have A, B ∈ [-2^(n-1), 2 ^(n-1) - 1]
    // So,
    // A+B ∈ [-2^(N), 2 ^ (n) - 2]
    // Similarly, for sub.
    if (Flag == llvm::OverflowingBinaryOperator::NoSignedWrap)
      return true;

    // TODO: handle unsigned wrap.
    return false;
  };

  SmallPtrSet<Instruction *, 8> NswInsts;
  for (auto *I : Plan.InstsToPromote) {
    if (I->getOpcode() == Instruction::ICmp)
      continue;
    // Capture possible nsw insts here before we rewrite operands of I.
    if (CanMaintainWrap(I, llvm::OverflowingBinaryOperator::NoSignedWrap))
      NswInsts.insert(I);

    I->mutateType(WideType);
  }

  for (Instruction *I : Plan.ExtsToReplaceWithOperand) {
    Builder.SetInsertPoint(I);
    IntegerFillType Fill = I->getOpcode() == Instruction::SExt ? SIGN : ZEROS;
    if (auto *ZExt = dyn_cast<ZExtInst>(I); ZExt) {
      auto OpFill = Plan.RequiredFill.lookup_or(ZExt->getOperand(0), UNDEFINED);
      if (OpFill == SIGN)
        Fill = SIGN;
    }
    Value *Replacement = getWideValue(I->getOperand(0), WideCtx, Fill);
    assert(Replacement && Replacement->getType() == I->getType() &&
           "Didn't find replacement or replacement with the intended type");

    I->replaceAllUsesWith(Replacement);
    InstsToRemove.insert(I);
  }

  // Preserve shared incoming values for duplicate predecessor edges
  // Otherwise we might create an extension on the same value twice
  // from the same block.
  // PHI entries for the same predecessor must reference the same SSA value.
  using PhiWideOpKey = std::tuple<BasicBlock *, Value *, IntegerFillType>;
  SmallMapVector<PhiWideOpKey, Value *, 8> PhiWideOps;
  for (auto *I : Plan.InstsToPromote) {
    for (auto [OpIdx, OpUse] : enumerate(I->operands())) {

      if (!isWidenedOp(OpUse))
        continue;

      auto IsPhiOp = I->getOpcode() == Instruction::PHI;
      BasicBlock *IncomingBB = nullptr;
      if (auto *Phi = dyn_cast<PHINode>(I)) {

        IncomingBB = Phi->getIncomingBlock(OpIdx);
        Builder.SetInsertPoint(IncomingBB->getTerminator());
        Builder.SetCurrentDebugLocation(Phi->getDebugLoc());

      } else {
        Builder.SetInsertPoint(I);
        Builder.SetCurrentDebugLocation(I->getDebugLoc());
      }
      IntegerFillType OpFill = getRequiredFillForWideUse(&OpUse, WideCtx);
      Value *OldOp = OpUse.get();
      Value *WideOp = nullptr;
      if (IsPhiOp) {
        auto [It, Inserted] = PhiWideOps.try_emplace(
            PhiWideOpKey{IncomingBB, OldOp, OpFill}, nullptr);
        if (Inserted) {
          // if it was inserted, store the Wide Value for the Op
          // so we don't need to create it again
          It->second = getWideValue(OldOp, WideCtx, OpFill);
        }
        WideOp = It->second;
      } else {
        WideOp = getWideValue(OldOp, WideCtx, OpFill);
      }
      assert(WideOp && "wide graph plan has an unsupported operand");

      OpUse.set(WideOp);
    }

    // After widening all flags must be dropped
    // check if we can maybe preserve exact.
    // TODO: try to reconstruct the flags
    I->dropPoisonGeneratingAnnotations();
    if (NswInsts.contains(I))
      I->setHasNoSignedWrap();
  }

  for (const BoundaryRewrite &Rewrite : Plan.BoundaryRewrites) {
    // At wide graph we only repair values that are widened
    // but they have a use that still needs the narrow type.
    if (Rewrite.Kind != RepairNarrowValue)
      continue;
    assert(Rewrite.ExtUse && Rewrite.User && Rewrite.ResultTy &&
           "Didn't find appropriate Rewrite");

    assert(Rewrite.ResultTy->isIntegerTy() &&
           "Found non int ty but it's not supported");
    assert(Rewrite.ResultTy->getScalarSizeInBits() < Plan.WideWidth &&
           "Found wide rewrite");

    Builder.SetInsertPoint(Rewrite.User);

    Builder.SetCurrentDebugLocation(Rewrite.User->getDebugLoc());

    Value *OldV = Rewrite.OriginalValue;
    IntegerFillType VFill = getRequiredFillForWideValue(OldV, WideCtx);
    // We need to promote the Wide Value but a use requires the same Value
    // at Narrow Width, so we insert a truncate to preserver correctness.
    Value *WideV = getWideValue(OldV, WideCtx, VFill);
    assert(WideV != nullptr && "Couldn't get wide value on Boundary");

    // We can set Nsw if it's a free signed repair.
    bool IsNsw =
        hasFreeSignedRepair(Rewrite, Plan.NarrowWidth, Plan.RequiredFill);

    if (auto Trunc = dyn_cast<TruncInst>(Rewrite.OriginalValue))
      IsNsw |= Trunc->hasNoSignedWrap() && Trunc->getOperand(0) == WideV &&
               Trunc->getType() == Rewrite.ResultTy;

    Value *Repair = WideV;
    if (WideV->getType() != Rewrite.ResultTy)
      Repair = Builder.CreateTrunc(WideV, Rewrite.ResultTy, "", false, IsNsw);

    // Repair the specific user to narrowTy.
    Rewrite.ExtUse->set(Repair);
  }

  if (auto *Cast = dyn_cast<CastInst>(Ext)) {
    Builder.SetInsertPoint(Cast);
    Builder.SetCurrentDebugLocation(Cast->getDebugLoc());
    auto ExtReplacement = getWideValue(Cast, WideCtx, WideCtx.Fill);
    assert(ExtReplacement != nullptr && "Couldn't get wide value on Extension");
    // if it's a zext we might need a repair if the G Source FillType is Sign.
    ExtReplacement =
        repairSourcePromoteSignedZExt(ExtReplacement, Cast, WideCtx);
    Cast->replaceAllUsesWith(ExtReplacement);
    InstsToRemove.insert(Cast);
  }
  for (auto I : Plan.InstsToRemove) {
    InstsToRemove.insert(I);
  }

  return true;
}

bool Rebuilder::applyPlan(Instruction *Ext, const ExtRewritePlan &Plan) {

  bool Changed = false;
  switch (Plan.Kind) {
  case ExtStrategy::PromoteSource:
    Changed = applyWideGraphPlan(Ext, Plan);
    break;
  case ExtStrategy::KeepExt:
    // we just keep this extension.
    Changed = false;
    break;
  default:
    llvm_unreachable("unknown extension rewriting strategy");
  }
  return Changed;
}

bool Rebuilder::eraseMarkedInstructions() {

  bool Changed = false;

  if (InstsToRemove.empty())
    return false;

  for (Instruction *I : InstsToRemove) {
    I->dropAllReferences();
  }
  for (Instruction *I : InstsToRemove) {

    I->eraseFromParent();
    Changed = true;
  }
  InstsToRemove.clear();
  return Changed;
}

bool WideningIntegerArithmetic::run(Function &F, const TargetLowering *TLI,
                                    const TargetTransformInfo *TTI,
                                    const DataLayout *DL, LoopInfo *LI,
                                    DominatorTree *DT, AssumptionCache *AC,
                                    ArrayRef<Instruction *> RewriteCandidates) {
  auto &FBB = F.getEntryBlock();
  if (FBB.empty()) {
    return false;
  }
  this->TLI = TLI;
  this->TTI = TTI;
  this->DL = DL;
  this->LI = LI;
  this->Ctx = &F.getContext();
  this->DT = DT;
  this->AC = AC;
  setFillType((&*(FBB.begin())->getType()));
  // NOTE: Forward Analysis to get Candidate Widths, see Widening Integer
  // Arithmetic Paper or overview in this file for a shorter description.
  bool ForwardAnalysisComputed = false;
  auto EnsureWiaAnalysis = [&]() {
    if (ForwardAnalysisComputed)
      return;

    ForwardAnalysisComputed = true;
    visitWidening(F);
  };

  auto HasAppropriateSolution = [&](Value *V, unsigned Width,
                                    IntegerFillType Fill) {
    if (Fill == ANYTHING && V->getType()->isIntegerTy(Width))
      return true;

    EnsureWiaAnalysis();
    return hasPromotionSolution(V, Width, Fill);
  };

  auto ChooseOpsFills = [&](Instruction *I, IntegerFillType ResultFill,
                            SmallVectorImpl<IntegerFillType> &OpsFills,
                            SmallVectorImpl<FillTuple> *GeneratedTuples =
                                nullptr) {
    return chooseFillTuple(I, ResultFill, OpsFills, GeneratedTuples);
  };

  auto GetExtMaterializationCost = [&](Type *SrcTy, Type *DstTy,
                                       IntegerFillType Fill) {
    return getExtTTICost(SrcTy, DstTy, Fill);
  };

  auto IsZExtFree = [&](Type *SrcTy, Type *DstTy) {
    return TLI && TLI->isZExtFree(SrcTy, DstTy);
  };

  auto IsExtFree = [&](Instruction *I) { return TLI && TLI->isExtFree(I); };

  auto GetKnownBitsCached = [&](Value *V, KnownBits &KB) {
    getKnownBitsCached(V, KB);
  };

  auto IsKnownNonNeg = [&](Value *V) { return isKnownNonNeg(V); };
  WIAInfo WiaInfo = {HasAppropriateSolution,
                     ChooseOpsFills,
                     GetExtMaterializationCost,
                     IsZExtFree,
                     IsExtFree,
                     GetKnownBitsCached,
                     IsKnownNonNeg};

  bool OptimizeForSize = F.hasMinSize();
  ExtRewritePlanner Planner(TTI, TLI, DL, LI, WiaInfo, *Ctx, OptimizeForSize);
  Rebuilder Rewriter(*F.getParent(), DL, DT, AC);
  bool Changed = false;

  // After WIA, we have new widths per value
  // we can use that for the planner.
  // Do not apply each plan straight away, this can cause
  // bugs to the DemandedBits Analysis.
  SmallVector<ExtRewritePlan, 16> RewritePlans;
  {
    for (Instruction *Root : RewriteCandidates) {
      if (auto Plan = Planner.analyze(Root))
        RewritePlans.emplace_back(std::move(*Plan));
    }
  }

  for (const ExtRewritePlan &RewritePlan : RewritePlans) {

    bool ChangedOnce = Rewriter.applyPlan(RewritePlan.Ext, RewritePlan);
    if (ChangedOnce)
      Changed = true;
  }

  Changed |= Rewriter.eraseMarkedInstructions();

  clearTables();

  return Changed;
}

namespace {

class WideningIntegerArithmeticLegacy : public FunctionPass {
public:
  static char ID;

  WideningIntegerArithmeticLegacy() : FunctionPass(ID) {}

  StringRef getPassName() const override {
    return "WideningIntegerArithmeticLegacy";
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<TargetPassConfig>();
    AU.addRequired<TargetTransformInfoWrapperPass>();
    AU.addRequired<LoopInfoWrapperPass>();
    AU.addRequired<DominatorTreeWrapperPass>();
    AU.addRequired<AssumptionCacheTracker>();
    AU.setPreservesCFG();
  }

  bool runOnFunction(Function &F) override {
    if (skipFunction(F) || !F.hasMinSize())
      return false;

    SmallVector<Instruction *, 16> RewriteCandidates;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (isWIARoot(I))
          RewriteCandidates.push_back(&I);

    if (RewriteCandidates.empty())
      return false;

    auto &TPC = getAnalysis<TargetPassConfig>();
    auto *TM = &TPC.getTM<TargetMachine>();
    const auto *DL = &F.getParent()->getDataLayout();
    const auto *TLI = TM->getSubtargetImpl(F)->getTargetLowering();

    auto &TTI = getAnalysis<TargetTransformInfoWrapperPass>().getTTI(F);
    auto &LI = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
    auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
    auto &AC = getAnalysis<AssumptionCacheTracker>().getAssumptionCache(F);

    WideningIntegerArithmetic WIA;
    return WIA.run(F, TLI, &TTI, DL, &LI, &DT, &AC, RewriteCandidates);
  }
};

} // end anonymous namespace

char WideningIntegerArithmeticLegacy::ID = 0;

INITIALIZE_PASS_BEGIN(WideningIntegerArithmeticLegacy, DEBUG_TYPE,
                      "WideningIntegerArithmeticLegacy", false, false)
INITIALIZE_PASS_DEPENDENCY(TargetPassConfig)
INITIALIZE_PASS_DEPENDENCY(TargetTransformInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LoopInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(DominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(AssumptionCacheTracker)
INITIALIZE_PASS_END(WideningIntegerArithmeticLegacy, DEBUG_TYPE,
                    "WideningIntegerArithmeticLegacy", false, false)

FunctionPass *llvm::createWideningIntegerArithmeticLegacyPass() {
  return new WideningIntegerArithmeticLegacy();
}

PreservedAnalyses WIAPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (!TM || (OnlyMinSize && !F.hasMinSize()))
    return PreservedAnalyses::all();

  SmallVector<Instruction *, 16> RewriteCandidates;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (isWIARoot(I))
        RewriteCandidates.push_back(&I);

  if (RewriteCandidates.empty())
    return PreservedAnalyses::all();

  const auto *DL = &F.getParent()->getDataLayout();
  const auto *TLI = TM->getSubtargetImpl(F)->getTargetLowering();
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &AC = AM.getResult<AssumptionAnalysis>(F);

  bool Changed;
  WideningIntegerArithmetic WIA;
  Changed = WIA.run(F, TLI, &TTI, DL, &LI, &DT, &AC, RewriteCandidates);
  if (!Changed)
    return PreservedAnalyses::all();

  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}

bool llvm::isWIADisabled() { return DisableWIA; }
