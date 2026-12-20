#!/usr/bin/env python3
"""Build the original test kernels with an offline SM100a assembler."""
import argparse
from pathlib import Path
import struct
import subprocess

from cubin import kernel_text

HERE = Path(__file__).resolve().parent


def generate():
    source = (HERE / "kernels.ptx").read_text()
    template = (HERE / "tensor.ptx.in").read_text()
    scale_template = (HERE / "scales.ptx.in").read_text()
    for name, kind, scale in (
        ("tensor", "f16", None),
        ("sparse_tf32", "tf32", None),
        ("narrow", "f8f6f4", None),
        ("integer", "i8", None),
        ("scaled", "mxf4nvf4.block_scale.scale_vec::4X", "e4m3"),
        ("mx4", "mxf4.block_scale.scale_vec::2X", "ue8m0"),
        ("mx8", "mxf8f6f4.block_scale.scale_vec::1X", "ue8m0"),
    ):
        base, step = ("0x30403838", "8") if scale == "e4m3" else ("0x7f7f7f7f", "1")
        setup = scale_template.replace("@BASE@", base).replace("@STEP@", step) if scale else ""
        sparse = name == "sparse_tf32"
        if sparse:
            setup = (HERE / "sparsity.ptx.in").read_text()
        body = template.replace("@NAME@", name).replace("@KIND@", kind)
        body = body.replace("@MODE@", ".sp" if sparse else "")
        body = body.replace("@META@", "[%r7], " if sparse else "")
        source += "\n" + body.replace("@PREPARE@", setup).replace(
            "@SCALE_ADDRS@", "[%r7], [%r6], " if scale else "")
    return source


def fixtures(cubin, out):
    """Keep a small direct-QMD check runnable without CUDA tools."""
    code = dict(kernel_text(cubin))
    lines = ["/* Generated from kernels.ptx by assemble.py with ptxas 12.8.93. */"]
    for symbol in ("vecadd", "reduce", "histogram", "half_tile", "collect", "exchange",
                   "peers", "private_words", "strides", "transpose_tile", "named_barriers",
                   "mixed_tile", "async_copy"):
        lines.append(f"static const _Alignas(16) uint64_t {symbol}_code[] = {{")
        for lo, hi in struct.iter_unpack("<QQ", code[symbol]):
            lines.append(f"    0x{lo:016x}ULL, 0x{hi:016x}ULL,")
        lines.append("};")
    out.write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ptxas", default="ptxas")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--fixtures", type=Path, help="also export SASS for the tool-free tests")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    ptx = args.output / "workloads.ptx"
    cubin = ptx.with_suffix(".cubin")
    ptx.write_text(generate())
    subprocess.run([args.ptxas, "-arch=sm_100a", "-O3", ptx, "-o", cubin], check=True)
    if args.fixtures:
        fixtures(cubin, args.fixtures)


if __name__ == "__main__":
    main()
