//===- CFFunctionInstrumentation.cpp - Summarise CF function results -----===//
//
// Instruments every function reported by CFFunctionAnalysis whose result has
// integer content, so that, at run time, it records a summary of its return
// values: the call count and up to CFF_MAX_VALUES distinct values.
//
// A result is recorded as up to CFF_MAX_LEAVES 64-bit "leaves": a scalar
// integer is one leaf; structs and arrays (returned by value, or through an
// sret argument) contribute their scalar fields in order; integers wider than
// 64 bits are split into 64-bit chunks and floating-point values are recorded
// as their bits. Pointers are skipped (addresses mean nothing across runs).
// Each leaf is ANDed with a per-slot mask (all ones unless CFF_MASK sets
// one), and the fast path compares a 64-bit hash of the leaves, which for a
// single leaf is the leaf itself. The bookkeeping lives in a
// per-function slot; an inline fast path updates it and only calls the
// runtime (__cff_record_slow_v3, CFFunctionInstrumentation/runtime/cff_runtime.c)
// on the first call or when a new value shows up. The runtime writes one line
// per function at process exit, so no I/O happens on the hot path.
//
// Overrides (CFF_OVERRIDE, for the lattice experiments): a result that is a
// single integer of at most 64 bits returned by value can be replaced at run
// time. After recording, if slot->override is set (by the runtime, at the
// first call, for functions named in the CFF_OVERRIDE file), the return
// value is replaced by __cff_override(slot, value): the runtime returns the
// new masked value, the bits outside the mask keep their original value.
// The recorded summary always holds the original value.
//
// In sequence mode (runtime flag __cff_sequence_mode, set from CFF_SEQUENCE=1)
// the fast path calls the runtime on every return, which appends a compact
// record to an in-memory buffer so the exact sequence of results is kept.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Utils/CFFunctionInstrumentation.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/MDBuilder.h"

using namespace llvm;

#define DEBUG_TYPE "cffunction-instrumentation"

// Must match CFF_MAX_VALUES and struct cff_slot in cff_runtime.c.
static constexpr unsigned CFFMaxValues = 8;
static constexpr unsigned CFFMaxLeaves = 8;
// Multiplier of the leaf hash; must match CFF_HASH_MUL in cff_runtime.c.
static constexpr uint64_t CFFHashMul = 0x100000001b3ULL;
static constexpr int32_t CFFStateUnseen = 0;
static constexpr int32_t CFFStateDone = 3;
static constexpr int32_t CFFStateDisabled = 4;

namespace {
// Field indices of struct cff_slot.
enum SlotField : unsigned {
  First = 0,
  Calls = 1,
  State = 2,
  NumValues = 3,
  Name = 4,
  Next = 5,
  Values = 6,
  Id = 7,
  LeafValues = 8,
  NumLeaves = 9,
  Reserved = 10,
  Override = 11,
  Padding = 12,
  Masks = 13
};
} // namespace

