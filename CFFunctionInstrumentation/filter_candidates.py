#!/usr/bin/env python3
"""
Combine per-workload merged tables (merge_summaries.py -o) and keep the
functions whose value lattice can be explored.

A function that returned only one value over all workloads is dropped: with
a single value there is nothing to order. Functions with 2..max distinct
values are lattice candidates; functions that overflowed (more distinct
values than the runtime keeps) are written separately, since their value
sets are incomplete and they are rarely small result lattices (counts,
sizes, indices). Their full distributions come from wide tracking
(CFF_WIDE, merge_wide.py).

Input: merged.tsv files, one per workload (e.g. one per SPEC benchmark),
named <workload>/merged.tsv or given as plain files; the workload name is
the parent directory name.

Output (TSV, sorted by number of workloads the function varied in, then
calls):
    function demangled calls num_values values workloads_seen
    workloads_varied

Usage:
    filter_candidates.py MERGED.tsv... [-o candidates.tsv]
        [--overflow overflow.tsv] [--min-values 2] [--max-values 8]
"""
import shutil
import subprocess
from argparse import ArgumentParser
from pathlib import Path


def value_key(text):
    """Sort key for a value: an int, or l0:l1:... for several leaves."""
    return tuple(int(x) for x in text.split(":"))


def read_merged(paths):
    funcs = {}  # name -> [calls, values, overflow, seen(set), varied(set)]
    for path in map(Path, paths):
        workload = path.parent.name or path.stem
        with open(path) as f:
            next(f, None)  # header
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) != 5:
                    continue
                name, calls, status, values, _ = parts
                e = funcs.setdefault(name, [0, set(), False, set(), set()])
                e[0] += int(calls)
                e[1].update(v for v in values.split(",") if v)
                e[2] |= status == "overflow"
                e[3].add(workload)
                if status != "constant":
                    e[4].add(workload)
    return funcs


def demangle(names):
    tool = shutil.which("llvm-cxxfilt") or shutil.which("c++filt")
    if not tool or not names:
        return names
    out = subprocess.run([tool], input="\n".join(names), capture_output=True,
                         text=True, check=True).stdout.splitlines()
    return out if len(out) == len(names) else names


def write(path, rows, funcs):
    with open(path, "w") as out:
        out.write("function\tdemangled\tcalls\tnum_values\tvalues\t"
                  "workloads_seen\tworkloads_varied\n")
        for name, dem in zip(rows, demangle(rows)):
            calls, values, _, seen, varied = funcs[name]
            out.write(f"{name}\t{dem}\t{calls}\t{len(values)}\t"
                      f"{','.join(sorted(values, key=value_key))}\t{len(seen)}\t"
                      f"{len(varied)}\n")


def main():
    parser = ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("paths", nargs="+", help="merged.tsv files")
    parser.add_argument("-o", "--output", default="candidates.tsv")
    parser.add_argument("--overflow", default="overflow.tsv")
    parser.add_argument("--min-values", type=int, default=2)
    parser.add_argument("--max-values", type=int, default=8)
    args = parser.parse_args()

    funcs = read_merged(args.paths)
    for e in funcs.values():
        e[2] |= len(e[1]) > args.max_values

    def key(n):
        return (-len(funcs[n][4]), -funcs[n][0], n)

    overflow = sorted((n for n, e in funcs.items() if e[2]), key=key)
    keep = sorted((n for n, e in funcs.items()
                   if not e[2] and len(e[1]) >= args.min_values), key=key)
    dropped = len(funcs) - len(keep) - len(overflow)

    print(f"{len(args.paths)} workloads, {len(funcs)} called functions")
    print(f"  dropped (< {args.min_values} values) {dropped:8}")
    print(f"  candidates ({args.min_values}..{args.max_values} values)"
          f" {len(keep):6}")
    sizes = {}
    for n in keep:
        sizes[len(funcs[n][1])] = sizes.get(len(funcs[n][1]), 0) + 1
    for k in sorted(sizes):
        print(f"      {k} values: {sizes[k]}")
    print(f"  overflow (> {args.max_values} values) {len(overflow):9}")

    write(args.output, keep, funcs)
    write(args.overflow, overflow, funcs)
    print(f"wrote {args.output}, {args.overflow}")


if __name__ == "__main__":
    main()
