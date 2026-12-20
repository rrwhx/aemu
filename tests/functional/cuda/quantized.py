#!/usr/bin/env python3
"""Decode Stories260K with native llama.cpp Q4_0 or Q8_0 matrix-vector kernels."""
import argparse
import ctypes as ct
import math
from pathlib import Path
import struct

from probe_driver import Device, U32, U64


def encode(values, bits):
    """Quantize each block of 32 and retain the stored scales for the CPU check."""
    blob, blocks = bytearray(), []
    for start in range(0, len(values), 32):
        block = values[start:start+32]
        peak = max(block, key=abs)
        scale = peak / -8 if bits == 4 else abs(peak) / 127
        q = [round(x / scale) if scale else 0 for x in block]
        if bits == 4:
            q = [min(7, max(-8, x)) + 8 for x in q]
            packed = bytes(a | b << 4 for a, b in zip(q[:16], q[16:]))
        else:
            packed = struct.pack("<32b", *q)
        half = struct.pack("<e", scale)
        blob.extend(half + packed)
        blocks.append((struct.unpack("<e", half)[0], q))
    return bytes(blob), blocks


def check_product(gpu, active, dst, blocks, width, rows, bits):
    # Verify every quantized dot product from the actual Q8_1 inputs.
    vector = list(struct.iter_unpack("<ee32b", gpu.read(active, width // 32 * 36)))
    actual = struct.unpack(f"<{rows}f", gpu.read(dst, 4*rows))
    for row, result in enumerate(actual):
        ref = 0
        for j, (scale, total, *ys) in enumerate(vector):
            d, xs = blocks[len(vector)*row+j]
            dot = sum(a*b for a, b in zip(xs, ys))
            ref += d * (scale * dot - (8 * total if bits == 4 else 0))
        if not math.isclose(result, ref, abs_tol=2e-5, rel_tol=2e-5):
            raise AssertionError(f"row {row}: {result} != {ref}")


def decode(args, gpu):
    stories = gpu.module(args.stories)
    norm, rotate, attention, swiglu = [stories(k) for k in ("4normE", "6rotateE", "9attentionE", "6swigluE")]
    residual = stories("productILi64ELi64ELb1ELb1")
    down = stories("productILi64ELi172ELb1ELb1")
    quantize = gpu.module(args.kernels / "quantize.cu.1.sm_100.cubin")("_Z13quantize_q8_1")
    kind = 2 if args.bits == 4 else 8
    gemv = gpu.module(args.kernels / "mmvq.cu.1.sm_100.cubin")(f"ggml_type{kind}ELi1EE")

    data = (args.model / "stories260K.bin").read_bytes()
    if struct.unpack_from("<7i", data) != (64, 172, 5, 8, 4, 512, 512):
        raise ValueError("Expected the Stories260K version 0 checkpoint")
    cursor = 28

    def tensor(size, quant=False):
        nonlocal cursor
        raw = data[cursor:cursor+size*4]
        cursor += size*4
        if quant:
            blob, blocks = encode(struct.unpack(f"<{size}f", raw), args.bits)
            return gpu.memory(len(blob), blob), blocks, size // 64
        return gpu.memory(len(raw), raw)

    def layers(width, quant=False):
        return [tensor(width, quant) for _ in range(5)]

    embedding = tensor(512*64)
    att_norm = layers(64)
    q, k, v = [layers(width * 64, True) for width in (64, 32, 32)]
    out = layers(64*64)
    ffn_norm = layers(64)
    gate, proj, up = layers(172*64, True), layers(64*172), layers(172*64, True)
    final = tensor(64)
    cosine, sine = tensor(512*4), tensor(512*4)
    assert cursor == len(data)
    cursor = 28
    classifier = tensor(512*64, True)
    keys, values = [[gpu.memory(512*32*4) for _ in range(5)] for _ in range(2)]
    x, tmp, query, g, u, logits = [gpu.memory(n*4) for n in (64, 64, 64, 172, 172, 512)]
    active = gpu.memory(72)
    checked = 0

    def product(weights, dst):
        nonlocal checked
        addr, blocks, rows = weights
        gemv(addr, active, dst, U32(64), U32(rows), U32(64), U32(rows), grid=rows, warps=4)
        check_product(gpu, active, dst, blocks, 64, rows, args.bits)
        checked += rows

    with (args.model / "tok512.bin").open("rb") as f:
        f.read(4)
        pieces = []
        for _ in range(512):
            _, n = struct.unpack("<fi", f.read(8))
            pieces.append(f.read(n))
    prompt = [1] + [pieces.index(s) for s in (b" Once", b" upon", b" a", b" time")]
    token = prompt[0]
    for pos in range(len(prompt) - 1 + args.tokens):
        gpu.call("cuMemcpyDtoD_v2", U64(x), U64(embedding + token*256), ct.c_size_t(256))
        for layer in range(5):
            norm(x, att_norm[layer], tmp)
            quantize(tmp, active, 64, 64, block=64)
            key = keys[layer] + pos*128
            product(q[layer], query)
            product(k[layer], key)
            product(v[layer], values[layer] + pos*128)
            rotate(query, key, cosine + pos*16, sine + pos*16)
            attention(query, keys[layer], values[layer], U32(pos), tmp, grid=8)
            residual(tmp, out[layer], x, x, block=64)
            norm(x, ffn_norm[layer], tmp)
            quantize(tmp, active, 64, 64, block=64)
            product(gate[layer], g)
            product(up[layer], u)
            swiglu(g, u, block=172)
            down(g, proj[layer], x, x, block=64)
        norm(x, final, tmp)
        quantize(tmp, active, 64, 64, block=64)
        product(classifier, logits)
        scores = struct.unpack("<512f", gpu.read(logits, 2048))
        token = prompt[pos+1] if pos+1 < len(prompt) else max(range(512), key=scores.__getitem__)
        if token == 1:
            break
        print(pieces[token].decode(errors="replace"), end="", flush=True)
    gpu.lib.aemu_cuda_launches.restype = ct.c_uint64
    print(f"\nQ{args.bits}_0: {pos+1} steps, {checked} GEMV outputs checked, "
          f"{gpu.lib.aemu_cuda_launches()} launches")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("stories", type=Path)
    parser.add_argument("kernels", type=Path)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--bits", type=int, required=True, choices=[4, 8])
    parser.add_argument("--tokens", type=int, default=32)
    args = parser.parse_args()
    if not 1 <= args.tokens <= 508:
        parser.error("choose between 1 and 508 tokens")
    with Device(args.build_dir / "libaemu-cuda.so") as gpu:
        decode(args, gpu)


if __name__ == "__main__":
    main()
