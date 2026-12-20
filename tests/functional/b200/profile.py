#!/usr/bin/env python3
"""Summarize GB100 warp execution and optionally identify CUBIN kernels."""
import argparse
import json
import math
from collections import Counter, defaultdict
from pathlib import Path
import re
from zlib import crc32

from cubin import kernel_text


def read_trace(path):
    grids = defaultdict(Counter)
    with path.open() as trace:
        for line in trace:
            if not line.startswith("gb100 profile "):
                continue
            record = dict(field.split("=", 1) for field in line.split()[2:])
            key = record.pop("entry"), record.pop("crc")
            grids[key].update({name: int(value) for name, value in record.items()})
            grids[key]["calls"] += 1
    return grids


def workload(grids):
    # Virtual entry addresses can change between runs. Do not compare
    # timings across different kernels, op counts or memory workloads.
    return Counter((crc, tuple(sorted((k, v) for k, v in stats.items() if k != "host_ns")))
                   for (_, crc), stats in grids.items())


def snapshot(grids):
    # Omit relocated addresses but keep per-kernel counts, including
    # distinct kernels with the same 256-byte code fingerprint.
    rows = [{"crc": crc, **dict(values), "copies": count}
            for (crc, values), count in sorted(workload(grids).items())]
    return {"kernels": rows, "host_ns": sum(row["host_ns"] for row in grids.values())}


def compare(grids, baseline, limit):
    with baseline.open() as f:
        if f.read(1) == "{":
            f.seek(0)
            before = json.load(f)
        else:
            before = snapshot(read_trace(baseline))
    after = snapshot(grids)
    if after["kernels"] != before["kernels"]:
        raise SystemExit("GPU workload differs from baseline")
    old, new = before["host_ns"], after["host_ns"]
    if min(old, new) <= 0:
        raise SystemExit("missing GPU timing")
    print(f"Engine time {old / 1e6:.3f} -> {new / 1e6:.3f} ms, {old / new:.3f}x speedup")
    if limit is not None and new > old * (1 + limit / 100):
        raise SystemExit(f"GPU slowdown exceeds {limit:g}%")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--cubins", type=Path, help="directory of extracted *.cubin images")
    parser.add_argument("--require", metavar="REGEX", help="require a unique kernel match")
    parser.add_argument("--top", type=int, default=10)
    parser.add_argument("--baseline", type=Path, help="reference GB100 trace or saved profile")
    parser.add_argument("--save", type=Path, help="save a compact JSON baseline after validation")
    parser.add_argument("--max-slowdown", type=float, metavar="PERCENT",
                        help="fail if engine time increases by more than this percentage")
    args = parser.parse_args()
    if args.max_slowdown is not None and (not args.baseline or args.max_slowdown < 0 or
                                          not math.isfinite(args.max_slowdown)):
        parser.error("--max-slowdown requires a nonnegative percentage and --baseline")
    if args.require and not args.cubins:
        parser.error("--require needs --cubins")
    grids = read_trace(args.log)
    if not grids:
        parser.error("no GB100 profiles (build with STAT=1 and pass -d gb100)")
    symbols = defaultdict(set)
    if args.cubins:
        for path in args.cubins.glob("*.cubin"):
            for name, text in kernel_text(path):
                if len(text) >= 256:
                    symbols[f"{crc32(text[:256]):08x}"].add(name)
    total = Counter()
    found = set()
    print("  Host ms    Grids       Issues  Entry               CRC32     Kernel")
    entries = sorted(grids.items(), key=lambda item: -item[1]["host_ns"])
    for i, ((entry, crc), stats) in enumerate(entries):
        total.update(stats)
        candidates = symbols.get(crc) if crc != "00000000" else None
        name = "-"
        if candidates:
            name = next(iter(candidates)) if len(candidates) == 1 else "(ambiguous)"
            if len(candidates) == 1 and stats["issued"]:
                found.add(name)
        if i < args.top:
            print(f'{stats["host_ns"]/1e6:9.2f} {stats["calls"]:8} {stats["issued"]:12}  '
                  f'{entry:18}  {crc}  {name}')
    split = total["split"] / max(1, total["issued"])
    print(f'{total["calls"]} grids, {total["issued"]} warp instructions, {split:.2%} split issues')
    print(f'Global reads {total["loads"]} ({total["read_bytes"]} B), '
          f'writes {total["stores"]} ({total["written_bytes"]} B), '
          f'Tensor Core MACs {total["tensor_macs"]}')
    print(f'GPU engine time {total["host_ns"] / 1e6:.3f} ms')
    if args.baseline:
        compare(grids, args.baseline, args.max_slowdown)
    opcodes = [(k, v) for k, v in total.most_common() if k.isupper()]
    print("Top opcodes", " ".join(f"{k}={v}" for k, v in opcodes[:args.top]))
    if args.require:
        matches = sorted(name for name in found if re.search(args.require, name))
        if not matches:
            parser.error(f"no issued kernel uniquely matches {args.require!r}")
        for name in matches:
            print(f"Matched {name}")
    if args.save:
        if not total["host_ns"] or not total["issued"]:
            parser.error("a baseline needs executed instructions and timing")
        args.save.write_text(json.dumps(snapshot(grids), sort_keys=True, indent=2) + "\n")


if __name__ == "__main__":
    main()
