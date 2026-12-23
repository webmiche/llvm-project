# CFFunctionInstrumentation

**Goal: dynamically identify the analyses in a compiler.**

## Idea

We define an *analysis* as a function inside the compiler whose result
changes the compiler's optimization behaviour, i.e. its control flow. We want
to find all analyses in LLVM, not only those exposed as analysis passes: many
optimization decisions are made by small predicates and helpers inside
transform passes (e.g. InstCombine), and these are analyses as well.

Identification happens in two steps:

1. **Static candidates.** A function can only change the compiler's control
   flow if its result reaches a branch. `CFFunctionAnalysis` finds every
   function whose return value flows (through data dependencies) into a
   branch or switch condition. These are the *control-flow functions* (CF
   functions). This step over-approximates.
2. **Dynamic identification.** A CF function only changes behaviour if its
   result actually varies. `CFFunctionInstrumentationPass` records the
   integer return values of the CF functions while the compiler compiles real
   workloads (e.g. SPEC via `~/specbuilder`). Functions whose return value
   varies are kept as **analysis candidates**; functions that always return
   the same value act as constants on that workload and do not influence the
   optimization behaviour there.
3. **Filtering (planned).** Not every varying function that feeds a branch is
   an analysis: loop bounds, iterators, asserts and bookkeeping also branch on
   call results. A further filtering step will narrow the candidates down to
   the functions that really are analyses.

The identification is relative to the traced workloads and optimization
levels: a function that never varied may still vary on other inputs.

