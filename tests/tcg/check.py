#!/usr/bin/env python3
"""Run the shared instruction comparisons against a local QEMU build."""
import argparse
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--qemu-src", type=Path, required=True)
    parser.add_argument("--qemu-build", type=Path, help="defaults to QEMU_SRC/build")
    parser.add_argument("--family", action="append", choices=["x86", "aarch64", "loongarch64", "riscv64"],
                        help="repeat to select families. x86 runs both ABIs")
    parser.add_argument("--extended", action="store_true", help="also test vector state, faults and system mode")
    parser.add_argument("--spike-encoding", type=Path, help="include Spike scalar and vector encodings")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    source = args.qemu_src.resolve()
    qemu = (args.qemu_build or source / "build").resolve()
    families = args.family or ["x86", "aarch64", "loongarch64", "riscv64"]
    total = 0

    def check(suite, *options):
        nonlocal total
        print(f"Running {suite}", flush=True)
        cmd = [sys.executable, HERE / f"{suite}.py", *options]
        result = subprocess.run(cmd)
        if result.returncode:
            sys.exit(f"{suite} failed (status {result.returncode})")
        total += 1

    if "x86" in families:
        for suite in ("crypto", "3dnow"):
            check(f"x86_64/{suite}-diff", build, qemu)
        if args.extended:
            check("x86_64/apx-diff", build / "aemu-x86_64", "--qemu", qemu / "qemu-x86_64")
    if "aarch64" in families:
        arm = (build / "aemu-aarch64", "--qemu", qemu / "qemu-aarch64")
        for suite in ("isa", "structure", "extension"):
            check(f"aarch64/{suite}-diff", *arm)
        if args.extended:
            for suite in ("control", "sve", "sme"):
                check(f"aarch64/{suite}-diff", *arm)
            for suite in ("abort", "trap"):
                check(f"aarch64/{suite}-diff", build / "aemu-system-aarch64",
                      "--qemu", qemu / "qemu-system-aarch64")
    if "loongarch64" in families:
        loong = (source, qemu / "qemu-loongarch64", build / "aemu-loongarch64")
        check("loongarch64/register-diff", *loong, "--seeds", "8" if args.extended else "1")
        check("loongarch64/memory-diff", *loong)
        if args.extended:
            check("loongarch64/control", *loong)
            check("loongarch64/system-state", build / "aemu-system-loongarch64",
                  qemu / "qemu-system-loongarch64")
    if "riscv64" in families:
        rv, ref = build / "aemu-riscv64", qemu / "qemu-riscv64"
        check("riscv64/extension-diff", rv, ref)
        if args.extended:
            check("riscv64/profile-env", rv)
        if args.spike_encoding:
            for suite in ("scalar-diff", "vector"):
                check(f"riscv64/{suite}", rv, args.spike_encoding, "--qemu", ref)
    print(f"{total} instruction suites passed")


if __name__ == "__main__":
    main()
