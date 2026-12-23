#!/bin/bash
# Two-stage build of a fully instrumented clang/LLVM.
#
# CF functions are detected per module, so a function is only instrumented in
# modules that themselves use it at a CF point; an analysis defined in a .cpp
# file and only queried elsewhere would be missed. This script therefore
# builds twice with the instrumenting (stage-1) compiler:
#
#   1. <first>: a normal instrumented build; every compile appends its CF
#      functions to <first>/cffunction-analysis-store.txt.
#   2. The union of those names becomes <final>/cf_function_list.txt, and
#      <final> is built with -mllvm -cffunction-list=<that file>, so every
#      module instruments every listed function it defines.
#
# usage: two_stage_build.sh <stage-1 build> <first build> <final build>
#                           [ninja targets, default: clang opt]
# env:   TARGETS_TO_BUILD (default X86), JOBS (default: ninja's choice),
#        RUNTIME_CC (compiler for the runtime, default cc; must not be an
#        instrumenting clang),
#        CF_LIST=<file>: skip stage 1 and use this CF function list (e.g.
#        <old final>/cf_function_list.txt) when only the instrumentation or
#        the runtime changed, not the detection; <first> is then unused
#
#
# The stage-1 build (e.g. build_summary) provides the compiler that runs
# CFFunctionAnalysis and the instrumentation; it is brought up to date first.
# An existing <first> build is reused: ninja only rebuilds what changed, and
# its store file keeps the lines of earlier compiles (duplicates do not matter
# for the union, but names from older detection would stay; use a fresh
# directory after changing the analysis). ninja does not see a changed
# compiler: after a change to the instrumentation or the slot ABI, build
# <final> in a fresh directory, and do not reuse an old <first> (its objects
# would not link with the new runtime); use CF_LIST instead.
set -euo pipefail

if [ $# -lt 3 ]; then
  sed -n '2,/^set -e/p' "$0" | sed 's/^# \{0,1\}//' | grep -v '^set -e'
  exit 1
fi

abs() { mkdir -p "$1" && cd "$1" && pwd; }
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/.." && pwd)
STAGE1=$(cd "$1" && pwd)
FIRST=$(abs "$2")
FINAL=$(abs "$3")
shift 3
if [ $# -eq 0 ]; then TARGETS=(clang opt); else TARGETS=("$@"); fi
NINJA_JOBS=()
[ -n "${JOBS:-}" ] && NINJA_JOBS=(-j "$JOBS")
RUNTIME=$HERE/runtime/cff_runtime.o

log() { echo "[$(date +%T)] $*"; }

configure() { # <dir> [extra C/C++ flags]
  local dir=$1 flags=${2:-}
  [ -f "$dir/build.ninja" ] && return
  log "configuring $dir"
  cmake -G Ninja -S "$SRC/llvm" -B "$dir" \
    -DCMAKE_BUILD_TYPE=Release \
    -DLLVM_ENABLE_PROJECTS=clang \
    -DLLVM_TARGETS_TO_BUILD="${TARGETS_TO_BUILD:-X86}" \
    -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_USE_LINKER=lld \
    -DCMAKE_C_COMPILER="$STAGE1/bin/clang" \
    -DCMAKE_CXX_COMPILER="$STAGE1/bin/clang++" \
    -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" \
    -DCMAKE_EXE_LINKER_FLAGS="$RUNTIME" \
    -DCMAKE_SHARED_LINKER_FLAGS="$RUNTIME" \
    -DCMAKE_MODULE_LINKER_FLAGS="$RUNTIME" > "$dir/cmake.log" 2>&1
}

build() { # <dir>
  local start=$SECONDS
  log "building ${TARGETS[*]} in $1"
  ninja -C "$1" "${NINJA_JOBS[@]}" "${TARGETS[@]}" > "$1/ninja.log" 2>&1 ||
    { tail -20 "$1/ninja.log"; exit 1; }
  log "done in $((SECONDS - start)) s"
}

count() { cut -d' ' -f1 "$1" | sort -u | wc -l; }

log "updating stage 1 ($STAGE1) and the runtime"
ninja -C "$STAGE1" clang > /dev/null
# The runtime must be built with a compiler that does not instrument (the
# system compiler, not stage 1): an instrumented runtime re-enters
# __cff_record_slow while holding its lock and deadlocks.
[ -f "$RUNTIME" ] && [ "$RUNTIME" -nt "$HERE/runtime/cff_runtime.c" ] ||
  "${RUNTIME_CC:-cc}" -O2 -fPIC -c "$HERE/runtime/cff_runtime.c" -o "$RUNTIME"
if nm "$RUNTIME" | grep -q '__cff_slot\.'; then
  echo "error: $RUNTIME is instrumented; rebuild it with a system compiler" >&2
  exit 1
fi

LIST=$FINAL/cf_function_list.txt
if [ -n "${CF_LIST:-}" ]; then
  # Reuse a list: no detection build.
  log "using the CF function list $CF_LIST"
  cut -d' ' -f1 "$CF_LIST" | sort -u > "$LIST.tmp"
else
  # Stage 2a: detect.
  configure "$FIRST"
  build "$FIRST"
  # Union of all detected names.
  cut -d' ' -f1 "$FIRST/cffunction-analysis-store.txt" | sort -u > "$LIST.tmp"
fi
if [ -f "$LIST" ] && cmp -s "$LIST" "$LIST.tmp"; then
  rm "$LIST.tmp"  # unchanged: keep the timestamp
else
  # ninja does not see a changed list (the flags stay the same), so a
  # final build made with an older list starts from scratch.
  if [ -f "$LIST" ] && [ -f "$FINAL/build.ninja" ]; then
    log "CF function list changed: cleaning $FINAL"
    ninja -C "$FINAL" -t clean > /dev/null
    : > "$FINAL/traced_functions.txt"
    : > "$FINAL/cffunction-analysis-store.txt"
  fi
  mv "$LIST.tmp" "$LIST"
fi
log "$(wc -l < "$LIST") CF functions in $LIST"

# Stage 2b: instrument the union everywhere.
configure "$FINAL" "-mllvm -cffunction-list=$LIST"
build "$FINAL"

if [ -z "${CF_LIST:-}" ]; then
  log "instrumented functions: first build $(count "$FIRST/traced_functions.txt")," \
      "final build $(count "$FINAL/traced_functions.txt")"
else
  log "instrumented functions: $(count "$FINAL/traced_functions.txt")"
fi
log "instrumented clang: $FINAL/bin/clang"
