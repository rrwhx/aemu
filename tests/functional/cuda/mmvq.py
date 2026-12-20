#!/usr/bin/env python3
"""Compare llama.cpp MMVQ, MMQ and softmax kernels on one or more AEMU builds."""
import argparse
from ctypes import c_float
import math
import statistics
import struct
import time
from contextlib import ExitStack
from functools import partial
from pathlib import Path

from probe_driver import Device, U32, kernel_index
from quantized import check_product, encode


def prepare_mmvq(gpu, kernels, width, rows, bits, weights, vector):
    quantize = gpu.module(kernels / "quantize.cu.1.sm_100.cubin")("_Z13quantize_q8_1")
    kind = 2 if bits == 4 else 8
    gemv = gpu.module(kernels / "mmvq.cu.1.sm_100.cubin")(f"ggml_type{kind}ELi1EE")
    packed, blocks = weights
    matrix = gpu.memory(len(packed), packed)
    x = gpu.memory(len(vector), vector)
    active = gpu.memory(36 * (width // 32))
    dst = gpu.memory(4 * rows)
    quantize(x, active, width, width, grid=width // 128, block=128)

    def run():
        gemv(matrix, active, dst, U32(width), U32(rows), U32(width), U32(rows), grid=rows, warps=4)

    run()
    check_product(gpu, active, dst, blocks, width, rows, bits)
    return run, lambda: gpu.read(dst, 4 * rows)


def prepare_softmax(gpu, kernels, width, rows):
    symbol = f"_Z12soft_max_f32ILb1ELi{width}ELi{width}Ef"
    softmax = gpu.module(kernels / "softmax.cu.1.sm_100.cubin")(symbol)
    values = [((i * 37 + i // 13) % 193 - 96) / 16 for i in range(rows * width)]
    data = struct.pack(f"<{len(values)}f", *values)
    src, dst = gpu.memory(len(data), data), gpu.memory(len(data))

    def run():
        softmax(src, 0, dst, U32(width), U32(rows), c_float(1), c_float(0),
                c_float(1), c_float(1), U32(1), grid=rows, block=width, shared=4 * width + 128)

    run()
    results = struct.unpack(f"<{len(values)}f", gpu.read(dst, len(data)))
    for pos in range(0, len(values), width):
        exps = [math.exp(x) for x in values[pos:pos + width]]
        total = sum(exps)
        for i, value in enumerate(exps):
            if not abs(results[pos + i] - value / total) <= 1e-5:
                raise ValueError(f"softmax mismatch at index {pos + i}")
    return run, lambda: gpu.read(dst, len(data))


def matrix_symbol(kind, columns, *, tiled, checked=False):
    if tiled:
        return f"mul_mat_qIL9ggml_type{int(kind)}ELi{columns}ELb{int(checked)}EE"
    return f"mul_mat_vec_qIL9ggml_type{int(kind)}ELi{columns}EE"


def prepare_q6(gpu, _kernels, module, symbol, packed, columns):
    import gguf
    kernel = gpu.module(module)(symbol)
    return quantized_product(gpu, kernel, packed, gguf.GGMLQuantizationType.Q6_K,
                             columns, tiled=columns > 8)


def mmq_runner(kernel, matrix, vector, dest, width, rows, columns, blocks):
    """Prepare a b6500 launch with one X tile and 128-row blocks."""
    shape = (width, rows, columns, blocks, columns, rows,
             1, 1, 0, 0, 0, 1, 1, 0, 0, 0, columns)
    # Destination IDs, padded weights, then warp-aligned Q8 tiles.
    shared = columns * 4 + 128 * 76 * 4 + (columns * 144 + 1023) // 1024 * 1024
    return partial(kernel, matrix, vector, 0, 0, dest, 0, *map(U32, shape),
                   grid=(rows + 127) // 128, warps=8, shared=shared)


def quantized_product(gpu, kernel, packed, kind, columns, *, tiled):
    """Pack Q8_1 activations for the b6500 MMVQ and MMQ kernel ABIs."""
    import gguf
    import numpy as np

    # Use exact scales and independently compute the product from the
    # decoded weights. Matrix row strides count quantization blocks.
    weights = gguf.dequantize(packed, kind)
    rows, width = weights.shape
    blocks = width // gguf.GGML_QUANT_SIZES[kind][0]
    x = np.arange(columns * width, dtype=np.int32)
    q = ((x * 37 + x // 128) % 255 - 127).astype("i1").reshape(columns, width // 32, 32)
    scales = 2. ** (np.arange(columns * width // 32) % 3 - 8).astype("f4")
    scales = scales.reshape(columns, width // 32)
    expected = (q * scales[..., None]).reshape(columns, width) @ weights.T
    matrix = gpu.memory(packed.nbytes, packed.tobytes())
    dest = gpu.memory(expected.nbytes, bytes(expected.nbytes))

    if not tiled:
        # MMVQ uses block_q8_1: half scale, half sum, 32 signed bytes.
        active = np.empty((columns, width // 32, 36), "u1")
        ds = np.stack((scales, scales * q.sum(axis=2)), axis=2)
        active[:, :, :4] = ds.astype("<f2").view("u1")
        active[:, :, 4:] = q
        vector = gpu.memory(active.nbytes, active.tobytes())
        # uint3 reciprocal, shift and divisor for a unit channel/sample ratio.
        unit = (U32 * 3)(1, 0, 1)
        args = (matrix, vector, 0, dest, U32(width), (U32 * 3)(),
                U32(blocks), U32(width // 32), U32(rows),
                unit, U32(0), U32(0), U32(0), unit, U32(0), U32(0), U32(0))
        grid = rows if columns == 1 else (rows + 1) // 2
        run = partial(kernel, *args, grid=grid, warps=4 if columns <= 4 else 2)
    else:
        # MMQ packs four FP32 scales before each 128-element column tile.
        active = np.empty((width // 128, columns, 144), "u1")
        active[:, :, :16] = scales.reshape(columns, -1, 4).transpose(1, 0, 2).view("u1")
        active[:, :, 16:] = q.reshape(columns, -1, 128).transpose(1, 0, 2)
        # The b6500 MMQ loader fetches complete tiles even for 32 columns.
        # Match its allocation of get_mmq_x_max_host() extra Q8 blocks.
        tile = active.tobytes() + bytes(128 * 144)
        vector = gpu.memory(len(tile), tile)
        run = mmq_runner(kernel, matrix, vector, dest, width, rows, columns, blocks)

    def read():
        return gpu.read(dest, expected.nbytes)

    run()
    np.testing.assert_allclose(np.frombuffer(read(), "<f4").reshape(expected.shape),
                               expected, rtol=2e-5, atol=2e-5)
    return run, read


def q6_cases(args):
    import gguf

    model = gguf.GGUFReader(args.q6_model)
    weight = next(w for w in model.tensors if w.name == "blk.0.attn_q.weight")
    if weight.tensor_type != gguf.GGMLQuantizationType.Q6_K or tuple(weight.shape) != (1024, 2048):
        raise ValueError("expected the Qwen3-0.6B Q6_K query matrix")
    packed = weight.data[:1024]
    resolve = kernel_index(args.kernels)
    for columns in (1, 6, 32, 128):
        symbol = matrix_symbol(weight.tensor_type, columns, tiled=columns > 8)
        compare(args, f"Q6_K 1024x1024x{columns}", prepare_q6,
                resolve(symbol), symbol, packed, columns)


def compare(args, label, setup, *inputs):
    with ExitStack() as stack:
        cases = []
        for build in args.build:
            gpu = stack.enter_context(Device(build / "libaemu-cuda.so"))
            cases.append(setup(gpu, args.kernels, *inputs))
        expected = cases[0][1]()
        times = [[] for _ in cases]
        for cycle in range(args.rounds):
            order = range(len(cases))
            for i in reversed(order) if cycle % 2 else order:
                launch, read = cases[i]
                start = time.perf_counter_ns()
                launch()
                elapsed = time.perf_counter_ns() - start
                if read() != expected:
                    raise ValueError(f"{args.build[i]} produced different output")
                times[i].append(elapsed / 1e6)
        baseline = statistics.median(times[0])
        for build, samples in zip(args.build, times):
            elapsed = statistics.median(samples)
            print(f"{label} {build}  {elapsed:.3f} ms  {baseline / elapsed:.3f}x")
            if args.max_slowdown is not None and elapsed > baseline * (1 + args.max_slowdown / 100):
                raise SystemExit(f"{label} slowdown exceeds {args.max_slowdown:g}%")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernels", type=Path)
    parser.add_argument("build", type=Path, nargs="+", help="build directory containing libaemu-cuda.so")
    parser.add_argument("--q6-model", type=Path, help="benchmark b6500 Q6_K CUBINs with this GGUF")
    parser.add_argument("--rounds", type=int, default=9)
    parser.add_argument("--softmax", action="store_true", help="also benchmark softmax.cu")
    parser.add_argument("--max-slowdown", type=float, metavar="PERCENT",
                        help="fail if a median exceeds the first build by this percentage")
    args = parser.parse_args()
    if args.max_slowdown is not None and (len(args.build) < 2 or
            not math.isfinite(args.max_slowdown) or args.max_slowdown < 0):
        parser.error("--max-slowdown requires two builds and a nonnegative finite percentage")
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if args.q6_model:
        if args.softmax:
            parser.error("--q6-model requires a separate b6500 CUBIN directory")
        return q6_cases(args)
    for width, rows, bits in [(896, 448, 4), (4864, 128, 4), (896, 448, 8), (512, 640, 4)]:
        weights = encode([((i * 37 + i // 77) % 51 - 25) / 32 for i in range(width * rows)], bits)
        vector = struct.pack(f"<{width}f", *[((i * 53 + i // 27) % 119 - 59) / 32 for i in range(width)])
        compare(args, f"Q{bits}_0 {rows}x{width}", prepare_mmvq, width, rows, bits, weights, vector)
    if args.softmax:
        for width in (32, 128, 512, 1024):
            rows = 32768 // width
            compare(args, f"softmax {rows}x{width}", prepare_softmax, width, rows)


if __name__ == "__main__":
    main()