// The slot type for a result with \p NumLeaves leaves; the trailing mask
// array is a flexible array member on the runtime side.
static StructType *getSlotType(LLVMContext &Ctx, unsigned NumLeaves) {
  Type *I64 = Type::getInt64Ty(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *Ptr = PointerType::get(Ctx, 0);
  return StructType::get(Ctx, {I64, I64, I32, I32, Ptr, Ptr,
                               ArrayType::get(I64, CFFMaxValues), I64, Ptr,
                               I32, I32, I32, I32,
                               ArrayType::get(I64, NumLeaves)});
}

static GlobalVariable *createSlot(Module &M, Function &F, StructType *SlotTy,
                                  unsigned NumLeaves) {
  LLVMContext &Ctx = M.getContext();
  // "<function>\t<module>", as printed by the runtime.
  Constant *NameInit = ConstantDataArray::getString(
      Ctx, (F.getName() + "\t" + M.getName()).str());
  auto *NameGV = new GlobalVariable(M, NameInit->getType(), /*isConstant=*/true,
                                    GlobalValue::PrivateLinkage, NameInit,
                                    "__cff_name." + F.getName());
  NameGV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);

  Type *I64 = Type::getInt64Ty(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Constant *Null = ConstantPointerNull::get(PointerType::get(Ctx, 0));
  Constant *Init = ConstantStruct::get(
      SlotTy,
      {ConstantInt::get(I64, 0), ConstantInt::get(I64, 0),
       ConstantInt::get(I32, CFFStateUnseen), ConstantInt::get(I32, 0), NameGV,
       Null,
       ConstantAggregateZero::get(SlotTy->getElementType(SlotField::Values)),
       ConstantInt::get(I64, 0), Null, ConstantInt::get(I32, NumLeaves),
       ConstantInt::get(I32, 0), ConstantInt::get(I32, 0),
       ConstantInt::get(I32, 0),
       ConstantArray::get(
           cast<ArrayType>(SlotTy->getElementType(SlotField::Masks)),
           SmallVector<Constant *, CFFMaxLeaves>(
               NumLeaves, ConstantInt::get(I64, -1, /*IsSigned=*/true)))});
  return new GlobalVariable(M, SlotTy, /*isConstant=*/false,
                            GlobalValue::InternalLinkage, Init,
                            "__cff_slot." + F.getName());
}

namespace {
// One recorded 64-bit piece of a result.
struct Leaf {
  SmallVector<unsigned, 4> Path; // extractvalue / GEP indices into the result
  Type *Ty;                      // the scalar at Path
  unsigned Chunk;                // 64-bit chunk, for integers wider than 64
};
} // namespace

// Collect the leaves of \p T in field order, at most CFFMaxLeaves.
static void collectLeaves(Type *T, SmallVectorImpl<unsigned> &Path,
                          SmallVectorImpl<Leaf> &Leaves) {
  if (Leaves.size() >= CFFMaxLeaves)
    return;
  if (auto *ST = dyn_cast<StructType>(T)) {
    for (unsigned I = 0, E = ST->getNumElements(); I != E; ++I) {
      // Clang spells explicit padding as byte arrays in packed structs
      // (e.g. APInt is <{ i64, i32, [4 x i8] }>); their contents are
      // undefined, so they would make equal results look different.
      auto *AT = dyn_cast<ArrayType>(ST->getElementType(I));
      if (ST->isPacked() && AT && AT->getElementType()->isIntegerTy(8))
        continue;
      Path.push_back(I);
      collectLeaves(ST->getElementType(I), Path, Leaves);
      Path.pop_back();
    }
  } else if (auto *AT = dyn_cast<ArrayType>(T)) {
    for (uint64_t I = 0, E = AT->getNumElements();
         I != E && Leaves.size() < CFFMaxLeaves; ++I) {
      Path.push_back(I);
      collectLeaves(AT->getElementType(), Path, Leaves);
      Path.pop_back();
    }
  } else if (auto *IT = dyn_cast<IntegerType>(T)) {
    for (unsigned C = 0, E = (IT->getBitWidth() + 63) / 64;
         C != E && Leaves.size() < CFFMaxLeaves; ++C)
      Leaves.push_back({SmallVector<unsigned, 4>(Path.begin(), Path.end()), T, C});
  } else if (T->isHalfTy() || T->isBFloatTy() || T->isFloatTy() ||
             T->isDoubleTy()) {
    Leaves.push_back({SmallVector<unsigned, 4>(Path.begin(), Path.end()), T, 0});
  }
  // Pointers, vectors, x86_fp80, fp128, ...: not recorded.
}

// The leaf as an i64: i1 zero-extended, other integers sign-extended (wide
// integers: the chunk's 64 bits), floating point as its bits.
static Value *leafToI64(IRBuilder<> &B, Value *V, const Leaf &L) {
  Type *I64 = B.getInt64Ty();
  if (L.Ty->isFloatingPointTy())
    return B.CreateZExt(
        B.CreateBitCast(V, B.getIntNTy(L.Ty->getPrimitiveSizeInBits().getFixedValue())), I64);
  unsigned Width = L.Ty->getIntegerBitWidth();
  if (Width == 1)
    return B.CreateZExt(V, I64);
  if (Width <= 64)
    return B.CreateSExt(V, I64);
  if (L.Chunk)
    V = B.CreateLShr(V, uint64_t(L.Chunk) * 64);
  return B.CreateTrunc(V, I64);
}

// Where a function's result lives: its return value, or its sret argument.
struct ResultInfo {
  Type *Ty = nullptr;           // the result type
  Argument *SRet = nullptr;     // the sret argument, if the result is in memory
  SmallVector<Leaf, CFFMaxLeaves> Leaves;
};

static ResultInfo getResultInfo(Function &F) {
  ResultInfo R;
  if (!F.getReturnType()->isVoidTy()) {
    R.Ty = F.getReturnType();
  } else {
    for (Argument &A : F.args())
      if (A.hasStructRetAttr()) {
        R.SRet = &A;
        R.Ty = A.getParamStructRetType();
        break;
      }
  }
  if (R.Ty) {
    SmallVector<unsigned, 4> Path;
    collectLeaves(R.Ty, Path, R.Leaves);
  }
  return R;
}

// The value of leaf \p L of the result returned by \p RI.
static Value *loadLeaf(IRBuilder<> &B, const ResultInfo &R, ReturnInst *RI,
                       const Leaf &L) {
  Value *V;
  if (R.SRet) {
    SmallVector<Value *, 5> Idx{B.getInt32(0)};
    for (unsigned I : L.Path)
      Idx.push_back(B.getInt32(I));
    V = B.CreateLoad(L.Ty, B.CreateInBoundsGEP(R.Ty, R.SRet, Idx));
  } else {
    V = RI->getReturnValue();
    if (!L.Path.empty())
      V = B.CreateExtractValue(V, L.Path);
  }
  return leafToI64(B, V, L);
}

static void instrumentReturn(ReturnInst *RI, const ResultInfo &R,
                             GlobalVariable *Slot, StructType *SlotTy,
                             AllocaInst *LeafBuf, FunctionCallee RecordSlow,
                             FunctionCallee Override,
                             GlobalVariable *SequenceMode, MDNode *Unlikely) {
  IRBuilder<> B(RI);
  Type *I64 = B.getInt64Ty();

  // Masked leaves, and their hash: h = l0, then h = (h ^ li) * CFFHashMul.
  SmallVector<Value *, CFFMaxLeaves> Leaves;
  Value *Val = nullptr;
  Value *Raw0 = nullptr; // leaf 0 before masking
  for (unsigned I = 0, E = R.Leaves.size(); I != E; ++I) {
    Value *MaskPtr = B.CreateInBoundsGEP(
        SlotTy, Slot, {B.getInt32(0), B.getInt32(SlotField::Masks),
                       B.getInt32(I)});
    Value *Raw = loadLeaf(B, R, RI, R.Leaves[I]);
    if (!I)
      Raw0 = Raw;
    Value *L = B.CreateAnd(Raw, B.CreateLoad(I64, MaskPtr));
    Leaves.push_back(L);
    Val = I ? B.CreateMul(B.CreateXor(Val, L), B.getInt64(CFFHashMul)) : L;
  }

  // slot->calls++ (racy by design: an approximate count is enough).
  Value *CallsPtr = B.CreateStructGEP(SlotTy, Slot, SlotField::Calls);
  B.CreateStore(B.CreateAdd(B.CreateLoad(I64, CallsPtr), B.getInt64(1)),
                CallsPtr);

  // if (state != DISABLED &&
  //     (sequence_mode ||
  //      (state != DONE && (state == UNSEEN || val != first))))
  //   slow(slot, val, leaves)
  // DISABLED: not selected at run time (CFF_SELECT) or tracing off.
  Value *State =
      B.CreateLoad(B.getInt32Ty(), B.CreateStructGEP(SlotTy, Slot, SlotField::State));
  Value *First = B.CreateLoad(I64, B.CreateStructGEP(SlotTy, Slot, SlotField::First));
  Value *NotDone = B.CreateICmpNE(State, B.getInt32(CFFStateDone));
  Value *Unseen = B.CreateICmpEQ(State, B.getInt32(CFFStateUnseen));
  Value *Differs = B.CreateICmpNE(Val, First);
  Value *Summary = B.CreateAnd(NotDone, B.CreateOr(Unseen, Differs));
  Value *Sequence = B.CreateICmpNE(
      B.CreateLoad(B.getInt32Ty(), SequenceMode), B.getInt32(0));
  Value *Enabled = B.CreateICmpNE(State, B.getInt32(CFFStateDisabled));
  Value *NeedSlow = B.CreateAnd(Enabled, B.CreateOr(Sequence, Summary));

  Instruction *Then = SplitBlockAndInsertIfThen(NeedSlow, RI, false, Unlikely);
  IRBuilder<> TB(Then);
  // A single leaf is the value itself; more leaves go through a buffer.
  Value *LeafArg = ConstantPointerNull::get(TB.getPtrTy());
  if (LeafBuf) {
    for (unsigned I = 0, E = Leaves.size(); I != E; ++I)
      TB.CreateStore(Leaves[I],
                     TB.CreateConstInBoundsGEP2_32(LeafBuf->getAllocatedType(),
                                                   LeafBuf, 0, I));
    LeafArg = LeafBuf;
  }
  CallInst *CI = TB.CreateCall(RecordSlow, {Slot, Val, LeafArg});
  CI->addFnAttr(Attribute::Cold);

  if (!Override)
    return;
  // if (slot->override)
  //   ret = (raw & ~mask) | (__cff_override(slot, raw & mask) & mask)
  IRBuilder<> OB(RI);
  Value *Ov = OB.CreateLoad(
      OB.getInt32Ty(), OB.CreateStructGEP(SlotTy, Slot, SlotField::Override));
  Instruction *OvThen = SplitBlockAndInsertIfThen(
      OB.CreateICmpNE(Ov, OB.getInt32(0)), RI, false, Unlikely);
  BasicBlock *Head = OvThen->getParent()->getSinglePredecessor();
  IRBuilder<> VB(OvThen);
  Value *Mask = VB.CreateLoad(
      I64, VB.CreateInBoundsGEP(SlotTy, Slot,
                                {VB.getInt32(0), VB.getInt32(SlotField::Masks),
                                 VB.getInt32(0)}));
  // Mask again: on the first call Val used the default mask, the slow path
  // has applied CFF_MASK since.
  Value *New = VB.CreateCall(Override, {Slot, VB.CreateAnd(Raw0, Mask)});
  Value *Merged = VB.CreateOr(VB.CreateAnd(Raw0, VB.CreateNot(Mask)),
                              VB.CreateAnd(New, Mask));
  Value *RetV = RI->getReturnValue();
  Value *NewRet = VB.CreateTrunc(Merged, RetV->getType());
  PHINode *Phi = PHINode::Create(RetV->getType(), 2, "cff.ret",
                                 &RI->getParent()->front());
  Phi->addIncoming(RetV, Head);
  Phi->addIncoming(NewRet, OvThen->getParent());
  RI->setOperand(0, Phi);
}

PreservedAnalyses
CFFunctionInstrumentationPass::run(Module &M, ModuleAnalysisManager &AM) {
  CFFunctionAnalysisInfo CalledFunctions = AM.getResult<CFFunctionAnalysis>(M);
  LLVM_DEBUG(for (auto &F : CalledFunctions) {
    dbgs() << "Called function: " << F << "\n";
  });

  LLVMContext &Ctx = M.getContext();
  FunctionCallee RecordSlow = M.getOrInsertFunction(
      "__cff_record_slow_v3",
      FunctionType::get(Type::getVoidTy(Ctx),
                        {PointerType::get(Ctx, 0), Type::getInt64Ty(Ctx),
                         PointerType::get(Ctx, 0)},
                        false));
  FunctionCallee OverrideFn = M.getOrInsertFunction(
      "__cff_override",
      FunctionType::get(Type::getInt64Ty(Ctx),
                        {PointerType::get(Ctx, 0), Type::getInt64Ty(Ctx)},
                        false));
  auto *SequenceMode = cast<GlobalVariable>(
      M.getOrInsertGlobal("__cff_sequence_mode", Type::getInt32Ty(Ctx)));
  MDNode *Unlikely = MDBuilder(Ctx).createBranchWeights(1, 1000);

  // Lines for traced_functions.txt, appended in one locked write at the end.
  std::string Traced;
  raw_string_ostream TracedOS(Traced);
  bool Changed = false;

  for (Function &F : M) {
    if (F.isDeclaration() || !CalledFunctions.count(F.getName()))
      continue;
    ResultInfo R = getResultInfo(F);
    if (R.Leaves.empty())
      continue;

    // A musttail call must stay directly before its return.
    SmallVector<ReturnInst *, 4> Returns;
    bool MustTail = false;
    for (BasicBlock &BB : F)
      if (auto *RI = dyn_cast<ReturnInst>(BB.getTerminator())) {
        Returns.push_back(RI);
        MustTail |= BB.getTerminatingMustTailCall() != nullptr;
      }
    if (Returns.empty() || MustTail)
      continue;

    LLVM_DEBUG(dbgs() << "Instrumenting " << F.getName() << " ("
                      << R.Leaves.size() << " leaves)\n");
    TracedOS << F.getName() << " instrumented in " << M.getName() << "\n";

    unsigned NumLeaves = R.Leaves.size();
    StructType *SlotTy = getSlotType(Ctx, NumLeaves);
    GlobalVariable *Slot = createSlot(M, F, SlotTy, NumLeaves);
    AllocaInst *LeafBuf = nullptr;
    if (NumLeaves > 1) {
      IRBuilder<> EB(&*F.getEntryBlock().getFirstInsertionPt());
      LeafBuf = EB.CreateAlloca(ArrayType::get(EB.getInt64Ty(), NumLeaves),
                                nullptr, "cff.leaves");
    }
    // Overridable: one integer leaf of at most 64 bits, returned by value.
    bool CanOverride = !R.SRet && NumLeaves == 1 && R.Ty->isIntegerTy() &&
                       R.Ty->getIntegerBitWidth() <= 64;
    for (ReturnInst *RI : Returns)
      instrumentReturn(RI, R, Slot, SlotTy, LeafBuf, RecordSlow,
                       CanOverride ? OverrideFn : FunctionCallee(),
                       SequenceMode, Unlikely);
    Changed = true;
  }

  TracedOS.flush();
  if (std::error_code EC = appendToSharedFile("traced_functions.txt", Traced))
    errs() << "Error: cannot write traced_functions.txt: " << EC.message()
           << "\n";

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
