#include "llvm/Analysis/CFFunctionAnalysis.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdlib>

using namespace llvm;

#define DEBUG_TYPE "cffunction-analysis"

// Optional list of functions to treat as CF functions instead of running the
// analysis, e.g. to instrument only a subset at build time. It is only used
// when given explicitly; nothing is read from the current directory.
static cl::opt<std::string> CFFunctionList(
    "cffunction-list", cl::Hidden, cl::value_desc("file"),
    cl::desc("Use the functions listed in <file> (first token of each line) "
             "as CF functions instead of analysing the module. Overrides "
             "the CFF_FUNCTION_LIST environment variable."));

// Provide a definition for the static object used to identify passes.
AnalysisKey CFFunctionAnalysis::Key;

std::error_code llvm::appendToSharedFile(StringRef Path, StringRef Data) {
  if (Data.empty())
    return std::error_code();
  int FD;
  if (std::error_code EC = sys::fs::openFileForWrite(
          Path, FD, sys::fs::CD_OpenAlways, sys::fs::OF_Append))
    return EC;
  raw_fd_ostream OS(FD, /*shouldClose=*/true, /*unbuffered=*/true);
  if (std::error_code EC = sys::fs::lockFile(FD))
    return EC;
  // Unbuffered: the whole module's output goes out in one write, under the
  // lock, at the end of the file (O_APPEND).
  OS << Data;
  std::error_code EC = OS.error();
  OS.clear_error();
  sys::fs::unlockFile(FD);
  return EC;
}

static cl::opt<bool> FollowCallArgs(
    "cffunction-follow-call-args", cl::Hidden, cl::init(true),
    cl::desc("Also search the arguments of calls on the way to a condition: "
             "a callee's result may depend on them, so a call whose result "
             "is passed on (e.g. alias() into AliasResult::operator!=) is a "
             "CF function as well."));

static cl::opt<bool> FollowStackMemory(
    "cffunction-follow-stack-memory", cl::Hidden, cl::init(true),
    cl::desc("Also follow values through stack slots: a load from an alloca "
             "depends on the stores (and memcpys and sret calls) that write "
             "that alloca."));

// Push the values written into the stack slot \p A: stored values, memcpy /
// memmove sources and calls that return a struct into it (sret). Accesses
// through GEPs into the slot are included.
static void pushWritesTo(const AllocaInst *A,
                         function_ref<void(const Value *)> Push) {
  SmallVector<const Value *, 8> Ptrs{A};
  SmallPtrSet<const Value *, 8> Seen{A};
  while (!Ptrs.empty()) {
    const Value *P = Ptrs.pop_back_val();
    for (const User *U : P->users()) {
      if (auto *SI = dyn_cast<StoreInst>(U)) {
        if (SI->getPointerOperand() == P)
          Push(SI->getValueOperand());
      } else if (isa<GetElementPtrInst>(U) || isa<BitCastInst>(U)) {
        if (Seen.insert(U).second)
          Ptrs.push_back(U);
      } else if (auto *MT = dyn_cast<MemTransferInst>(U)) {
        if (MT->getRawDest() == P)
          Push(MT->getRawSource());
      } else if (auto *CB = dyn_cast<CallBase>(U)) {
        for (unsigned I = 0, E = CB->arg_size(); I != E; ++I)
          if (CB->getArgOperand(I) == P &&
              CB->paramHasAttr(I, Attribute::StructRet))
            Push(CB);
      }
    }
  }
}

// Collect the functions whose result can reach the condition of a branch or
// switch (or a returned value) through data dependencies. From each such
// operand, walk the defining instructions backwards: through SSA operands,
// through the arguments of calls (unless -cffunction-follow-call-args=false)
// and through stack slots (unless -cffunction-follow-stack-memory=false).
// Every directly called function met on the way is a CF function.
CFFunctionAnalysisInfo analyse(Module &M) {
  CFFunctionAnalysisInfo CalledFunctions;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    SmallPtrSet<const Value *, 32> Visited;
    SmallVector<const Instruction *, 32> Worklist;
    auto Push = [&](const Value *V) {
      if (auto *I = dyn_cast<Instruction>(V))
        if (Visited.insert(I).second)
          Worklist.push_back(I);
    };

    for (BasicBlock &BB : F) {
      const Instruction *T = BB.getTerminator();
      if (isa<BranchInst>(T) || isa<SwitchInst>(T) || isa<ReturnInst>(T) ||
          isa<IndirectBrInst>(T))
        for (const Value *Op : T->operands())
          Push(Op);
    }

    while (!Worklist.empty()) {
      const Instruction *I = Worklist.pop_back_val();
      LLVM_DEBUG(dbgs() << "  " << F.getName() << ": " << *I << "\n");
      if (auto *CB = dyn_cast<CallBase>(I)) {
        if (const Function *Callee = CB->getCalledFunction())
          CalledFunctions.insert(Callee->getName());
        if (FollowCallArgs)
          for (const Value *Arg : CB->args())
            Push(Arg);
        continue;
      }
      if (auto *A = dyn_cast<AllocaInst>(I)) {
        if (FollowStackMemory)
          pushWritesTo(A, Push);
        continue;
      }
      for (const Value *Op : I->operands())
        Push(Op);
    }
  }

  return CalledFunctions;
}

