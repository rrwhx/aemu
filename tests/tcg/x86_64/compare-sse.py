#!/usr/bin/env python3
"""Compare native SSE transcripts, validating reciprocal estimates against
the ISA's 1.5 * 2^-12 relative-error bound instead of a particular CPU's LUT."""
import math
from pathlib import Path
import re
import struct
import sys


def words(line):
    value = int("".join(line.split(" = ")[1].split()), 16)
    return struct.unpack("<8I", value.to_bytes(32, "little"))


def fp(word):
    return struct.unpack("<f", struct.pack("<I", word))[0]


def validated(path):
    lines = path.read_text().splitlines()
    start = lines.index("F32:") + 1
    initial = {line.split()[0]: words(line) for line in lines[start:start + 20]}
    result = []
    i = 0
    while i < len(lines):
        line = lines[i]
        result.append(line)
        i += 1
        m = re.fullmatch(r"\s*\d+ (RCPPS|RCPSS|RSQRTPS|RSQRTSS) xmm(\d+),(.+)", line)
        if not m:
            continue
        op, reg, source = m.groups()
        dest = "ymm" + reg
        if source.startswith("xmm"):
            src = initial["ymm" + source[3:]]
        else:
            offset = int(re.fullmatch(r"(?:XMMWORD|DWORD) PTR (\d+)\[rdx\]", source)[1])
            src = initial["mem" + str(offset // 32)][offset % 32 // 4:]
        assert lines[i].startswith(dest + " = "), line
        got = words(lines[i])
        lanes = 4 if op.endswith("PS") else 1
        assert got[lanes:] == initial[dest][lanes:], line
        for x, y in zip(map(fp, src[:lanes]), map(fp, got[:lanes])):
            if op.startswith("RSQRT") and x < 0:
                assert math.isnan(y), line
            else:
                ideal = 1 / (math.sqrt(x) if op.startswith("RSQRT") else x)
                assert abs(y - ideal) <= abs(ideal) * 1.5 / 4096, line
        # The next line is a decimal rendering of the validated register.
        assert lines[i + 1].startswith(" "), line
        i += 2
    return result


if validated(Path(sys.argv[1])) != validated(Path(sys.argv[2])):
    raise SystemExit("SSE result/flags/memory transcripts differ")
