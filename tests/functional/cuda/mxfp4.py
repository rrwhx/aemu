#!/usr/bin/env python3
"""Check SM100 MXFP4 × MXFP4 inference against CPU arithmetic on the same GGUF blocks."""
import argparse
import ctypes as ct
import os
from pathlib import Path
import subprocess
import sys

import gguf
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from b200.nvidia import prefill

MX = gguf.GGMLQuantizationType.MXFP4
HEADS, WIDTH = 8, 64
DIM = HEADS * WIDTH
LAYERS, FFN, CONTEXT = 8, 1376, 128
EPS = np.float32(1.e-5)


class Kernels:
    """Host-array entry points from mxfp4.cu and mxfp4_ops.cu."""

    def __init__(self, library):
        self.lib = ct.CDLL(str(library.resolve()))
        f = np.ctypeslib.ndpointer(dtype="f4", flags="C_CONTIGUOUS")
        b = np.ctypeslib.ndpointer(dtype="u1", flags="C_CONTIGUOUS")
        i = ct.c_int
        self.lib.mxfp4_gemm.argtypes = [i, i, i, b, b, f]
        self.lib.mxfp4_quantize.argtypes = [i, f, b]
        self.lib.mxfp4_dequantize.argtypes = [i, b, f]
        self.lib.mxfp4_rmsnorm.argtypes = [i, i, ct.c_float, f, f, f]
        self.lib.mxfp4_attention.argtypes = [i, i, f, f, f, f, f, f]
        self.lib.mxfp4_swiglu.argtypes = [i, f, f, f]
        self.lib.mxfp4_add.argtypes = [i, f, f, f]
        self.projections = 0
        self.error = 0.

    def verify(self, name, out, ref):
        self.error = max(self.error, prefill.validate(name, out, ref, 1.e-5))

    def run(self, name, ref, *args):
        out = np.full(ref.shape, np.nan if ref.dtype == "f4" else 0xa5, dtype=ref.dtype)
        status = getattr(self.lib, "mxfp4_" + name)(*args, out)
        if status:
            raise RuntimeError(f"mxfp4_{name} returned {status}")
        if name in ("quantize", "dequantize"):
            prefill.identical(name, out, ref)
        else:
            self.verify(name, out, ref)
        self.projections += int(name == "gemm")
        return out


def apply(gpu, name, ref, *args):
    # A CPU-only pass reconstructs each full prefix without the GPU cache.
    return ref if gpu is None else gpu.run(name, ref, *args)


def quantize(gpu, x):
    return apply(gpu, "quantize", gguf.quantize(x, MX), x.size, x)


def embed(gpu, table):
    ref = gguf.dequantize(table, MX)
    return apply(gpu, "dequantize", ref, ref.size, table)


def project(gpu, a, b):
    x = gguf.dequantize(a, MX)
    ref = x @ gguf.dequantize(b, MX).T
    return apply(gpu, "gemm", ref, len(a), len(b), x.shape[1], a, b)


def normalize(gpu, x, weight):
    inv = np.reciprocal(np.sqrt(np.mean(x * x, axis=1, keepdims=True) + EPS))
    return apply(gpu, "rmsnorm", x * inv * weight, *x.shape, EPS, x, weight)


def add(gpu, x, y):
    return apply(gpu, "add", x + y, x.size, x, y)


def swiglu(gpu, gate, up):
    return apply(gpu, "swiglu", gate / (1 + np.exp(-gate)) * up, gate.size, gate, up)


def attention(gpu, q, k, v, cache, pos):
    """Check one causal prefix or append, including the previous cache contents."""
    end = pos + len(q)
    positions = np.arange(pos, end)[:, None]
    theta = positions * 10000. ** (-np.arange(0, WIDTH, 2) / WIDTH)
    query, key = [prefill.rotate(x.reshape(-1, HEADS, WIDTH), theta, adjacent=True)
                  for x in (q, k)]
    all_k, all_v = key, v.reshape(-1, HEADS, WIDTH)
    if pos:
        all_k = np.concatenate((cache[0, :pos], all_k))
        all_v = np.concatenate((cache[1, :pos], all_v))
    scores = np.einsum("thd,shd->hts", query, all_k) / np.float32(np.sqrt(WIDTH))
    scores[:, np.arange(end) > positions] = -np.inf
    probs = np.exp(scores - scores.max(axis=-1, keepdims=True))
    probs /= probs.sum(axis=-1, keepdims=True)
    ref = np.einsum("hts,shd->thd", probs, all_v).reshape(-1, DIM)
    if gpu is None:
        return ref
    keys, values = cache[:, :end]
    out = gpu.run("attention", ref, len(q), pos, q, k, v, keys, values)
    prefill.identical("old K", keys[:pos], all_k[:pos])
    prefill.identical("V", values, all_v)
    gpu.verify("rotated K", keys[pos:], key)
    return out


def forward(gpu, weights, tokens, cache=None, pos=0):
    x = embed(gpu, weights["token_embd"][tokens])
    for layer in range(LAYERS):
        prefix = f"blk.{layer}."
        state = cache[layer] if cache is not None else None

        def linear(name, a):
            return project(gpu, a, weights[prefix + name])

        a = quantize(gpu, normalize(gpu, x, weights[prefix + "attn_norm"]))
        q, k, v = [linear("attn_" + kind, a) for kind in "qkv"]
        heads = attention(gpu, q, k, v, state, pos)
        x = add(gpu, x, linear("attn_output", quantize(gpu, heads)))
        a = quantize(gpu, normalize(gpu, x, weights[prefix + "ffn_norm"]))
        gate, up = linear("ffn_gate", a), linear("ffn_up", a)
        hidden = swiglu(gpu, gate, up)
        x = add(gpu, x, linear("ffn_down", quantize(gpu, hidden)))
    last = normalize(gpu, x[-1:], weights["output_norm"])
    return project(gpu, quantize(gpu, last), weights["output"])


