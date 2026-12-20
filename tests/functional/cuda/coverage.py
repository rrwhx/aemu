#!/usr/bin/env python3
"""Report SM100 static decode gaps using the same loader as aemu-cuda."""
import argparse
from pathlib import Path
import re
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path, help="modules or directories of *.cubin files")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    args = parser.parse_args()
    tool = args.build_dir / "aemu-cuda"
    modules = set()
    for path in args.inputs:
        if path.is_dir():
            modules.update(path.rglob("*.cubin"))
        else:
            modules.add(path)
    if not modules:
        parser.error("no CUBINs found")

    failed = kernels = partial = decoded = total = 0
    for image in sorted(modules):
        run = subprocess.run([tool, image, "--coverage"], capture_output=True, text=True)
        if run.returncode:
            failed += 1
            print(f"{image}: {run.stderr.strip()}", file=sys.stderr)
            continue
        for line in run.stdout.splitlines():
            match = re.search(r" decoded=(\d+)/(\d+)$", line)
            if match:
                known, count = map(int, match.groups())
                kernels += 1
                decoded += known
                total += count
                if known != count:
                    partial += 1
                    print(f"{image}: {line}")
    print(f"modules={len(modules)} load-errors={failed} kernels={kernels} "
          f"partial={partial} static-decode={decoded}/{total} missing={total-decoded}")
    return int(bool(failed or partial or not total))


if __name__ == "__main__":
    raise SystemExit(main())
