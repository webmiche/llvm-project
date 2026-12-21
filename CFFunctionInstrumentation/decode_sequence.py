#!/usr/bin/env python3
"""
Decode a sequence-mode trace (cff_seq_<pid>.bin + cff_seq_<pid>.names)
written by runtime/cff_runtime.c with CFF_SEQUENCE=1.

Each record is varint(id), zigzag-varint(value), varint(repeat): function
`id` returned `value` `repeat` times in a row, with no other instrumented
return in between. Records are in call order across all functions.

Usage:
    decode_sequence.py cff_seq_<pid>.bin            # "<function> <value> x<repeat>"
    decode_sequence.py cff_seq_<pid>.bin --expand   # one line per call
    decode_sequence.py cff_seq_<pid>.bin --stats
"""
from argparse import ArgumentParser
from collections import Counter
from pathlib import Path


def read_names(bin_path):
    names = {}
    names_path = Path(bin_path).with_suffix(".names")
    with open(names_path) as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) >= 2:
                names[int(parts[0])] = parts[1]
    return names


def records(bin_path):
    """Yield (id, value, repeat) tuples in call order."""
    data = Path(bin_path).read_bytes()
    pos, end = 0, len(data)

    def varint():
        nonlocal pos
        result = shift = 0
        while True:
            byte = data[pos]
            pos += 1
            result |= (byte & 0x7F) << shift
            if byte < 0x80:
                return result
            shift += 7

    while pos < end:
        fid = varint()
        zz = varint()
        repeat = varint()
        value = (zz >> 1) ^ -(zz & 1)
        yield fid, value, repeat


def main():
    parser = ArgumentParser(description=__doc__.splitlines()[1])
    parser.add_argument("bin", help="cff_seq_<pid>.bin")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--expand", action="store_true",
                       help="print one line per call instead of runs")
    group.add_argument("--stats", action="store_true",
                       help="print per-function call and value counts")
    args = parser.parse_args()

    names = read_names(args.bin)

    if args.stats:
        calls, values = Counter(), {}
        n_records = 0
        for fid, value, repeat in records(args.bin):
            n_records += 1
            calls[fid] += repeat
            values.setdefault(fid, Counter())[value] += repeat
        print(f"{n_records} records, {sum(calls.values())} calls, "
              f"{len(calls)} functions")
        for fid, n in calls.most_common():
            dist = ", ".join(f"{v}:{c}" for v, c in values[fid].most_common(8))
            print(f"{names.get(fid, fid)}\t{n}\t{dist}")
        return

    for fid, value, repeat in records(args.bin):
        name = names.get(fid, str(fid))
        if args.expand:
            for _ in range(repeat):
                print(f"{name} {value}")
        else:
            print(f"{name} {value} x{repeat}")


if __name__ == "__main__":
    main()
