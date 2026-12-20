#!/usr/bin/env python3
"""Probe one encoding per blackwell-isa modifier group and summarize issued operations."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

from profile import read_trace

ROOT = Path(__file__).resolve().parents[3]
# Compile the same decoder as the device. A mnemonic may have several
# encodings, while several encodings can share a single execution path.
PROBE = """
#include "qemu/osdep.h"
#include "hw/accel/b200/internal.h"
#include "hw/accel/b200/decode.inc"
int main(void)
{
    uint64_t lo, hi;
    while (scanf("%" SCNx64 " %" SCNx64, &lo, &hi) == 2) {
        puts(b200_opcode_name(decode(lo, hi)));
    }
    return 0;
}
"""


def decode(samples):
    words = "".join(f"{x & (2**64 - 1):x} {x >> 64:x}\n" for x in samples)
    with tempfile.TemporaryDirectory() as work:
        probe = Path(work) / "decode"
        cc = shlex.split(os.environ.get("HOST_CC", "cc"))
        subprocess.run([*cc, "-I.", "-Iinclude", "-include", "include/exec/poison-shared.h",
                        "-DCONFIG_STAT", "-x", "c", "-", "-o", probe],
                       cwd=ROOT, input=PROBE, text=True, check=True)
        result = subprocess.run([probe], input=words, capture_output=True, text=True, check=True)
    decoded = result.stdout.splitlines()
    if len(decoded) != len(samples):
        raise ValueError("incomplete decoder output")
    return decoded


def fields(line):
    return dict(part.split("=", 1) for part in line.split() if "=" in part)


def channel(row):
    # Independent RM clients can reuse the same channel handle.
    return row.get("client"), row["channel"]


def failed_words(log):
    # Old logs store the launch entry and error code on separate lines.
    # Keep channels independent when compute contexts are interleaved.
    starts, pending = {}, {}
    with log.open(errors="replace") as trace:
        for line in trace:
            if line.startswith("gb100 QMD=") and " launch " in line:
                row = fields(line)
                starts[channel(row)] = int(row["pc"], 0)
            elif line.startswith("gb100 compute failure "):
                row = fields(line)
                ch = channel(row)
                pc = int(row["pc"], 0)
                start = int(row["entry"], 0) if "entry" in row else starts.get(ch, pc)
                pending[ch] = (row["insn"], pc - start, row["warp"], row["cta"])
            elif line.startswith("gb100 grid "):
                row = fields(line)
                failure = pending.pop(channel(row), None)
                if failure and row["error"] == "3":  # AEMU_ACCEL_BAD_INSN
                    yield failure
            elif "instruction=" in line and "kernel=" in line:
                row = fields(line)
                if row.get("code") == "3":
                    yield row["instruction"], int(row["pc"], 0), row["warp"], row["kernel"]


def extract(logs, output, check):
    cases = {}
    for log in logs:
        for word, offset, warp, origin in failed_words(log):
            if len(word) != 32:
                raise ValueError(f"invalid SM100 word in {log}")
            value = int(word, 16)
            location = f"{log} offset={offset:#x} warp={warp} origin={origin}"
            cases.setdefault(value, []).append(location)
    if not cases:
        raise SystemExit("no failed SASS instructions in input logs")
    decoded = decode(cases)
    output.mkdir(parents=True, exist_ok=True)
    for (value, locations), op in zip(cases.items(), decoded):
        # Preserve all 128 bits, including scheduling and operand fields.
        (output / f"{value:032x}.bin").write_bytes(value.to_bytes(16, "little"))
        print(f"{value:032x} {op} count={len(locations)} {locations[0]}")
    (output / "cases.json").write_text(json.dumps(
        {f"{value:032x}": locations for value, locations in cases.items()}, indent=2) + "\n")
    if check and "INVALID" in decoded:
        raise SystemExit(f"{decoded.count('INVALID')} words still fail to decode")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("database", nargs="?", type=Path, help="sm100a.json used by gen-sass.py")
    parser.add_argument("--log", type=Path, action="append", default=[], help="GB100 trace or CUDA log")
    parser.add_argument("--missing", action="store_true", help="list unmatched representative words")
    parser.add_argument("--extract", type=Path, help="extract failed instructions from --log into DIR")
    parser.add_argument("--check", action="store_true", help="fail if extracted words still lack decoders")
    args = parser.parse_args()
    if args.extract:
        if not args.log or args.database or args.missing:
            parser.error("--extract requires --log and no database")
        return extract(args.log, args.extract, args.check)
    if not args.database or args.check:
        parser.error("provide a database or use --extract with --log")
    samples = {}
    for name, row in json.loads(args.database.read_bytes())["instructions"].items():
        for modifiers, record in row["mod_groups"].items():
            samples[name, modifiers] = int(record["and_base"], 16)
    if not samples:
        parser.error("empty database")
    decoded = decode(samples.values())
    for ((name, mods), bits), op in zip(samples.items(), decoded):
        if op == "INVALID" and args.missing:
            print(f"{bits:032x} {name} {mods or '-'}")
    missing = decoded.count("INVALID")
    print(f"representative words={len(decoded)} decoded={len(decoded)-missing} missing={missing}")
    for log in args.log:
        counts = Counter()
        for grid in read_trace(log).values():
            counts.update({k: v for k, v in grid.items() if k.isupper()})
        if not counts:
            parser.error(f"no issued instructions in {log}")
        print(f"{log} issued={sum(counts.values())} operations={len(counts)}")
        print(" ".join(f"{k}={v}" for k, v in counts.most_common()))


if __name__ == "__main__":
    main()
