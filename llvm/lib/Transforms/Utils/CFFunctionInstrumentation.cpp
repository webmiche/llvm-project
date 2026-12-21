//===- CFFunctionInstrumentation.cpp - Summarise CF function results -----===//
//
// Instruments every integer-returning function reported by CFFunctionAnalysis
// so that, at run time, it records a summary of its return values: the call
// count and up to CFF_MAX_VALUES distinct values. The bookkeeping lives in a
// per-function slot; an inline fast path updates it and only calls the
// runtime (__cff_record_slow, CFFunctionInstrumentation/runtime/cff_runtime.c)
// on the first call or when a new value shows up. The runtime writes one line
// per function at process exit, so no I/O happens on the hot path.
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
  Id = 7
};
} // namespace

static StructType *getSlotType(LLVMContext &Ctx) {
  Type *I64 = Type::getInt64Ty(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *Ptr = PointerType::get(Ctx, 0);
  return StructType::get(Ctx, {I64, I64, I32, I32, Ptr, Ptr,
                               ArrayType::get(I64, CFFMaxValues), I64});
}

static GlobalVariable *createSlot(Module &M, Function &F, StructType *SlotTy) {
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
  Constant *Init = ConstantStruct::get(
      SlotTy,
      {ConstantInt::get(I64, 0), ConstantInt::get(I64, 0),
       ConstantInt::get(I32, CFFStateUnseen), ConstantInt::get(I32, 0), NameGV,
       ConstantPointerNull::get(PointerType::get(Ctx, 0)),
       ConstantAggregateZero::get(SlotTy->getElementType(SlotField::Values)),
       ConstantInt::get(I64, 0)});
  return new GlobalVariable(M, SlotTy, /*isConstant=*/false,
                            GlobalValue::InternalLinkage, Init,
                            "__cff_slot." + F.getName());
}

static void instrumentReturn(ReturnInst *RI, GlobalVariable *Slot,
                             StructType *SlotTy, FunctionCallee RecordSlow,
                             GlobalVariable *SequenceMode, MDNode *Unlikely) {
  Value *RetVal = RI->getReturnValue();
  IRBuilder<> B(RI);
  Type *I64 = B.getInt64Ty();

  // Booleans are recorded as 0/1, other integers sign-extended.
  Value *Val = RetVal->getType()->isIntegerTy(1) ? B.CreateZExt(RetVal, I64)
                                                 : B.CreateSExtOrTrunc(RetVal, I64);

  // slot->calls++ (racy by design: an approximate count is enough).
  Value *CallsPtr = B.CreateStructGEP(SlotTy, Slot, SlotField::Calls);
  B.CreateStore(B.CreateAdd(B.CreateLoad(I64, CallsPtr), B.getInt64(1)),
                CallsPtr);

  // if (state != DISABLED &&
  //     (sequence_mode ||
  //      (state != DONE && (state == UNSEEN || val != first))))
  //   slow(slot, val)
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
  CallInst *CI = TB.CreateCall(RecordSlow, {Slot, Val});
  CI->addFnAttr(Attribute::Cold);
}

PreservedAnalyses
CFFunctionInstrumentationPass::run(Module &M, ModuleAnalysisManager &AM) {
  CFFunctionAnalysisInfo CalledFunctions = AM.getResult<CFFunctionAnalysis>(M);
  LLVM_DEBUG(for (auto &F : CalledFunctions) {
    dbgs() << "Called function: " << F << "\n";
  });

  LLVMContext &Ctx = M.getContext();
  StructType *SlotTy = getSlotType(Ctx);
  FunctionCallee RecordSlow = M.getOrInsertFunction(
      "__cff_record_slow",
      FunctionType::get(Type::getVoidTy(Ctx),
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
    auto *RetTy = dyn_cast<IntegerType>(F.getReturnType());
    if (!RetTy || RetTy->getBitWidth() > 64)
      continue;

    SmallVector<ReturnInst *, 4> Returns;
    for (BasicBlock &BB : F)
      if (auto *RI = dyn_cast<ReturnInst>(BB.getTerminator()))
        Returns.push_back(RI);
    if (Returns.empty())
      continue;

    LLVM_DEBUG(dbgs() << "Instrumenting " << F.getName() << "\n");
    TracedOS << F.getName() << " instrumented in " << M.getName() << "\n";

    GlobalVariable *Slot = createSlot(M, F, SlotTy);
    for (ReturnInst *RI : Returns)
      instrumentReturn(RI, Slot, SlotTy, RecordSlow, SequenceMode, Unlikely);
    Changed = true;
  }

  TracedOS.flush();
  if (std::error_code EC = appendToSharedFile("traced_functions.txt", Traced))
    errs() << "Error: cannot write traced_functions.txt: " << EC.message()
           << "\n";

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
