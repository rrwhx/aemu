#!/usr/bin/env python3
"""Emit compact guest syscall tables. Optionally verify Linux names against QEMU."""
import argparse
from pathlib import Path

QEMU_TABLES = {
    "i386": "i386/syscall_32.tbl",
    "x86_64": "x86_64/syscall_64.tbl",
    "aarch64": "aarch64/syscall_64.tbl",
    "loongarch64": "loongarch64/syscall.tbl",
    "riscv64": "riscv/syscall.tbl",
}


def rows(path):
    for lineno, line in enumerate(path.read_text().splitlines(), 1):
        fields = line.partition("#")[0].split()
        if fields:
            yield lineno, fields


def load(path):
    tables = {arch: {} for arch in (*QEMU_TABLES, "int80")}
    groups = {"generic": ("aarch64", "loongarch64", "riscv64"),
              "i386": ("i386", "int80"), "i386-only": ("i386",)}
    for lineno, (nr, abi, name, *alias) in rows(path):
        op, = alias or [name]
        for arch in groups.get(abi, abi.split(",")):
            if arch not in tables or int(nr) in tables[arch]:
                raise SystemExit(f"{path}:{lineno}: unknown ABI or duplicate number {arch} {nr}")
            tables[arch][int(nr)] = (name, op)
    return tables


def verify(tables, root):
    for arch, filename in QEMU_TABLES.items():
        source = root / "linux-user" / filename
        abis = {"common", "i386" if arch == "i386" else "64"}
        if arch == "riscv64":
            abis.add("riscv")
        names = {(int(fields[0]), fields[2]) for _, fields in rows(source) if fields[1] in abis}
        for nr, (name, _) in tables[arch].items():
            if (nr, name) not in names:
                raise SystemExit(f"{source}: no {arch} syscall {nr} {name}")
        print(f"{arch}: verified {len(tables[arch])} syscall numbers")


def generate(tables, arch):
    print("/* Generated from linux-user/syscall.tbl. */")
    ops = sorted({op for table in tables.values() for _, op in table.values()})
    print("typedef enum LinuxSyscall {\n    SC_UNKNOWN,")
    for op in ops:
        print(f"    SC_{op.upper()},")
    print("} LinuxSyscall;")
    print(f'_Static_assert({len(ops)} <= UINT8_MAX, "syscall table entry width");')

    def emit(name, abi):
        print(f"static const uint8_t {name}_syscalls[] = {{")
        for nr, (_, op) in sorted(tables[abi].items()):
            print(f"    [{nr}] = SC_{op.upper()},")
        print("};")

    if arch in ("i386", "x86_64"):
        emit("i386", "i386" if arch == "i386" else "int80")
    if arch != "i386":
        emit("native", arch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("table", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--arch", choices=QEMU_TABLES)
    mode.add_argument("--qemu-src", type=Path)
    args = parser.parse_args()
    tables = load(args.table)
    if args.arch:
        generate(tables, args.arch)
    else:
        verify(tables, args.qemu_src)


if __name__ == "__main__":
    main()
