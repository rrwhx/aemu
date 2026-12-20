#!/usr/bin/env python3
"""Check installed Linux x86-64 CUDA SDKs without requiring a GPU."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile


def check_launches(build, toolkit, tmp, env):
    # Use the same numerical and synchronization probes as the Linux driver.
    source = Path(__file__).resolve().parents[1] / "b200/nvidia"
    for name in ("vmGraph", "dynamic", "deviceGraph"):
        app = tmp / name
        command = [toolkit / "bin/nvcc", "-O2", "-std=c++17", "-arch=sm_100a",
                   "--cudart=shared", "-L", toolkit / "lib64", "-L", build / "cuda"]
        if name != "vmGraph":
            command.append("-rdc=true")
        subprocess.run([*command, source / f"{name}.cu", "-lcuda", "-o", app], check=True)
        subprocess.run([app], env=env, check=True, timeout=30)
        if name == "vmGraph":
            for fault in ("readonly", "unmap"):
                result = subprocess.run([app, fault], env=env, capture_output=True,
                                        check=True, text=True, timeout=30)
                if "Access fault returned 700" not in result.stdout:
                    raise SystemExit(f"{fault}: {result.stdout} {result.stderr}")
                print(f"vmGraph {fault} fault passed", flush=True)


def check(build, toolkit, tmp):
    compiler = [toolkit / "bin/nvcc", "-O2", Path(__file__).with_suffix(".cu").resolve()]
    app = tmp / "sample"
    subprocess.run([*compiler, "-arch=sm_100a", "--cudart=shared", "-L", toolkit / "lib64",
                    "-L", build / "cuda", "-lcuda", "-o", app], check=True)
    env = dict(os.environ, LD_LIBRARY_PATH=f"{build}/cuda:{build}")
    subprocess.run([app], env=env, check=True, timeout=30)
    check_launches(build, toolkit, tmp, env)
    for target in ("-arch=sm_100a", "-gencode=arch=compute_100,code=compute_100"):
        image, out = tmp / "kernel.fatbin", tmp / "output.bin"
        subprocess.run([*compiler, "-DKERNEL_ONLY", "--fatbin", target, "-o", image], check=True)
        out.unlink(missing_ok=True)
        subprocess.run([build / "aemu-cuda", image, "--run", "square", "--block", "32",
                        "--arg", f"out=128:{out}"], timeout=30, check=True,
                       env=dict(os.environ, AEMU_CUDA_PTXAS=str(toolkit / "bin/ptxas")))
        if out.read_bytes() != struct.pack("<32I", *(i * i + 3 for i in range(32))):
            raise SystemExit(f"incorrect results for {toolkit} {target}")
        print(f"{toolkit.name} {target} fatbin passed", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("toolkit", type=Path, nargs="+")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        for sdk in args.toolkit:
            check(args.build_dir.resolve(), sdk.resolve(), Path(tmp))
