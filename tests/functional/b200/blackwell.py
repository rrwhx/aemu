#!/usr/bin/env python3
"""Assemble a fused SM100a attention kernel and check it against CPU softmax."""
import argparse
import math
from pathlib import Path
import struct
import subprocess

HERE = Path(__file__).resolve().parent


def attention():
    # Materialize register vectors so the test exercises the native fragment
    # layout. Each lane holds one full row of the 128 x 16 score matrix.
    def registers(prefix, start, count):
        return ",".join(f"%{prefix}{i}" for i in range(start, start + count))

    source = (HERE / "attention.ptx.in").read_text()
    source = source.replace("@SCORES@", registers("f", 0, 16))
    source = source.replace("@PROBS@", registers("r", 8, 8))
    source = source.replace("@MAX@", "\n".join(
        f"    max.f32 %f16,%f16,%f{i};" for i in range(1, 16)))
    source = source.replace("@EXP@", "\n".join(
        f"    sub.f32 %f{i},%f{i},%f16;\n"
        f"    mul.f32 %f{i},%f{i},0f3eb8aa3b;\n"
        f"    ex2.approx.f32 %f{i},%f{i};\n"
        f"    add.f32 %f17,%f17,%f{i};" for i in range(16)))
    source = source.replace("@PACK@", "\n".join(
        f"    mul.f32 %f18,%f{i},%f17;\n"
        f"    mul.f32 %f19,%f{i+1},%f17;\n"
        f"    cvt.rn.f16x2.f32 %r{8+i//2},%f19,%f18;" for i in range(0, 16, 2)))
    return source.replace("@OUTPUT@", "\n".join(
        f"    st.global.v4.f32 [%d6+{4*i}],{{{registers('f', i, 4)}}};"
        for i in range(0, 16, 4)))


def inputs():
    data = bytearray(3 * 4096)
    matrices = []
    for plane, rows in enumerate((128, 16, 16)):
        matrix = []
        for i in range(rows):
            row = [((i*17 + k*7 + i*k*3 + plane*13) % 31 - 15) / 8 for k in range(16)]
            for k, value in enumerate(row):
                offset = plane*4096 + (k//8)*2048 + i*16 + (k%8)*2
                struct.pack_into("<e", data, offset, value)
            matrix.append(row)
        matrices.append(matrix)
    q, keys, values = matrices
    expected = []
    for query in q:
        scores = [sum(a*b for a, b in zip(query, key)) / 4 for key in keys]
        weights = [math.exp(s - max(scores)) for s in scores]
        total = sum(weights)
        probs = [struct.unpack("<e", struct.pack("<e", v/total))[0] for v in weights]
        expected.extend(sum(a*b for a, b in zip(probs, col)) for col in values)
    return data, expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--ptxas", default="ptxas")
    parser.add_argument("--assemble-only", action="store_true")
    args = parser.parse_args()
    root = args.output
    root.mkdir(parents=True, exist_ok=True)
    code = root / "attention.ptx"
    cubin = code.with_suffix(".cubin")
    code.write_text(".version 8.7\n.target sm_100a\n.address_size 64\n" + attention())
    subprocess.run([args.ptxas, "-arch=sm_100a", code, "-o", cubin], check=True)
    src, out = root / "attention.in", root / "attention.out"
    data, expected = inputs()
    src.write_bytes(data)
    (root / "attention.ref").write_bytes(struct.pack(f"<{len(expected)}f", *expected))
    if args.assemble_only:
        return
    subprocess.run([args.build_dir / "aemu-cuda", cubin, "--run", "attention", "--block", "128",
                    "--arg", f"out={4*len(expected)}:{out}", "--arg", f"in={src}"], check=True)
    values = struct.unpack(f"<{len(expected)}f", out.read_bytes())
    for i, (actual, ref) in enumerate(zip(values, expected)):
        if not math.isclose(actual, ref, rel_tol=1e-5, abs_tol=1e-5):
            raise SystemExit(f"attention[{i}] got {actual}, expected {ref}")
    print(f"Fused SM100 attention passed, {len(expected)} outputs")


if __name__ == "__main__":
    main()
