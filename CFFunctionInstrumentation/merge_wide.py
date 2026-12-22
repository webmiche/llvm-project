#!/usr/bin/env python3
"""
Merge cff_wide_<pid>.tsv files (wide functions, CFF_WIDE) into one table of
value counts per function, and print statistics.

Input lines (tab-separated), one per wide function and process:
    <function> <complete|saturated> <distinct> <unattributed>
    <value>=<count>,<value>=<count>,...
where <value> is an integer or <l0>:<l1>:... for results with several
leaves. "saturated" means the function had more than CFF_WIDE_MAX distinct
values in that process; its listed values are those seen before, and
<unattributed> counts the calls after.

A function is merged across processes by its (mangled) name. It is
saturated if any process saw it saturate, or if the merged number of
distinct values exceeds --max-values (default: the runtime's default
CFF_WIDE_MAX, 100), so the result does not depend on how calls were split
across processes.

Saturated functions keep only their total call count: their values are
dropped as soon as they saturate (as in the runtime), so memory and output
stay bounded by --max-values per function.

Output (-o, TSV), most frequent values first; complete functions only
unless --saturated, which adds one line "<saturated>" with the total calls
per saturated function:
    function status value count share

Usage:
    merge_wide.py DIR_OR_FILES... [-o wide.tsv] [--top 5] [--max-values 100]
"""
from argparse import ArgumentParser
from collections import Counter
from pathlib import Path


def wide_files(paths):
    for p in map(Path, paths):
        if p.is_dir():
            yield from sorted(p.glob("cff_wide_*.tsv"))
        else:
            yield p


def merge(files, max_values):
    """name -> [Counter(value -> count), saturated, total calls];
    returns (merged, malformed lines). A saturated function's Counter is
    emptied: only its total is kept."""
    merged = {}
    bad = 0
    for path in files:
        with open(path, errors="surrogateescape") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) != 5 or parts[1] not in ("complete",
                                                       "saturated"):
                    bad += 1
                    continue
                name, status, _, unattributed, values = parts
                try:
                    pairs = [v.rsplit("=", 1) for v in values.split(",") if v]
                    counts = Counter({v: int(c) for v, c in pairs})
                    unattributed = int(unattributed)
                except ValueError:
                    bad += 1
                    continue
                entry = merged.setdefault(name, [Counter(), False, 0])
                entry[2] += sum(counts.values()) + unattributed
                if entry[1]:
                    continue
                entry[0].update(counts)
                if status == "saturated" or len(entry[0]) > max_values:
                    entry[1] = True
                    entry[0] = Counter()
    return merged, bad


def main():
    parser = ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("paths", nargs="+",
                        help="cff_wide_*.tsv files or directories")
    parser.add_argument("-o", "--output", help="write the merged table here")
    parser.add_argument("--top", type=int, default=0,
                        help="print the N most frequent values per function")
    parser.add_argument("--max-values", type=int, default=100,
                        help="more merged distinct values than this count "
                        "as saturated")
    parser.add_argument("--saturated", action="store_true",
                        help="also write saturated functions to -o")
    args = parser.parse_args()

    files = list(wide_files(args.paths))
    merged, bad = merge(files, args.max_values)
    complete = [n for n, e in merged.items() if not e[1]]
    print(f"{len(files)} wide files, {len(merged)} wide functions: "
          f"{len(complete)} complete (<= {args.max_values} values), "
          f"{len(merged) - len(complete)} saturated")
    if bad:
        print(f"  skipped {bad} malformed lines")
    if args.top:
        for name in sorted(complete, key=lambda n: -sum(merged[n][0].values())):
            counts = merged[name][0]
            total = sum(counts.values())
            print(f"  {name}: {total} calls, {len(counts)} distinct values")
            for value, n in counts.most_common(args.top):
                print(f"      {value:>24} {n:12} ({100 * n / total:.1f}%)")

    if args.output:
        with open(args.output, "w") as out:
            out.write("function\tstatus\tvalue\tcount\tshare\n")
            for name in sorted(merged):
                counts, saturated, calls = merged[name]
                if saturated and not args.saturated:
                    continue
                status = "saturated" if saturated else "complete"
                total = sum(counts.values()) or 1
                if saturated:
                    out.write(f"{name}\t{status}\t<saturated>\t{calls}\t1\n")
                    continue
                for value, n in counts.most_common():
                    out.write(f"{name}\t{status}\t{value}\t{n}\t"
                              f"{n / total:.6f}\n")
        print(f"wrote {args.output}")


if __name__ == "__main__":
    main()
