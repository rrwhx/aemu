#!/usr/bin/env python3
"""Check compiled llama.cpp b6500 kernels against unpacked CPU calculations."""
import argparse
import ctypes as ct
from hashlib import sha256
from pathlib import Path

import gguf
import numpy as np

from mmvq import matrix_symbol, mmq_runner, quantized_product
from probe_driver import Device, U32, kernel_index
from b200.nvidia import prefill

Type = gguf.GGMLQuantizationType
Q8_MMQ = "_Z17quantize_mmq_q8_1IL18mmq_q8_1_ds_layout0EE"


def weights(kind, rows, width):
    # Every nibble can index a different signed LUT element. Keep block
    # scales small and exact so a wrong byte selection is visible.
    block, size = gguf.GGML_QUANT_SIZES[kind]
    rng = np.random.default_rng(1234 + kind)
    packed = rng.integers(0, 256, (rows, width // block, size), dtype="u1")
    if kind == Type.MXFP4:
        packed[:, :, 0] = rng.integers(120, 124, (rows, width // block))
    else:
        scale = 1 / (256 if kind == Type.IQ4_XS else 16)
        packed[:, :, :2] = np.array([scale], dtype="<f2").view("u1")
    return packed.reshape(rows, -1)


def matrices(gpu, lookup):
    for kind in (Type.IQ4_NL, Type.IQ4_XS, Type.MXFP4):
        matrix = weights(kind, 128, 1024)
        for cols in range(1, 9):
            fn = lookup(matrix_symbol(kind, cols, tiled=False))
            quantized_product(gpu, fn, matrix, kind, cols, tiled=False)
        for cols in (8, 16, 24, 32, 40, 48, 64, 80, 96, 112, 128):
            for checked in (False, True):
                fn = lookup(matrix_symbol(kind, cols, tiled=True, checked=checked))
                rows = 117 if checked else 128
                quantized_product(gpu, fn, matrix[:rows], kind, cols, tiled=True)
        print(f"{kind.name}: 8 MMVQ and 22 MMQ kernels passed")


def upload(gpu, data):
    return gpu.memory(data.nbytes, data.tobytes())


def quantize_mmq(gpu, kernel, x):
    columns, width = x.shape
    nbytes = width // 128 * columns * 144
    # Detect skipped stores even in all-zero blocks. Only MMQ padding is zero.
    buf = b"\xa5" * nbytes + bytes(128 * 144)
    active = gpu.memory(len(buf), buf)
    kernel(upload(gpu, x), 0, active, width, width, x.size, x.size, width,
           U32(columns), U32(1), block=128, grid=columns, grid_y=width // 512)

    # D4 stores four FP32 scales before 128 signed values, interleaved by token.
    packed = np.frombuffer(gpu.read(active, nbytes), "u1").reshape(-1, columns, 144)
    scales = packed[:, :, :16].view("<f4").transpose(1, 0, 2).reshape(columns, -1)
    levels = packed[:, :, 16:].view("i1").transpose(1, 0, 2).reshape(columns, -1, 32)
    q, d = prefill.q8_blocks(x.reshape(-1, 32), cuda=True, tiled=True)
    prefill.identical("Q8_1 scale vs CPU (token, block)", scales, d.reshape(columns, -1))
    prefill.identical("Q8_1 level vs CPU (token, block, index)", levels,
                      q.astype("i1").reshape(columns, -1, 32))
    return active, scales, levels, (q * d).reshape(x.shape)


def quantizer_edges(gpu, lookup):
    # Vary the peak lane and exponent across blocks. Exercise both signs of
    # exact half-integers and the FP32 value immediately below one half.
    blocks = np.zeros((32, 32), "f4")
    near = np.nextafter(np.float32(0.5), np.float32(0))
    blocks[:, :6] = (-1.5, -0.5, -near, near, 0.5, 1.5)
    np.fill_diagonal(blocks, -127)
    blocks[0] = 0
    x = np.ldexp(blocks, np.arange(-16, 16)[:, None]).reshape(2, 512)
    quantize_mmq(gpu, lookup(Q8_MMQ), x)
    print("Q8_1 MMQ scales and signed levels passed")


def verify(gpu, dst, expected):
    data = gpu.read(dst, expected.size * 4)
    np.testing.assert_array_equal(np.frombuffer(data, "<f4").reshape(expected.shape), expected)


def image_ops(gpu, lookup):
    # Non-square WHCN, two images, odd row strides and a partial final CTA.
    x = (np.arange(2 * 2 * 5 * 7) % 13 - 6).astype("f4").reshape(2, 2, 5, 7)
    src = upload(gpu, x)
    w = (np.arange(3 * 2 * 3 * 3) % 7 - 3).astype("f4").reshape(3, 2, 3, 3)
    patches = np.lib.stride_tricks.sliding_window_view(
        np.pad(x, ((0, 0), (0, 0), (1, 1), (1, 1))), (3, 3), axis=(2, 3))
    conv = np.einsum("bihwxy,oixy->bohw", patches, w)
    params = (ct.c_int64 * 16)(7, 5, 7, 5, 3, 3, 1, 1, 1, 1, 1, 1, 2, 3, 2, conv.size)
    for elem, dtype in (("f", "f4"), ("6__half", "f2")):
        fn = lookup(f"conv2d_kernelI{elem}11whcn_layoutE")
        dst = gpu.memory(conv.nbytes)
        fn(src, upload(gpu, w.astype(dtype)), dst, params, block=256)
        verify(gpu, dst, conv)

    # Half-pixel 2x interpolation clamps at all four edges.
    y = x
    for axis in (-1, -2):
        indices = (np.arange(2 * x.shape[axis]) + 0.5) * 0.5 - 0.5
        lo = np.floor(indices).astype(int)
        delta = indices - lo
        if axis == -2:
            delta = delta[:, None]
        y = (np.take(y, lo, axis, mode="clip") * (1 - delta) +
             np.take(y, lo + 1, axis, mode="clip") * delta)
    fn = lookup("upscale_f32_bilinear")
    dst = gpu.memory(y.size * 4)
    fn(src, dst, *map(U32, (*x.strides[::-1], 7, 5, *y.shape[::-1])),
       *map(ct.c_float, (2, 2, 1, 1, 0.5)), grid=(y.size + 255) // 256, block=256)
    verify(gpu, dst, y)
    print("FP16/FP32 convolution and bilinear upscaling passed")


def ssm(gpu, lookup):
    steps = 17
    x = (np.arange(2 * 128 * (steps + 2)) % 17 - 8).astype("f4").reshape(2, 128, -1)
    w = (np.arange(128 * 3) % 5 - 2).astype("f4").reshape(128, 3)
    windows = np.lib.stride_tricks.sliding_window_view(x, 3, axis=-1)
    y = np.einsum("bctk,ck->btc", windows, w).copy(order="C")
    fn = lookup("ssm_conv_f32ILm128ELm3EE")
    dst = gpu.memory(y.nbytes)
    fn(upload(gpu, x), upload(gpu, w), *map(U32, (*x.strides[::-1], w.strides[0])),
       dst, *map(U32, y.strides[::-1]), steps, grid=2, block=128)
    verify(gpu, dst, y)
    print("Three-tap SSM convolution passed")


def query_inputs(model, trace, start):
    """Take one complete MMQ tile from the first prefill microbatch."""
    with trace.open("rb") as f:
        prefill.prompt(f)
        name, row = next(prefill.records(f))
    if name != "blk.0.attn_q.weight":
        raise ValueError(f"expected the first query projection, got {name}")
    weight = next(t for t in gguf.GGUFReader(model).tensors if t.name == name)
    if (row["input"].shape[1], row["output"].shape[1]) != tuple(weight.shape):
        raise ValueError("query dimensions differ from GGUF")
    if start < 0 or start + 128 > len(weight.data):
        raise ValueError("query row outside the GGUF projection")
    rows = slice(start, start + 128)
    return weight.tensor_type, weight.data[rows], row["input"], row["output"][:, rows]


def query_tile(gpu, resolve, args):
    capture = {}
    if args.replay:
        with np.load(args.replay, allow_pickle=False) as file:
            capture = dict(file)
        kind, start = Type(int(capture["kind"])), int(capture["start"])
        matrix, x = capture["weights"], capture["input"]
    else:
        start = (args.row or 0) // 128 * 128
        kind, matrix, x, traced = query_inputs(args.model, args.trace, start)
    if kind not in (Type.IQ4_NL, Type.IQ4_XS, Type.MXFP4, Type.Q6_K):
        raise ValueError(f"unsupported query type {kind.name}")
    columns, width = x.shape
    block, size = gguf.GGML_QUANT_SIZES[kind]
    if (columns != 128 or width not in (512, 1024) or x.dtype != "<f4"
            or matrix.shape != (128, width // block * size) or matrix.dtype != "u1"):
        raise ValueError("expected a complete 128-token Stories42M or Qwen3 query tile")

    product = matrix_symbol(kind, columns, tiled=True)
    digest = sha256(f"{kind.name} row={start}".encode())
    for symbol in (Q8_MMQ, product):
        digest.update(resolve(symbol).read_bytes())
    digest.update(matrix.tobytes())
    digest.update(x.tobytes())
    if args.replay and digest.hexdigest() != capture["digest"]:
        raise ValueError("CUBINs or projection inputs differ from this record")

    quantize = gpu.module(resolve(Q8_MMQ))(Q8_MMQ)
    active, scales, q, ref_x = quantize_mmq(gpu, quantize, x)
    if args.replay:
        prefill.identical("Q8_1 scale (token, block)", scales, capture["scales"])
        prefill.identical("Q8_1 level (token, block, index)", q, capture["levels"])

    mmq = gpu.module(resolve(product))(product)
    rows = len(matrix)
    dst = gpu.memory(rows * columns * 4, bytes(rows * columns * 4))
    run = mmq_runner(mmq, upload(gpu, matrix), active, dst, width, rows, columns, width // block)
    run()
    output = np.frombuffer(gpu.read(dst, rows * columns * 4), "<f4").reshape(columns, rows)
    if args.replay:
        prefill.identical("MMQ output (token, row)", output, capture["output"], start)
    else:
        prefill.validate("traced query projection", output, traced, 1.e-5)

    reference = ref_x @ gguf.dequantize(matrix, kind).T
    error = prefill.validate("query projection", output, reference, 1.e-5)
    if args.record:
        with args.record.open("xb") as file:
            np.savez(file, device=gpu.name, kind=int(kind), start=start, digest=digest.hexdigest(),
                     weights=matrix, input=x, scales=scales, levels=q, output=output)
    else:
        print(f"Bitwise match with {capture['device']}")
    print(f"{kind.name} blk.0.attn_q rows {start}..{start+rows-1} passed, relative L2={error:.6g}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernels", type=Path, help="CUBINs extracted from b6500 inference")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--driver", help="CUDA driver library, e.g. libcuda.so.1 on SM100")
    parser.add_argument("--trace", type=Path, help="b6500 CUDA prefill trace")
    parser.add_argument("--model", type=Path, help="GGUF used by the CUDA prefill")
    parser.add_argument("--row", type=int, help="record the tile containing this output row")
    files = parser.add_mutually_exclusive_group()
    files.add_argument("--record", type=Path, help="save one query tile from --model and --trace")
    files.add_argument("--replay", type=Path, help="check the same tile on this device")
    args = parser.parse_args()
    inputs = (args.model, args.trace, args.record)
    if any(inputs) and not all(inputs):
        parser.error("supply --record, --model and --trace together")
    if args.row is not None and not args.record:
        parser.error("--row requires --record")
    resolve = kernel_index(args.kernels)
    with Device(args.driver or args.build_dir / "libaemu-cuda.so") as gpu:
        print(f"CUDA device {gpu.name}")
        if args.record or args.replay:
            return query_tile(gpu, resolve, args)

        # Share each module between column counts and boundary cases.
        modules = {}

        def lookup(name):
            path = resolve(name)
            if path not in modules:
                modules[path] = gpu.module(path)
            return modules[path](name)

        quantizer_edges(gpu, lookup)
        matrices(gpu, lookup)
        image_ops(gpu, lookup)
        ssm(gpu, lookup)


if __name__ == "__main__":
    main()
