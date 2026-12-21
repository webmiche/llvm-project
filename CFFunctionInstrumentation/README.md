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

Branch: `michel/faster_tracing`.

## Components

### `CFFunctionAnalysis` (module analysis)

`llvm/include/llvm/Analysis/CFFunctionAnalysis.h`,
`llvm/lib/Analysis/CFFunctionAnalysis.cpp`

For every basic block terminator, walks the operand chain backwards and
collects every **direct** call it reaches (indirect calls are skipped). The
result is the set of CF function names for the module.

If a file `called_functions.txt` exists in the current directory, the analysis
does not compute anything and instead returns the names listed in it, one per
line. This is how a restricted set of functions is selected for tracing.

Registered passes:

| Pass name                    | Effect                                                             |
|------------------------------|--------------------------------------------------------------------|
| `print<cffunction-analysis>` | Prints the CF functions of the module to stderr                    |
| `store<cffunction-analysis>` | Appends `<func> called from <module>` lines to a file (default `called_functions.txt`) |

### `CFFunctionInstrumentationPass` (module pass)

`llvm/include/llvm/Transforms/Utils/CFFunctionInstrumentation.h`,
`llvm/lib/Transforms/Utils/CFFunctionInstrumentation.cpp`

Pass name: `cffunction-instrumentation`.

For every defined function in the analysis result that returns an integer,
inserts code before each `ret` that:

1. On the first call, checks with `access()` whether `instrument_flag.txt`
   exists in the current directory. If not, tracing is disabled for that
   function for the rest of the process (cached in `is_initialized_<fn>`).
2. Skips the write if the value equals the previous one returned by that
   function (`prev_ret_val_<fn>`), so only value *changes* are logged.
3. Appends `<id> <value>` to `function_trace_<pid>.txt`.

`<id>` comes from `function_map.txt` (lines `<mangled name> <id>`) if that
file is present when compiling; otherwise the mangled name is written. Each
instrumented function is also logged to `traced_functions.txt` at compile
time.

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

2. **Build an instrumented LLVM** using the stage-1 clang. Building
   single-threaded keeps the store file intact:

   ```
   cmake ../llvm -G Ninja -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_C_COMPILER=<stage1>/bin/clang \
     -DCMAKE_CXX_COMPILER=<stage1>/bin/clang++ \
     -DLLVM_ENABLE_PROJECTS=clang
   ```

   Variants on this machine:

   | Build directory                     | Instrumented functions        |
   |-------------------------------------|-------------------------------|
   | `build_fully_instrumented`          | all CF functions              |
   | `build_instrumented_only_llvm`      | only those defined in `llvm/` |
   | `build_instrumented_only_analysis`  | only those in `llvm/lib/Analysis` |

   The restriction is applied by putting the chosen list in
   `called_functions.txt` before building (see `prepare_called_funcs_*` in
   `core.py` / `parse_found_funcs.py`).

3. **Trace a workload**: create `instrument_flag.txt` in the directory where
   the instrumented compiler runs, then compile with it, e.g.

   ```
   cmake ~/specbuilder/ -G Ninja -DCMAKE_C_FLAGS=-O3 -DCMAKE_CXX_FLAGS=-O3 \
     -DCMAKE_C_COMPILER=$PWD/build_instrumented_only_analysis/bin/clang \
     -DCMAKE_CXX_COMPILER=$PWD/build_instrumented_only_analysis/bin/clang++
   ```

   Each compiler process writes `function_trace_<pid>.txt`.

4. **Analyse** the traces with the scripts below.

### Small example

`print_example/` contains a self-contained test:

```
cd print_example
./execute.sh      # opt with print<cffunction-analysis>,cffunction-instrumentation, then run
./execute_O3.sh   # same, via the -O3 default pipeline
```

Both expect a compiler in `../build_only_set`.

## Scripts

Run from the repository root (paths are relative to it).

| File                   | Purpose |
|------------------------|---------|
| `core.py`              | Shared helpers: parse store files into module → functions dicts, build `CFFunctionPositions.txt` (function → modules), pick the narrowest instrumented build for a function set (`choose_compiler`), run a traced compile (`run_tracing`), parse traces. |
| `parse_found_funcs.py` | Statistics on the CF functions found: per module, per folder hierarchy, TableGen-generated ones; writes `called_functions.txt` subsets. Usage: `python parse_found_funcs.py <store file>` |
| `parse_trace.py`       | Trace statistics: functions with a single return value (only 0 / only 1), most-called function, functions present in all traces, and those returning the same value across optimization levels. |
| `convert_to_set.py`, `convert_to_set.cpp` | Reduce a trace to id → set of returned values (C++ port in progress, for large traces). |
| `utils.py`             | `demangle_function_name` via `llvm-cxxfilt`. |
| `../findFunctions.py`  | Run `print<cffunction-analysis>` over the object files of a build. |

## Data files

| File | Contents |
|------|----------|
| `function_map.txt` | `<mangled name> <id>`, ~10.5k functions |
| `function_trace.txt` | Full trace, 30 Apr 2025: 2.4M `<id> <value>` records |
| `cffunction-analysis-store.txt`, `../curr_trace_store.txt` | `<func> called from <module>` |
| `../funcs_per_module.txt`, `../instrumented_per_module.txt` (+ `.zip`) | Module → functions dicts |
| `function_trace_O0.tar`, `function_trace_O3.tar` | Traces per optimization level (in git history) |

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

- All control files (`called_functions.txt`, `function_map.txt`,
  `instrument_flag.txt`) are looked up in the current directory, so a stray
  `called_functions.txt` silently changes what the analysis returns.
- The store and trace files are appended to and never truncated; clear them
  between runs.
- Paths in `findFunctions.py` are hardcoded for another machine.