The current implementation is a proof of concept. It deliberately covers a
well-defined subset (see [Scope](#scope-of-the-proof-of-concept)) to
demonstrate that analyses can be identified dynamically, rather than aiming
for complete coverage.

Branch: `cffunction-instrumentation`.

## Components

### `CFFunctionAnalysis` (module analysis)

`llvm/include/llvm/Analysis/CFFunctionAnalysis.h`,
`llvm/lib/Analysis/CFFunctionAnalysis.cpp`

Starting from the operands of every `br`, `switch`, `ret` and `indirectbr`,
walks the defining instructions backwards and collects every **direct** call
it reaches (indirect calls are not recorded). The walk also continues

- into the **arguments of calls**, since a callee's result may depend on them
  (`if (AA.alias(A, B) != AliasResult::NoAlias)` finds `alias()`, not only
  `AliasResult::operator!=`); off with `-cffunction-follow-call-args=false`;
- through **stack slots**: a load from an alloca leads to the stores,
  `memcpy`/`memmove` sources and `sret` calls that write it; off with
  `-cffunction-follow-stack-memory=false`.

With both off, the walk stops at the first call and at allocas (the
behaviour before PR #46). The result is the set of CF function names for the
module. Detection is per module: a function is only instrumented where its
defining module uses it at a CF point; a second build with a CF function list
(below) built from all store files lifts this.

Instead of analysing, it can use a given **CF function list**, to instrument
only a subset at build time: pass `-cffunction-list=<file>` (to clang:
`-mllvm -cffunction-list=<file>`) or set `CFF_FUNCTION_LIST=<file>`. Only the
first token of each line is used, so plain name lists and store files both
work; `#` starts a comment. The list is read once per process, and an
unreadable file stops the compile with an error. Nothing is read implicitly:
earlier versions used any `called_functions.txt` in the current directory.

Registered passes:

| Pass name                    | Effect                                                             |
|------------------------------|--------------------------------------------------------------------|
| `print<cffunction-analysis>` | Prints the CF functions of the module to stderr                    |
| `store<cffunction-analysis>` | Appends `<func> called from <module>` lines to a file (default `cffunction-analysis-store.txt`) |

### `CFFunctionInstrumentationPass` (module pass)

`llvm/include/llvm/Transforms/Utils/CFFunctionInstrumentation.h`,
`llvm/lib/Transforms/Utils/CFFunctionInstrumentation.cpp`

Pass name: `cffunction-instrumentation`.

For every defined function in the analysis result whose result has integer
content, the pass records a **summary** of its return values instead of a
full trace (branch `michel/summary_tracing`; the earlier per-value file
tracing is in the history of `cffunction-instrumentation`).

A result is recorded as up to 8 64-bit **leaves**:

- a scalar integer is one leaf (booleans 0/1, other integers sign-extended);
- structs and arrays, returned by value or through an `sret` argument
  (e.g. `KnownBits`, `ConstantRange`), contribute their scalar fields in
  order; the leaves of an `sret` result are loaded from the buffer at each
  `ret`;
- integers wider than 64 bits are split into 64-bit chunks, floating-point
  values are recorded as their bits;
- pointers (and vectors, `x86_fp80`, `fp128`) are skipped, and so are byte
  arrays inside packed structs, which is how clang spells explicit padding
  (`APInt` is `<{ i64, i32, [4 x i8] }>`; a real `char` array in a packed
  struct is skipped too); a function with no leaf left (e.g. returning a
  pointer) is not instrumented.

Leaves follow the IR types after ABI lowering, not the C++ fields: a small
struct may arrive packed into one integer (`struct {int a; bool b;}` is one
`i64` leaf, a packed `AliasResult` one `i32` with kind and offset), and a
value wider than 64 bits held in a union (an `APInt` with more than 64 bits)
shows up as its pointer bits. Functions whose return follows a `musttail`
call are not instrumented.

- Each such function gets a slot (`__cff_slot.<fn>`): first value, call
  count, state, up to 8 distinct values, and one mask per leaf.
- Before each `ret`, an inline fast path increments the call count and
  compares the value with the first one. Only on the first call, or when the
  value differs, does it call `__cff_record_slow_v3` in the runtime. With
  several leaves, the compared value is a 64-bit hash of the masked leaves
  (with one leaf, the leaf itself), and the slow path also receives the
  leaves. Once more
  than 8 distinct values are seen, the function is marked `overflow` and the
  fast path skips it.
- For results that are a single integer of at most 64 bits returned by
  value, a second check after the recording calls `__cff_override` when the
  slot's override flag is set (see *Overrides* below) and returns its value
  instead. Other results (structs, `sret`, wide integers, floating point)
  cannot be overridden.
- No I/O happens while the program runs. At exit the runtime writes one line
  per called function to `cff_summary_<pid>.txt`.

Each instrumented function is also logged to `traced_functions.txt` at compile
time. Like the store pass, it appends a module's lines in one write while
holding a lock on the file (`appendToSharedFile`), so parallel compiles can
share the file without interleaving lines.

### Runtime

`CFFunctionInstrumentation/runtime/cff_runtime.c` provides
`__cff_record_slow_v3`, `__cff_override` and the exit handlers. The slot layout is an ABI
between the pass and the runtime; the version in the entry point's name makes
a program instrumented by another version fail to link. Build it with a
normal (non-instrumenting) compiler; built with the instrumenting clang, the
runtime instruments itself and deadlocks:

```
cc -O2 -fPIC -c CFFunctionInstrumentation/runtime/cff_runtime.c \
   -o CFFunctionInstrumentation/runtime/cff_runtime.o
```

Every program compiled with the instrumenting clang at `-O1` or higher must
be linked with `cff_runtime.o`.

At run time:

- Tracing is on only if `instrument_flag.txt` exists in the current directory
  at the first instrumented call, or `CFF_ENABLE=1` is set. Otherwise each
  function is disabled after its first call.
- **Run-time selection** (`CFF_SELECT=<file>`): only the functions listed
  in the file (one mangled name per line; the first token of each line is
  used, so `traced_functions.txt` works as is; `#` starts a comment) are
  recorded. Every other instrumented function is disabled on its first call
  and skipped by the fast path afterwards, in summary and sequence mode.
  Without `CFF_SELECT` all instrumented functions are recorded. If the file
  cannot be read, tracing is turned off with a warning. Write selection files
  with `make_selection.py`.
- **Masks** (`CFF_MASK=<file>`): lines `<mangled name> <mask>[,<mask>...]`
  (C integer syntax, e.g. `0xff`); leaf *i* of that function is ANDed with
  mask *i* before it is compared or recorded, e.g. `0xff` keeps only the
  kind of a packed `AliasResult`. Missing masks stay all ones. Applied from
  the function's first call on; an unreadable or malformed file turns
  tracing off with a warning.
- **Wide functions** (`CFF_WIDE=<file>`, names as for `CFF_SELECT`): for
  the listed functions, every distinct value is counted instead of stopping
  at 8, in one table per function name shared by all its slots. Functions
  with more than `CFF_WIDE_MAX` distinct values (default 100) are
  *saturated*: they go back to the cheap fast path and are reported as
  saturated, so the cap rather than a hand-picked list decides which
  functions get full distributions. All other functions keep the cheap
  summary. A wide function calls the runtime for every value other than its
  first until it saturates, so the cost depends on the selection; selecting
  every function that overflowed (`make_selection.py --overflow-in`) is the
  intended use. At exit, `cff_wide_<pid>.tsv` gets one line per wide
  function: `<function> <complete|saturated> <distinct> <unattributed>
  <value>=<count>,...`; merge with `merge_wide.py`.
- **Overrides** (`CFF_OVERRIDE=<file>`, for the lattice experiments,
  `future_changes.txt` step 7): lines `<mangled name> <from> <to> [<nth>]`
  (C integer syntax; `<from>` may be `*` for any value) make the function
  return `<to>` instead of `<from>`; with `<nth>`, only the *nth* time
  (1-based, per process) it returns `<from>`. Values are the recorded,
  masked values: with `CFF_MASK`, the bits outside the mask keep their
  original value, so `0 1` on `AAResults::alias` with mask `0xff` turns
  NoAlias into MayAlias and keeps the offset. The first matching line of a
  function wins. Overrides work with tracing on or off, and the summary
  records the original value. An unreadable or malformed override file (or
  mask file, when overrides are given) aborts the program, since an
  experiment must not silently run without its override. At exit,
  `cff_override_<pid>.tsv` lists each line whose function was called:
  `<function> <from> <to> <nth or 0> <matched> <applied>` (`matched`: how
  often it returned `<from>`; `applied`: replacements made), so a run
  shows whether the swap happened at all. Only functions named in the file
  pay for the check beyond one load and branch per return.
- Output goes to `$CFF_OUTPUT_DIR` (default: the current directory).
- Output line (tab-separated):
  `<function> <module> <calls> <status> <num values> <v1,v2,...>`, with
  status `constant`, `varied` or `overflow`. A value with several leaves is
  written as `<l0>:<l1>:...`; `merge_summaries.py` reads both forms.
- **Sequence mode** (`CFF_SEQUENCE=1`, together with enabling tracing):
  every return is recorded in call order, across all functions, so the exact
  sequence of results can be recovered (for results with several leaves,
  the recorded value is their hash). Records are varint-encoded
  (`id`, zigzag `value`, `repeat` for identical consecutive records, about
  3 bytes each), buffered in memory and written with `write()` in 1 MiB
  blocks to `cff_seq_<pid>.bin`; `cff_seq_<pid>.names` maps ids to
  functions. The summary is written as well. Decode with
  `decode_sequence.py`.
- The summary is written by an `atexit` handler. Processes that leave via
  `_exit()` (e.g. lld) lose it unless they call `__cff_dump()` first. clang
  exits normally.

### Pipeline integration

`llvm/lib/Passes/PassBuilderPipelines.cpp` adds both passes to the start of
`buildPerModuleDefaultPipeline`, i.e. every `-O1`/`-O2`/`-O3` compilation with
this clang runs:

```
store<cffunction-analysis>  -> cffunction-analysis-store.txt
cffunction-instrumentation
```

`-O0` is not instrumented.

## Workflow

All input and output files are read from and written to the **current working
directory** of the process (the compiler being built, or the instrumented
compiler at run time).

1. **Build the stage-1 compiler** from this tree (one of the `build*`
   directories), with `clang` enabled.

2. **Build an instrumented LLVM** using the stage-1 clang. Parallel builds
   are safe: each compile appends its lines to the shared store files under a
   file lock.

   ```
   RT=$PWD/CFFunctionInstrumentation/runtime/cff_runtime.o
   cmake ../llvm -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_C_COMPILER=<stage1>/bin/clang \
     -DCMAKE_CXX_COMPILER=<stage1>/bin/clang++ \
     -DCMAKE_EXE_LINKER_FLAGS=$RT -DCMAKE_SHARED_LINKER_FLAGS=$RT \
     -DLLVM_ENABLE_PROJECTS=clang
   ```

   The runtime must be linked into every executable and shared library,
   because the build's own tools (e.g. tablegen) are instrumented too.

   One instrumented build is enough: choose the traced functions at run
   time with `CFF_SELECT` (step 3) instead of building one variant per set.
   A CF function list (`CFF_FUNCTION_LIST=<file>` in the environment of the
   build) can still restrict, at build time, which functions are
   instrumented at all; a smaller set makes the instrumented compiler
   faster, since every instrumented function runs its fast path even when it
   is not selected.

   Older variants on this machine, from before run-time selection:

   | Build directory                     | Instrumented functions        |
   |-------------------------------------|-------------------------------|
   | `build_fully_instrumented`          | all CF functions              |
   | `build_instrumented_only_llvm`      | only those defined in `llvm/` |
   | `build_instrumented_only_analysis`  | only those in `llvm/lib/Analysis` |

   They were produced with a list in `called_functions.txt`, which the
   analysis then read implicitly (see `prepare_called_funcs_*` in `core.py` /
   `parse_found_funcs.py`; the list must now be passed explicitly).

3. **Choose functions** (optional), e.g. those instrumented in modules under
   `llvm/lib/Analysis`:

   ```
   python3 CFFunctionInstrumentation/make_selection.py \
     --traced <build>/traced_functions.txt --folder llvm/lib/Analysis \
     -o analysis.txt
   export CFF_SELECT=$PWD/analysis.txt
   ```

   `--constant-in <summaries>` keeps only functions that were constant in
   earlier runs, to trace in rounds.

4. **Trace a workload**: create `instrument_flag.txt` in the directory where
   the instrumented compiler runs (or set `CFF_ENABLE=1`), then compile with
   it, e.g.

   ```
   cmake ~/specbuilder/ -G Ninja -DCMAKE_C_FLAGS=-O3 -DCMAKE_CXX_FLAGS=-O3 \
     -DCMAKE_C_COMPILER=$PWD/build_instrumented_only_analysis/bin/clang \
     -DCMAKE_CXX_COMPILER=$PWD/build_instrumented_only_analysis/bin/clang++
   ```

   Each compiler process writes `cff_summary_<pid>.txt` (set
   `CFF_OUTPUT_DIR` to collect them in one place).

5. **Merge and analyse**:

   ```
   python3 CFFunctionInstrumentation/merge_summaries.py <dir> -o merged.tsv
   ```

### Small example

`print_example/` contains a self-contained test:

```
print_example/execute.sh      # opt with print<cffunction-analysis>,cffunction-instrumentation
print_example/execute_O3.sh   # same, via the -O3 default pipeline
```

Each instruments `test.ll`, links it with the runtime, runs it with tracing
on and prints the summary. They use the stage-1 compiler in `build_summary`
by default; pass another build directory as the first argument.

## Scripts

Run from the repository root (paths are relative to it).

| File                   | Purpose |
|------------------------|---------|
| `core.py`              | Shared helpers: parse store files into module → functions dicts, build `CFFunctionPositions.txt` (function → modules), select functions by folder, write CF function lists (`prepare_called_funcs*`). |
| `parse_found_funcs.py` | Statistics on the CF functions found: per module, per folder hierarchy, TableGen-generated ones; writes `called_functions.txt` subsets. Usage: `python parse_found_funcs.py <store file>` |
| `decode_sequence.py`   | Decode a sequence-mode trace: runs (`<function> <value> x<repeat>`), one line per call (`--expand`), or per-function value counts (`--stats`). |
| `make_selection.py`    | Write a `CFF_SELECT` file: functions instrumented under given folders (`--folder`, from `traced_functions.txt`), functions constant in earlier summaries (`--constant-in`), minus name prefixes (`--exclude-prefix`). |
| `merge_summaries.py`   | Merge `cff_summary_<pid>.txt` files across processes by function name; print how many functions were constant / varied / overflow and optionally write a merged TSV. |
| `utils.py`             | `demangle_function_name` via `llvm-cxxfilt`. |
| `../findFunctions.py`  | Run `print<cffunction-analysis>` over the object files of a build. |

## Data files

| File | Contents |
|------|----------|
| `function_trace.txt` (untracked) | Old-format full trace, 30 Apr 2025: 2.4M `<id> <value>` records; ids refer to `function_map.txt`, removed from the tree but in git history |
| `cffunction-analysis-store.txt`, `../curr_trace_store.txt` | `<func> called from <module>` |
| `../funcs_per_module.txt`, `../instrumented_per_module.txt` (+ `.zip`) | Module → functions dicts |
| `function_trace_O0.tar`, `function_trace_O3.tar` | Old-format traces per optimization level (removed; in git history) |

## Results so far

In `function_trace.txt` (30 Apr 2025), 10,519 CF functions were traced; 8,317
of them (~79%) returned only one distinct value over the whole run, leaving
~2,200 (~21%) that varied. These are the analysis candidates on that workload,
before filtering. That trace predates the change-only logging added in
January 2026.

## Scope of the proof of concept

What is covered:

- direct calls whose integer *return value* flows into a branch or switch
  condition through data dependencies.

Not yet covered (known coverage gap):

- results passed through memory (out-parameters, references, struct fields);
- indirect and virtual calls;
- influence via control dependence only;
- non-integer return values.

Results are also relative to the traced workloads: "single-valued" holds only
for the inputs that were compiled.

## Practical caveats

- `instrument_flag.txt` is looked up in the current directory of the traced
  program. A CF function list is only used when given explicitly
  (`-cffunction-list`, `CFF_FUNCTION_LIST`).
- The store files and `cff_summary_<pid>.txt` are appended to and never
  truncated; clear them between runs.
- Call counts are updated without synchronisation, so they are approximate in
  multi-threaded processes; recorded values are protected by a lock.
- The old per-value trace format and its tools (`parse_trace.py`,
  `function_map.txt`, `choose_compiler` / `run_tracing` in `core.py`) were
  removed; they are in the git history before the cleanup commit.
- Paths in `findFunctions.py` are hardcoded for another machine.
