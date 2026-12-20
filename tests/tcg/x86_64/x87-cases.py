#!/usr/bin/env python3
"""Instantiate every long-mode x87 encoding in QEMU's x86.csv."""
import argparse
import csv
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("table", type=Path)
parser.add_argument("output", type=Path)
args = parser.parse_args()


def encode(encoding, tags):
    result = [0x66] if tags == "operand16" else []
    for byte in encoding.split():
        if byte == "REX.W":
            result.append(0x48)
        elif byte.startswith("/"):
            result.append((int(byte[1:]) << 3) | 7)  # [rdi]
        elif byte.endswith("+i"):
            result.append(int(byte[:-2], 16) + 1)  # ST(1)
        else:
            result.append(int(byte, 16))
    return result


rows = csv.reader(line for line in args.table.open() if line.strip() and not line.startswith("#"))
with args.output.open("w") as out:
    seen = set()
    for row in rows:
        op = row[0].split()[0]
        if row[5] != "V" or not op.startswith("F") or row[6] not in ("", "FPU", "CMOV"):
            continue
        enc = tuple(encode(row[3], row[7]))
        if enc in seen:
            continue
        seen.add(enc)
        prepare = ""
        if op == "FLDCW":
            prepare = "movw $0x37f,(%%rdi);"
        elif op == "FXRSTOR" or op == "FXRSTOR64":
            prepare = "fxsave64 (%%rdi);"
        elif op == "FRSTOR":
            prepare = ("data16 fnsave (%%rdi); data16 frstor (%%rdi);" if 0x66 in enc
                       else "fnsave (%%rdi); frstor (%%rdi);")
        elif op == "FLDENV":
            prepare = ("data16 fnstenv (%%rdi); data16 fldenv (%%rdi);" if 0x66 in enc
                       else "fnstenv (%%rdi); fldenv (%%rdi);")
        # Numeric stores are architecturally visible. Control/environment
        # saves also include model-specific pointers and reserved bytes.
        check_mem = int("m" in row[0] and op.startswith(("FST", "FIST", "FBST"))
                        and op not in ("FSTENV", "FSTCW", "FSTSW"))
        raw = ",".join(hex(x) for x in enc)
        print(f'CASE("{row[0]}", "{prepare}", ".byte {raw}", {check_mem})', file=out)
print(f"generated {len(seen)} x87 encodings")
