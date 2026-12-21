#!/bin/bash
# Instrument test.ll with the -O3 default pipeline (store<cffunction-analysis> + instrumentation),
# link it with the summary runtime, run it, and print the summary.
# usage: ./execute_O3.sh [build dir]   (default: ../build_summary)
set -e
cd "$(dirname "$0")"
BUILD=${1:-../build_summary}
RT=../CFFunctionInstrumentation/runtime/cff_runtime.o
[ -f "$RT" ] || cc -O2 -fPIC -c ../CFFunctionInstrumentation/runtime/cff_runtime.c -o "$RT"
rm -f cff_summary_*.txt
"$BUILD/bin/opt" -O3 test.ll -S -o instrumented.ll
"$BUILD/bin/clang" runner.c instrumented.ll "$RT" -o instrumented -Wno-override-module
CFF_ENABLE=1 ./instrumented
echo "--- summary (function, module, calls, status, #values, values)"
cat cff_summary_*.txt
