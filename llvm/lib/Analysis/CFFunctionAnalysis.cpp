#include "llvm/Analysis/CFFunctionAnalysis.h"
#include "llvm/ADT/StringSet.h"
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

CFFunctionAnalysisInfo analyse(Module &M) {
  CFFunctionAnalysisInfo CalledFunctions;
  for (auto &F : M) {
    if (F.isDeclaration()) {
      continue;
    }
    LLVM_DEBUG(dbgs() << "=========================\n");
    LLVM_DEBUG(dbgs() << "Function: ");
    LLVM_DEBUG(dbgs() << F.getName() << " " << *(F.getReturnType()) << "\n");
    SmallVector<Instruction *, 10> visited_users;
    for (auto &BB : F) {
      LLVM_DEBUG(dbgs() << "BasicBlock: ");
      LLVM_DEBUG(dbgs() << BB.getName() << "\n");
      LLVM_DEBUG(dbgs() << BB << "\n");
      auto terminator = BB.getTerminator();
      if (!isa<BranchInst>(terminator) && !isa<SwitchInst>(terminator)) {
        LLVM_DEBUG(dbgs() << "terminator: ");
        LLVM_DEBUG(dbgs() << *terminator << "\n");
      }
      LLVM_DEBUG(dbgs() << *BB.getTerminator() << "\n");
      // get defs of BI
      SmallVector<Instruction *, 10> users;
      users.push_back(BB.getTerminator());
      visited_users.push_back(BB.getTerminator());
      while (!users.empty()) {
        Instruction *I = users.back();
        users.pop_back();
        visited_users.push_back(I);
        LLVM_DEBUG(dbgs() << "Currently handling: " << *I << "\n");
        // if I is a call instruction, add it to CIs
        if (auto *CI = dyn_cast<CallInst>(I)) {
          if (!CI->getCalledFunction()) {
            LLVM_DEBUG(dbgs() << "indirect call: ");
            LLVM_DEBUG(dbgs() << *CI << "\n");
            continue;
          }
          CalledFunctions.insert(CI->getCalledFunction()->getName());
          continue;
        }
        // else add all users of I to users
        for (Use &U : I->operands()) {
          if (Instruction *UI = dyn_cast<Instruction>(U)) {
            LLVM_DEBUG(dbgs() << "user: ");
            LLVM_DEBUG(dbgs() << *UI << "\n");
            if (std::find(visited_users.begin(), visited_users.end(), UI) !=
                visited_users.end()) {
              LLVM_DEBUG(dbgs() << "already visited: ");
              LLVM_DEBUG(dbgs() << *UI << "\n");
              continue;
            }
            users.push_back(UI);
          } else if (auto *label = dyn_cast<BasicBlock>(U)) {
            LLVM_DEBUG(dbgs() << "label: ");
            LLVM_DEBUG(dbgs() << label->getName() << "\n");
          } else {
            LLVM_DEBUG(dbgs() << "not a covered instruction: ");
            LLVM_DEBUG(dbgs() << *U << "\n");
          }
        }
      }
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
  for (const auto &Entry : *List)
    CalledFunctions.insert(Entry.getKey());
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
