#!/usr/bin/env python3
"""
Write a run-time selection file for CFF_SELECT (one mangled name per line).

Replaces separate instrumented builds per function set: build once, then
choose the traced functions at run time, e.g.

    # functions instrumented in modules under llvm/lib/Analysis
    make_selection.py --traced build/traced_functions.txt \\
        --folder llvm/lib/Analysis -o analysis.txt

    # next round: only functions that were still constant in earlier runs
    make_selection.py --constant-in runs/summaries -o still_constant.txt

    # wide tracking (CFF_WIDE) for functions that overflowed earlier
    make_selection.py --overflow-in runs/summaries -o wide.txt

    CFF_ENABLE=1 CFF_SELECT=$PWD/analysis.txt <instrumented clang> ...

Filters combine: a function is selected if it passes every filter given.
--folder uses the module paths in traced_functions.txt (written by the
instrumented build), i.e. the modules a function was instrumented in; a
header function instrumented in a module under the folder counts.
"""
from argparse import ArgumentParser
from pathlib import Path
import os
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from merge_summaries import merge, status_of, summary_files  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parent.parent


def traced_modules(path):
    """function -> set of module paths (relative to the repo when possible)."""
    modules = {}
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) != 4 or parts[1:3] != ["instrumented", "in"]:
                continue
            module = parts[3]
            try:
                module = os.path.relpath(module, REPO_ROOT)
            except ValueError:
                pass
            modules.setdefault(parts[0], set()).add(module)
    return modules


def constant_functions(paths):
    """Functions that only ever returned one value in the given summaries."""
    files = list(summary_files(paths))
    merged, _ = merge(files, max_values=8)
    return {name for name, entry in merged.items()
            if status_of(entry) == "constant"}


def overflow_functions(paths):
    """Functions with more distinct values than the summary keeps."""
    files = list(summary_files(paths))
    merged, _ = merge(files, max_values=8)
    return {name for name, entry in merged.items()
            if status_of(entry) == "overflow"}


def main():
    parser = ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("--traced", help="traced_functions.txt of the build "
                        "(required for --folder; also limits the selection "
                        "to functions instrumented in that build)")
    parser.add_argument("--folder", action="append", default=[],
                        help="keep functions instrumented in a module under "
                        "this folder, relative to the repo root "
                        "(repeatable; any match counts)")
    parser.add_argument("--constant-in", nargs="+", metavar="PATH",
                        help="keep functions that were constant in these "
                        "summary files or directories")
    parser.add_argument("--overflow-in", nargs="+", metavar="PATH",
                        help="keep functions that overflowed (more than 8 "
                        "values) in these summary files or directories; "
                        "for CFF_WIDE")
    parser.add_argument("--exclude-prefix", action="append", default=[],
                        help="drop functions whose mangled name starts with "
                        "this prefix (repeatable), e.g. _ZNSt")
    parser.add_argument("-o", "--output", required=True)
    args = parser.parse_args()

    if args.folder and not args.traced:
        parser.error("--folder needs --traced")
    if not (args.traced or args.constant_in or args.overflow_in):
        parser.error("give --traced, --constant-in and/or --overflow-in")

    selected = None
    if args.traced:
        modules = traced_modules(args.traced)
        if args.folder:
            folders = [f.rstrip("/") + "/" for f in args.folder]
            selected = {fn for fn, mods in modules.items()
                        if any(m.startswith(f) for m in mods for f in folders)}
        else:
            selected = set(modules)
    if args.constant_in:
        constant = constant_functions(args.constant_in)
        selected = constant if selected is None else selected & constant
    if args.overflow_in:
        overflow = overflow_functions(args.overflow_in)
        selected = overflow if selected is None else selected & overflow
    selected = {fn for fn in selected
                if not any(fn.startswith(p) for p in args.exclude_prefix)}

    with open(args.output, "w") as out:
        for fn in sorted(selected):
            out.write(fn + "\n")
    print(f"wrote {len(selected)} functions to {args.output}")


if __name__ == "__main__":
    main()
