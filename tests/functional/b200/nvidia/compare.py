#!/usr/bin/env python3
"""Compare each GPU output of one guest binary with PantheonSim's SASS execution."""

import argparse
import math
import os
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent


def values(output):
    for row in output.splitlines():
        if row.startswith(b"GPU_VALUES "):
            for value in row.split()[1:]:
                yield struct.unpack(">f", bytes.fromhex(value.decode("ascii")))[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator", type=Path)
    parser.add_argument("kernel", type=Path)
    parser.add_argument("initrd", type=Path)
    parser.add_argument("directory", type=Path)
    parser.add_argument("vgpu", type=Path)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    name = args.executable.name
    counts = {"operations": 384, "transformer": 6656, "precision": 384}
    if name not in counts:
        parser.error(f"choose a packed executable from {', '.join(counts)}")
    out = args.directory
    out.mkdir(parents=True, exist_ok=True)
    with (out / "pantheon.log").open("wb") as log:
        subprocess.run([args.vgpu, "run", "--gpu", "nvidia/b200", args.executable.resolve(), "--values"],
                       stdout=log, stderr=subprocess.STDOUT, check=True, timeout=120,
                       env=dict(os.environ, VGPU_SASS="1", VGPU_SASS_LOG="1"))
    ref = (out / "pantheon.log").read_bytes()
    if b"running SASS:" not in ref or b"running PTX" in ref:
        raise SystemExit("No confirmed SASS execution in pantheon.log")
    subprocess.run([HERE / "run.sh", args.emulator, args.kernel, args.initrd, out, name, "--values"],
                   stdout=subprocess.DEVNULL, check=True)
    left = list(values((out / "serial.log").read_bytes()))
    right = list(values(ref))
    expected = counts[name]
    if len(left) != expected or len(right) != expected:
        raise SystemExit(f"{name} expected {expected} values, got {len(left)} and {len(right)}")
    max_error = 0.0
    for i, (actual, reference) in enumerate(zip(left, right)):
        if not (math.isfinite(actual) and math.isfinite(reference) and
                math.isclose(actual, reference, abs_tol=2e-5, rel_tol=2e-5)):
            raise SystemExit(f"{name} mismatch at {i}, AEMU {actual}, PantheonSim {reference}")
        max_error = max(max_error, abs(actual - reference))
    print(f"{name} matched {len(left)} outputs, maximum absolute error {max_error:g}")


if __name__ == "__main__":
    main()
