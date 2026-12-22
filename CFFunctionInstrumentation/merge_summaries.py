#!/usr/bin/env python3
"""
Merge cff_summary_<pid>.txt files written by the summary-tracing runtime
(runtime/cff_runtime.c) into one table, and print statistics.

Input lines (tab-separated):
    <function> <module> <calls> <status> <num values> <v1,v2,...>
where a value with several leaves (struct fields, chunks of wide integers)
is written as <l0>:<l1>:...

A function is merged across processes and modules by its (mangled) name; it
"varied" if any process saw it vary, or if processes saw different values.

Usage:
    merge_summaries.py DIR_OR_FILES... [-o merged.tsv] [--max-values 8]
"""
from argparse import ArgumentParser
from pathlib import Path

MAX_VALUES = 8


def parse_value(text):
    """An int, or a tuple of ints for a value with several leaves."""
    if ":" in text:
        return tuple(int(x) for x in text.split(":"))
    return int(text)


def format_value(value):
    if isinstance(value, tuple):
        return ":".join(map(str, value))
    return str(value)


def summary_files(paths):
    for p in map(Path, paths):
        if p.is_dir():
            yield from sorted(p.glob("cff_summary_*.txt"))
        else:
            yield p


def merge(files, max_values):
    """Merge summary lines; returns (merged, number of malformed lines).

    Malformed lines (wrong field count, non-numeric fields, invalid UTF-8,
    e.g. from a flipped bit) are skipped and counted, not fatal."""
    merged = {}  # name -> [calls, values(set), overflow, modules(set)]
    bad = 0
    for path in files:
        with open(path, errors="surrogateescape") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) != 6:
                    bad += 1
                    continue
                name, module, calls, status, _, values = parts
                try:
                    calls = int(calls)
                    vals = [parse_value(v) for v in values.split(",") if v]
                    name.encode()
                except (ValueError, UnicodeEncodeError):
                    bad += 1
                    continue
                entry = merged.setdefault(name, [0, set(), False, set()])
                entry[0] += calls
                entry[1].update(vals)
                entry[2] |= status == "overflow"
                entry[3].add(module)
    for entry in merged.values():
        if len(entry[1]) > max_values:
            entry[2] = True
    return merged, bad


def status_of(entry):
    if entry[2]:
        return "overflow"
    return "varied" if len(entry[1]) > 1 else "constant"


def main():
    parser = ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("paths", nargs="+",
                        help="summary files or directories containing them")
    parser.add_argument("-o", "--output", help="write merged table (TSV) here")
    parser.add_argument("--max-values", type=int, default=MAX_VALUES)
    args = parser.parse_args()

    files = list(summary_files(args.paths))
    merged, bad = merge(files, args.max_values)

    counts = {"constant": 0, "varied": 0, "overflow": 0}
    for entry in merged.values():
        counts[status_of(entry)] += 1
    total = len(merged)
    print(f"{len(files)} summary files, {total} called functions")
    if bad:
        print(f"  skipped {bad} malformed lines")
    for status, n in counts.items():
        share = 100 * n / total if total else 0
        print(f"  {status:9} {n:8} ({share:.1f}%)")
    print(f"  candidates (varied + overflow): "
          f"{counts['varied'] + counts['overflow']}")

    if args.output:
        with open(args.output, "w") as out:
            out.write("function\tcalls\tstatus\tvalues\tmodules\n")
            for name in sorted(merged):
                calls, values, _, modules = merged[name]
                shown = sorted(values)[:args.max_values]
                out.write(f"{name}\t{calls}\t{status_of(merged[name])}\t"
                          f"{','.join(map(format_value, shown))}\t{len(modules)}\n")
        print(f"wrote {args.output}")


if __name__ == "__main__":
    main()
