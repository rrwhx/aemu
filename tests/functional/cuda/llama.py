#!/usr/bin/env python3
"""Run selected native kernels from llama.cpp b5046 and compare with CPU results."""
import argparse
import math
from pathlib import Path
import struct
import subprocess
import tempfile


def pack(fmt, values):
    return struct.pack(f"<{len(values)}{fmt}", *values)


def check(name, data, expected, tol=1e-5):
    values = struct.unpack(f"<{len(expected)}f", data)
    for i, (value, ref) in enumerate(zip(values, expected)):
        if not math.isclose(value, ref, abs_tol=tol, rel_tol=tol):
            raise AssertionError(f"{name}[{i}] = {value}, expected {ref}")
    print(f"{name}: {len(values)} results passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernels", type=Path, help="directory of NAME.cu.1.sm_100.cubin files")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    args = parser.parse_args()
    tool = args.build_dir / "aemu-cuda"

    def launch(module, prefix, params, grid=1, block=32, shared=0):
        image = args.kernels / f"{module}.cu.1.sm_100.cubin"
        entries = subprocess.check_output([tool, image, "--list"], text=True)
        name, = [l.split()[1] for l in entries.splitlines() if l.startswith("[") and
                 prefix in l.split()[1]]
        with tempfile.TemporaryDirectory() as work:
            output = Path(work) / "result"
            cmd = [tool, image, "--run", name, "--grid", str(grid), "--block", str(block),
                   "--shared", str(shared)]
            for i, v in enumerate(params):
                if isinstance(v, bytes):
                    path = Path(work) / f"in{i}"
                    path.write_bytes(v)
                    arg = f"in={path}"
                elif isinstance(v, str) and v.startswith("out="):
                    arg = f"{v}:{output}"
                else:
                    arg = f"u32={v}" if isinstance(v, int) else v
                cmd += ["--arg", arg]
            subprocess.run(cmd, check=True, timeout=20)
            return output.read_bytes()

    x = [(i - 31) / 16 for i in range(64)]
    input_bytes = pack("f", x)
    y = launch("norm", "_Z12rms_norm_f32ILi32EE",
               [input_bytes, "out=256", 32, "u64=32", "u64=64", "u64=64", "f32=1e-5"], grid=2)
    rows = [x[:32], x[32:]]
    check("RMSNorm", y, [v / math.sqrt(sum(t*t for t in row)/32 + 1e-5)
                         for row in rows for v in row])

    y = launch("softmax", "_Z12soft_max_f32ILb1ELi32ELi32Ef",
               [input_bytes, "u64=0", "out=256", 32, 2, "f32=1", "f32=0", "f32=1", "f32=1", 1],
               grid=2, shared=256)
    check("Softmax", y, [math.exp(v) / sum(math.exp(t) for t in row)
                         for row in rows for v in row])
    y = launch("rope", "_Z9rope_normILb1ELb0Ef", [
        input_bytes, "out=256", 32, 2, 32, 64, 32, pack("i", [3]), "f32=1", "f32=0", "f32=1",
        "u64=0", "f32=0.5", "u64=0"], grid=2, block="1,16")
    ref = []
    for row in rows:
        for i in range(16):
            a, b = row[2*i:2*i+2]
            angle = 3 * 0.5**i
            ref.extend([a*math.cos(angle)-b*math.sin(angle), a*math.sin(angle)+b*math.cos(angle)])
    check("RoPE", y, ref)
    matrix = [(i % 19 - 9)/4 for i in range(128)]
    y = launch("mmv", "_Z11mul_mat_vecI6__halffLi32EE", [
        pack("e", matrix), input_bytes, "out=8",
        *[f"u64={i}" for i in (32, 64, 1, 128, 64, 2, 1, 128, 64, 2)]], grid=2, shared=128)
    check("FP16 GEMV", y, [sum(a*b for a, b in zip(x, matrix[i:i+64])) for i in (0, 64)])

    for name, fn in [("tanh", math.tanh), ("step", lambda x: float(x > 0)), ("sqrt", math.sqrt)]:
        values = list(map(abs, x)) if name == "sqrt" else x
        y = launch("unary", f"op_{name}EfEEf", [pack("f", values), "out=256", 64], grid=2)
        check(name, y, [fn(t) for t in values])

    for label, stride, decoder in [("q4_0", 18, "dequantize_q4_0"),
                                   ("q8_0", 34, "cpy_blck_q8_0_f32")]:
        values = list(range(-8, 8))*4
        if label == "q8_0":
            values[0] = values[32] = 127
        plain = [32, 2, 1, 4, 128, 256, 256]
        packed = [32, 2, 1, stride, stride, 2*stride, 2*stride]
        q = launch("cpy", f"cpy_blck_f32_{label}", [pack("f", values), f"out={2*stride}", 64,
                                                   *plain, *packed, "u64=0", 0], grid=2, block=1)
        y = launch("cpy", decoder, [q, "out=256", 64, *packed, *plain, "u64=0", 0], grid=2, block=1)
        check(label + " round trip", y, values)

    # Two 32-value blocks. Force scale=1 for each activation block.
    x = [127 if i % 32 == 0 else i % 15 - 7 for i in range(64)]
    quant = launch("quantize", "_Z13quantize_q8_1", [pack("f", x), "out=72", "u64=64", "u64=64"],
                   block=64)
    expected = b"".join(struct.pack("<ee32b", 1, sum(x[i:i+32]), *x[i:i+32]) for i in (0, 32))
    if quant != expected:
        raise AssertionError("Q8_1 quantization mismatch")
    for kind, label in [(2, "Q4_0"), (8, "Q8_0")]:
        data = bytearray()
        weights = [(i * 5 % 16 - 8) for i in range(128)]
        for i in range(0, 128, 32):
            data += pack("e", [0.5])
            if kind == 2:
                data += bytes((weights[j]+8) | ((weights[j+16]+8) << 4) for j in range(i, i+16))
            else:
                data += pack("b", weights[i:i+32])
        y = launch("mmvq", f"_Z13mul_mat_vec_qIL9ggml_type{kind}ELi1EE",
                   [bytes(data), quant, "out=8", 64, 2, 64, 2], grid=2, block="32,4")
        check(label + " GEMV", y, [sum(a*b*0.5 for a,b in zip(x, weights[i:i+64]))
                                   for i in (0, 64)])


if __name__ == "__main__":
    main()