def load_model(path):
    reader = gguf.GGUFReader(path)
    fields = reader.fields
    expected = {
        "general.architecture": "llama", "llama.block_count": LAYERS,
        "llama.embedding_length": DIM, "llama.feed_forward_length": FFN,
        "llama.context_length": CONTEXT,
        "llama.attention.head_count": HEADS, "llama.attention.head_count_kv": HEADS,
        "llama.rope.dimension_count": WIDTH, "llama.attention.layer_norm_rms_epsilon": EPS,
    }
    for key, value in expected.items():
        prefill.check(fields[key].contents() == value, f"expected Stories42M {key}={value}")
    vocab = fields["tokenizer.ggml.tokens"].contents()
    weights = {}
    for t in reader.tensors:
        name = t.name.removesuffix(".weight")
        if name.endswith("_norm"):
            kind, shape = gguf.GGMLQuantizationType.F32, (DIM,)
        else:
            rows, width = DIM, DIM
            if name in ("token_embd", "output"):
                rows = len(vocab)
            elif name.endswith(("ffn_gate", "ffn_up")):
                rows = FFN
            elif name.endswith("ffn_down"):
                width = FFN
            kind, shape = MX, (rows, width // 32 * 17)
        prefill.check(t.tensor_type == kind and t.data.shape == shape, f"unexpected {t.name}")
        weights[name] = t.data
    prompt = [fields["tokenizer.ggml.bos_token_id"].contents(), vocab.index("▁Once")]
    return weights, vocab, prompt


def generate(gpu, model, count):
    weights, vocab, tokens = load_model(model)
    cache = np.empty((LAYERS, 2, len(tokens) + count - 1, HEADS, WIDTH), "f4")
    pos = 0
    for step in range(count):
        logits = forward(gpu, weights, tokens[pos:], cache, pos)
        ref = forward(None, weights, tokens)
        gpu.verify(f"step={step} full-prefix logits", logits, ref)
        token = prefill.winner(f"step={step} KV={pos}->{len(tokens)}", logits, ref)
        pos = len(tokens)
        tokens.append(token)
    print(f"Tokens {tokens}", "".join(vocab[i] for i in tokens).replace("▁", " "))


def smoke(gpu):
    # A zero block followed by the E2M1 midpoints, in both nibble positions.
    x = np.zeros((2, 32), "f4")
    x[1, :8] = (0.25, 0.75, 1.25, 1.75, 2.5, 3.5, 5, 6)
    x[1, 16:] = -x[1, :16]
    embed(gpu, quantize(gpu, x))

    rng = np.random.default_rng(42)
    q, k, v = rng.standard_normal((3, 3, DIM), dtype="f4")
    q = normalize(gpu, q, rng.standard_normal(DIM, dtype="f4"))
    v = add(gpu, v, swiglu(gpu, q, k))
    cache = np.empty((2, 3, HEADS, WIDTH), "f4")
    attention(gpu, q[:2], k[:2], v[:2], cache, 0)
    x = attention(gpu, q[2:], k[2:], v[2:], cache, 2)
    # Exercise a single-token projection with an incomplete K tile.
    a = quantize(gpu, x[:, :160].copy())
    b = gguf.quantize(rng.standard_normal((33, 160), dtype="f4"), MX)
    project(gpu, a, b)


def check_profile(expected):
    """Capture the C runtime's stderr without keeping a second copy of the model."""
    cmd = [sys.executable, *(arg for arg in sys.argv if arg != "--check-profile")]
    result = subprocess.run(cmd, env=dict(os.environ, AEMU_CUDA_PROFILE="1"),
                            stderr=subprocess.PIPE, text=True)
    if result.returncode:
        sys.stderr.write(result.stderr)
        raise SystemExit(result.returncode)
    grids = projections = instructions = macs = 0
    for line in result.stderr.splitlines():
        if not line.startswith("aemu-cuda profile "):
            print(line, file=sys.stderr)
            continue
        grids += 1
        stats = dict(field.split("=", 1) for field in line.split()[2:])
        work = int(stats["tensor_macs"])
        if work:
            count = int(stats.get("TC_MXF4", 0))
            prefill.check(count > 0, f"tensor grid {grids} did not issue TC_MXF4")
            projections += 1
            instructions += count
            macs += work
    prefill.check(grids, "no CUDA profile, use an AEMU STAT=1 build")
    prefill.check(projections == expected, f"expected {expected} TC_MXF4 grids, got {projections}")
    print(f"CUDA grids={grids} TC_MXF4 grids={projections} instructions={instructions} "
          f"tensor_macs={macs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("library", type=Path, help="compiled mxfp4 shared library")
    parser.add_argument("--model", type=Path, help="Stories42M MXFP4 GGUF")
    parser.add_argument("--tokens", type=int, default=2, help="greedy tokens to generate")
    parser.add_argument("--check-profile", action="store_true",
                        help="require TC_MXF4 in every projection on an AEMU STAT=1 build")
    args = parser.parse_args()
    if not 1 <= args.tokens < CONTEXT:
        parser.error(f"choose 1 to {CONTEXT - 1} tokens for the {CONTEXT}-position context")
    if args.check_profile:
        # Q, K, V, attention output and three FFN projections per layer, plus logits.
        return check_profile((7 * LAYERS + 1) * args.tokens if args.model else 1)
    gpu = Kernels(args.library)
    if args.model:
        generate(gpu, args.model, args.tokens)
    else:
        smoke(gpu)
    print(f"MXFP4 checks passed, CUDA projections={gpu.projections} max_relative_l2={gpu.error:.6g}")


if __name__ == "__main__":
    main()