// The list file given by -cffunction-list or CFF_FUNCTION_LIST, or "" if none.
static StringRef functionListPath() {
  if (!CFFunctionList.empty())
    return CFFunctionList;
  const char *Env = std::getenv("CFF_FUNCTION_LIST");
  return Env ? StringRef(Env) : StringRef();
}

// Names from the list file, loaded once per process. Only the first
// whitespace-separated token of a line counts, so both plain name lists and
// "<func> called from <module>" store files work; empty lines and lines
// starting with '#' are skipped. Returns nullptr and sets \p Error if the file
// cannot be read.
static const StringSet<> *functionList(StringRef Path, std::string &Error) {
  struct Loaded {
    StringSet<> Names;
    std::string Error;
  };
  static const Loaded List = [Path] {
    Loaded Result;
    auto Buffer = MemoryBuffer::getFile(Path, /*IsText=*/true);
    if (!Buffer) {
      Result.Error = ("cannot read CF function list '" + Path +
                      "': " + Buffer.getError().message())
                         .str();
      return Result;
    }
    SmallVector<StringRef, 0> Lines;
    (*Buffer)->getBuffer().split(Lines, '\n', -1, /*KeepEmpty=*/false);
    for (StringRef Line : Lines) {
      StringRef Name = Line.ltrim().split(' ').first.split('\t').first.rtrim();
      if (!Name.empty() && !Name.starts_with("#"))
        Result.Names.insert(Name);
    }
    return Result;
  }();
  Error = List.Error;
  return List.Error.empty() ? &List.Names : nullptr;
}

CFFunctionAnalysisInfo CFFunctionAnalysis::run(Module &M,
                                               ModuleAnalysisManager &AM) {
  StringRef Path = functionListPath();
  if (Path.empty())
    return analyse(M);

  // Use the list instead of the analysis. The StringRefs point into the
  // process-wide set, which lives until exit. An unreadable list is a compile
  // error rather than a silent fallback to the analysis.
  CFFunctionAnalysisInfo CalledFunctions;
  std::string Error;
  const StringSet<> *List = functionList(Path, Error);
  if (!List) {
    M.getContext().emitError(Error);
    return CalledFunctions;
  }
  // Only listed functions this module defines: those are the ones the
  // instrumentation can use, and a whole-program list (e.g. the union of a
  // first build's store files) would otherwise be copied into every
  // module's result and store output.
  for (const Function &F : M)
    if (!F.isDeclaration()) {
      auto It = List->find(F.getName());
      if (It != List->end())
        CalledFunctions.insert(It->getKey());
    }
  return CalledFunctions;
}

PreservedAnalyses
CFFunctionAnalysisPrinterPass::run(Module &M, ModuleAnalysisManager &AM) {
  OS << "Called functions for " << M.getName() << ":\n";
  for (auto &F : AM.getResult<CFFunctionAnalysis>(M)) {
    OS << F << "\n";
  }
  OS << "\n";
  return PreservedAnalyses::all();
}

PreservedAnalyses CFFunctionAnalysisStorePass::run(Module &M,
                                                   ModuleAnalysisManager &AM) {
  CFFunctionAnalysisInfo CalledFunctions = AM.getResult<CFFunctionAnalysis>(M);

  // Collect the whole module's lines, then append them in one locked write.
  std::string Lines;
  raw_string_ostream OS(Lines);
  for (auto &F : CalledFunctions)
    OS << F << " called from " << M.getName() << "\n";
  OS.flush();

  if (std::error_code EC = appendToSharedFile(Filename, Lines))
    errs() << "Error: cannot write " << Filename << ": " << EC.message()
           << "\n";

  return PreservedAnalyses::all();
}
