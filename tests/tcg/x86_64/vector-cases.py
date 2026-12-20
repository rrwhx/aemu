#!/usr/bin/env python3
"""Generate per-instruction psABI vector cases from QEMU's i386 TCG tests."""
import argparse
import csv
import importlib.util
import re
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("qemu", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("mmx_header", type=Path, nargs="?")
parser.add_argument("--level", choices=(1, 3), type=int, default=1)
args = parser.parse_args()
if args.level == 1 and args.mmx_header is None:
    parser.error("the v1 test needs the generated MMX header")
source = args.qemu / "tests/tcg/i386"
spec = importlib.util.spec_from_file_location("qemu_avx", source / "test-avx.py")
suite = importlib.util.module_from_spec(spec)
spec.loader.exec_module(suite)
features = {"SSE", "SSE2"}
if args.level == 3:
    features.update(("SSE3", "SSSE3", "SSE4_1", "SSE4_2", "AVX", "AVX2", "F16C", "FMA"))
else:
    features.add("MMX")

seen = set()
required = set()
covered = set()
if args.mmx_header:
    covered.update(re.findall(r'TEST\(\d+, "(\w+)', args.mmx_header.read_text()))
with (source / "x86.csv").open() as reference, args.output.open("w") as out:
    for row in csv.reader(suite.strip_comments(reference)):
        if row[5] != "V" or row[6] not in features:
            continue
        op, *operands = row[0].replace(",", "").split()
        required.add(op)
        if op in suite.ignore or row[6] == "MMX":
            continue
        try:
            generator = suite.InsnGenerator(op, operands)
            for case in generator.gen():
                if case not in seen:
                    print(f'TEST({len(seen)}, "{case}", {generator.optype})', file=out)
                    seen.add(case)
                    covered.add(op)
        except suite.SkipInstruction:
            continue
    print("#undef TEST", file=out)
if not seen:
    raise SystemExit("the instruction table did not produce any test cases")
# These forms have explicit checks in probe.S.
covered.update(("EMMS", "LDMXCSR", "STMXCSR", "FISTTP", "CRC32", "MOVNTI",
                "LFENCE", "MFENCE", "SFENCE", "VLDMXCSR", "VSTMXCSR", "VZEROALL", "VZEROUPPER"))
missing = sorted(required - covered)
if missing:
    raise SystemExit("missing SIMD tests for " + ", ".join(missing))
print(f"generated {len(seen)} operand variants; all {len(required)} SIMD mnemonics have cases")
