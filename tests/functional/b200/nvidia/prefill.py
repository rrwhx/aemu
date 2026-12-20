#!/usr/bin/env python3
"""Check llama.cpp b6500 Qwen3 and Stories42M prefills against each backend's arithmetic.

Use gguf-py from the pinned llama.cpp checkout. A difference between two
greedy tokens is reported separately from an error on a recorded input.
"""
import argparse
from contextlib import ExitStack
from itertools import zip_longest
from math import prod
from pathlib import Path

import numpy as np


def check(condition, message):
    if not condition:
        raise ValueError(message)


def identical(stage, actual, expected, start=0):
    """Compare encoded blocks or a projection tile, including the sign of zero."""
    check(actual.shape == expected.shape and actual.dtype == expected.dtype,
          f"{stage} shape or format differs")
    words = np.dtype(f"V{actual.dtype.itemsize}")
    diff = actual.view(words) != expected.view(words)
    if diff.any():
        pos = tuple(map(int, np.unravel_index(diff.argmax(), diff.shape)))
        where = (pos[0], pos[1] + start, *pos[2:]) if start else pos
        raise ValueError(f"{stage} first mismatch at {where}, "
                         f"got {actual[pos]}, expected {expected[pos]}")


def tensor(file, label):
    fields = file.readline(256).decode().split()
    check(len(fields) == 11 and fields[0] == label, f"expected tensor {label}")
    kind = fields[1]
    types = {"f32": "<f4", "f16": "<f2", "i64": "<i8", "q4_0": "V18", "q8_0": "V34"}
    check(kind in types, f"unknown {label} type {kind}")
    dtype = types[kind]
    shape = list(map(int, fields[2:6]))
    strides = list(map(int, fields[6:10]))
    size = int(fields[10])
    if kind.startswith("q"):
        check(shape[0] % 32 == 0, f"unaligned {kind} row")
        shape[0] //= 32
    check(shape[3] == 1 and all(n >= 0 for n in shape + strides)
          and prod(shape) * np.dtype(dtype).itemsize <= size <= 64 << 20,
          f"invalid {label} dimensions")
    data = file.read(size)
    check(len(data) == size, f"truncated {label}")
    return np.ndarray(shape[::-1], dtype=dtype, buffer=data, strides=strides[::-1])[0]


def prompt(file, first=True):
    if first:
        check(file.readline(64) == b"AEMU prefill 3\n", "unexpected prefill version")
    fields = file.readline(64).split()
    if not first and fields == [b"end"]:
        check(not file.read(1), "data after end of trace")
        return None
    check(len(fields) == 2 and fields[0] == b"tokens" and 0 < int(fields[1]) <= 1024,
          "invalid prompt length")
    size = int(fields[1]) * 4
    data = file.read(size)
    check(len(data) == size, "truncated prompt")
    return np.frombuffer(data, "<i4")


def records(file):
    pending = []
    while True:
        pos = file.tell()
        header = file.readline(256).decode().split()
        if header and header[0] in ("tokens", "end"):
            check(not pending, "incomplete KV update")
            file.seek(pos)
            return
        check(header, "incomplete prefill")
        if header[0] == "projection":
            x, y = tensor(file, "input")[0], tensor(file, "output")[0]
            check(len(header) == 2 and not pending and x.shape[0] == y.shape[0],
                  "invalid projection or misplaced KV append")
            yield header[1], {"input": x, "output": y}
        elif header[0] == "rows":
            file.seek(pos)
            pending.append((tensor(file, "rows")[0], tensor(file, "indices").ravel()))
        else:
            check(len(header) == 4 and header[0] == "attention" and header[3] in ("cpu", "cuda")
                  and len(pending) == 2,
                  f"unexpected record {header}")
            data = {key: tensor(file, key) for key in ("query", "key", "value", "mask", "output")}
            yield header[1], dict(data, rows=pending, scale=np.float32(header[2]), backend=header[3])
            pending = []


def divide(x, y):
    return np.divide(x, y, out=np.zeros_like(y), where=y != 0)


def round_away(x):
    # Adding 0.5 in FP32 can turn a value just below a tie into a tie.
    return np.copysign(np.floor(abs(x).astype(np.float64) + 0.5).astype(np.float32), x)


def half(x):
    return x.astype(np.float16).astype(np.float32)


def q8_blocks(x, cuda, tiled=False):
    """Return each block's integer levels and unrounded scale."""
    peak = abs(x).max(axis=1, keepdims=True)
    if tiled:
        inv = divide(1, peak) * 127
        return round_away(x * inv), divide(1, inv)
    scale = peak * (np.float32(1) / 127) if cuda else peak / 127
    return round_away(x * divide(1, scale)), scale


def q8_values(rows, cuda, small=False):
    # CPU Q6_K and IQ4_XS use Q8_K. CPU Flash Attention, IQ4_NL
    # and MXFP4 use Q8_0. CUDA uses groups of 32 in both cases.
    if not cuda and not small:
        x = rows.reshape(-1, 256)
        inv = divide(127, abs(x).max(axis=1, keepdims=True))
        values = np.rint(x * inv) * divide(1, inv)
    else:
        # MMQ stores the reciprocal scale in FP32. MMVQ uses FP16.
        tiled = cuda and len(rows) > 8
        q, scale = q8_blocks(rows.reshape(-1, 32), cuda, tiled)
        values = q * (scale if tiled else half(scale))
    return values.reshape(rows.shape)


def encode_rows(rows, width, cuda):
    x = rows.reshape(-1, 32)
    if width == 18:
        signed = np.take_along_axis(x, np.argmax(abs(x), axis=1)[:, None], axis=1)
        scale = signed / -8
        inv = divide(1, scale)
        # CUDA contracts the multiply and offset. Reproduce one FP32
        # rounding instead of rounding twice near a nibble boundary.
        q = ((x.astype(np.float64) if cuda else x) * inv + 8.5).astype(np.float32)
        q = np.clip(q, 0, 15).astype(np.uint8)
        packed = q[:, :16] | (q[:, 16:] << 4)
    else:
        check(width == 34, "expected Q4_0 or Q8_0 cache")
        q, scale = q8_blocks(x, cuda)
        packed = q.astype(np.int8).view(np.uint8)
    return np.concatenate([scale.astype("<f2").view("u1"), packed], axis=1)


def kv(cache, key, rows, indices, cuda):
    # Index by token before head so each row has the original ggml order.
    blocks = key.transpose(1, 0, 2)
    start = len(cache) if cache is not None else 0
    stop = start + len(indices)
    check(0 < len(indices) == len(rows) and stop <= blocks.shape[0], "invalid KV append size")
    check(np.array_equal(indices, np.arange(start, stop)), "non-contiguous KV positions")
    if start:
        check(np.array_equal(blocks[:start], cache), "previous KV entries changed")
    raw = np.ascontiguousarray(blocks[:stop])
    width = key.dtype.itemsize
    actual = raw[start:].view("u1").reshape(-1, width)
    if width == 2:
        expected = rows.astype("<f2").reshape(-1, 1).view("u1")
    else:
        expected = encode_rows(rows, width, cuda)
    identical("KV encoding (block, byte)", actual, expected)
    if width == 2:
        return raw.transpose(1, 0, 2).astype("f4"), raw
    data = raw.view("u1").reshape(-1, width)
    scale = data[:, :2].view("<f2").astype(np.float32)
    q = data[:, 2:]
    if width == 18:
        q = np.concatenate([q & 15, q >> 4], axis=1).astype(np.float32) - 8
    else:
        q = q.view(np.int8)
    decoded = (q * scale).reshape(stop, key.shape[0], -1).transpose(1, 0, 2)
    return decoded, raw


def warp_sums(x, four_per_lane):
    # Quantizers either load one float per lane or reduce a float4
    # locally before the shuffle tree.
    if four_per_lane:
        x = np.cumsum(x.reshape(-1, 8, 4), axis=2)[:, :, -1]
    while x.shape[1] > 1:
        a, b = np.split(x, 2, axis=1)
        x = a + b
    return x


def vector_scores(query, keys, packed):
    # b6500's FP32 single-token kernel scales Q before packing it.
    # Q8_1 scales and sums in this kernel stay in FP32.
    width = packed.dtype.itemsize
    if width == 2:
        return query @ keys.transpose(0, 2, 1)
    x = query.reshape(-1, 32)
    levels, scale = q8_blocks(x, True)
    active = (levels * scale).reshape(query.shape)
    scores = active @ keys.transpose(0, 2, 1)
    if width == 18:
        # Q4_0 subtracts 8 times the original query sum, even though
        # the unsigned nibble dot product used the quantized query.
        diff = levels.sum(axis=1, keepdims=True) * scale - warp_sums(x, True)
        blocks = packed.view("u1").reshape(*packed.shape, width)
        d = blocks[..., :2].view("<f2")[..., 0].astype("f4")
        d = np.repeat(d.transpose(1, 2, 0), len(keys) // packed.shape[1], axis=0)
        scores += 8 * (diff.reshape(*query.shape[:2], -1) @ d)
    return scores


def half_attention(scores, values):
    # The b6500 CPU kernel keeps an FP16 numerator for FP16 values.
    # Round after rescaling to a new maximum and after adding each term.
    peak = np.maximum.accumulate(scores, axis=-1)
    weights = np.exp(scores - peak)
    rescale = np.exp(peak[..., :-1] - peak[..., 1:])
    total = np.ones_like(scores[..., :1])
    acc = np.broadcast_to(values[:, :1], (*total.shape[:2], values.shape[2]))
    for j in range(1, scores.shape[2]):
        scale = rescale[..., j-1:j]
        weight = weights[..., j:j+1]
        total = total * scale + weight
        acc = half(half(acc * scale) + weight * values[:, j:j+1])
    return acc / total


def attention(data, previous, cuda):
    q = data["query"]
    k, previous["key"] = kv(previous.get("key"), data["key"], *data["rows"][0], cuda)
    v, previous["value"] = kv(previous.get("value"), data["value"], *data["rows"][1], cuda)
    heads, n, _ = q.shape
    length = k.shape[1]
    check(k.shape == v.shape and k.shape[2] == q.shape[2] and not heads % k.shape[0],
          "incompatible attention heads")
    check(data["scale"] == np.float32(1 / np.sqrt(q.shape[2])), "attention scale differs")
    mask = data["mask"][0, :n]
    visible = np.arange(mask.shape[1]) < np.arange(length - n + 1, length + 1)[:, None]
    check(np.array_equal(mask, np.where(visible, 0, -np.inf)), "causal mask differs")
    # The cache writes and attention may run on different backends.
    # In particular b6500 schedules V=Q8_0, D=64 on the CPU.
    copies = heads // k.shape[0]
    keys = np.repeat(k, copies, axis=0)
    values = np.repeat(v, copies, axis=0)
    if data["backend"] == "cuda" and n == 1:
        scores = vector_scores(q * data["scale"], keys, previous["key"])
    else:
        if data["backend"] == "cuda" or data["key"].dtype.itemsize == 2:
            q, keys, values = half(q), half(keys), half(values)
        else:
            q = q8_values(q, False, small=True)
        scores = (q @ keys.transpose(0, 2, 1)) * data["scale"]
    scores += mask[:, :length]
    if data["backend"] == "cpu" and data["key"].dtype.itemsize == 2:
        return half_attention(scores, values).transpose(1, 0, 2)
    probs = np.exp(scores - scores.max(axis=-1, keepdims=True))
    probs /= probs.sum(axis=-1, keepdims=True)
    return (probs @ values).transpose(1, 0, 2)


def q5_activations(rows, cuda):
    # The first FFN down projection can fall back to Q5_1. Its offset
    # uses a separate FP16 sum. CUDA sums the original values, while
    # the CPU sums the quantized bytes and applies the unrounded scale.
    x = rows.reshape(-1, 32)
    q, scale = q8_blocks(x, cuda, cuda and len(rows) > 8)
    if cuda:
        sums = warp_sums(x, len(rows) > 8)
    else:
        sums = q.sum(axis=1, keepdims=True) * scale
    return (q.reshape(len(rows), -1, 32), half(scale).reshape(len(rows), -1),
            half(sums).reshape(len(rows), -1))


def q5_products(packed, pair):
    # Each Q5_1 block contains two half values, a high bit plane and
    # sixteen bytes holding the low nibbles of its 32 weights.
    blocks = packed.reshape(len(packed), -1, 24)
    scale, bias = blocks[..., :4].view("<f2").astype("f4").transpose(2, 0, 1)
    high = np.unpackbits(blocks[..., 4:8], axis=-1, bitorder="little")
    low = blocks[..., 8:]
    weights = ((high << 4) | np.concatenate((low & 15, low >> 4), axis=-1)).astype("f4")
    results = []
    for row, cuda in zip(pair, (False, True)):
        q, d, sums = q5_activations(row["input"], cuda)
        dots = np.einsum("rbi,cbi->rcb", q, weights)
        factors = scale * d[:, None]
        offsets = bias * sums[:, None]
        if cuda and len(q) <= 8:
            # The CUDA MMVQ kernel multiplies (d, m) by (d, sum) in half2.
            factors, offsets = half(factors), half(offsets)
        results.append((dots * factors + offsets).sum(axis=-1))
    return results


def projections(gguf, weight, pair, compare):
    types = gguf.GGMLQuantizationType
    kind = weight.tensor_type
    check(all((row["input"].shape[1], row["output"].shape[1]) == tuple(weight.shape)
              for row in pair), "unexpected projection dimensions")
    if kind == types.Q5_1:
        return q5_products(weight.data, pair)
    check(kind in (types.Q6_K, types.IQ4_NL, types.IQ4_XS, types.MXFP4),
          f"unsupported projection format {kind.name}")
    small = kind in (types.IQ4_NL, types.MXFP4)
    inputs = [q8_values(row["input"], cuda, small) for row, cuda in zip(pair, (False, True))]
    if compare:
        # Recompute the first Q, K and V with only the activation
        # quantizer changed. Hold the CPU input and weights fixed.
        inputs.append(q8_values(pair[0]["input"], True))
    results = [np.empty_like(pair[0]["output"]) for _ in inputs]
    # Bound temporary storage for large vocabulary projections.
    for first in range(0, len(weight.data), 4096):
        rows = slice(first, first + 4096)
        weights = gguf.dequantize(weight.data[rows], weight.tensor_type)
        for result, x in zip(results, inputs):
            result[:, rows] = x @ weights.T
    if compare:
        cross = results.pop()
        print(f"{weight.name} same_input={relative(results[0], cross):.6g} "
              f"same_quantizer={relative(cross, results[1]):.6g}")
    return results


def relative(actual, reference):
    check(actual.shape == reference.shape, "tensor shape mismatch")
    return float(np.linalg.norm(actual - reference) / max(1.e-16, np.linalg.norm(reference)))


def compare(output, ref, limit):
    error = relative(output, ref)
    delta = abs(output - ref)
    peak = max(1.e-5, float(abs(ref).max()))
    if error <= limit and delta.max() <= max(1.e-5, peak * 4 * limit):
        return error, None
    pos = tuple(map(int, np.unravel_index(delta.argmax(), delta.shape)))
    return error, pos


def validate(name, output, ref, limit):
    error, pos = compare(output, ref, limit)
    if pos is not None:
        raise ValueError(f"{name} exceeds tolerance, relative L2={error:.8g}, "
                         f"largest error at {pos}, got {output[pos]}, expected {ref[pos]}")
    return error


def angles(positions, width, base, cuda):
    ratio = np.float32(base ** (-2.0 / width))
    if cuda:
        # b6500 uses fast math. The SM100 code expands powf into
        # LG2, multiply and EX2, then converts radians to turns with
        # FMUL.RZ before MUFU.SIN and MUFU.COS.
        log = np.float32(np.log2(np.float64(ratio)))
        exponents = log * np.arange(width // 2, dtype="f4")
        theta = positions[:, None] * np.exp2(exponents.astype("f8")).astype("f4")
        exact = theta.astype("f8") * np.float32(1 / (2 * np.pi))
        rounded = exact.astype("f4")
        turns = np.where(abs(rounded) > abs(exact), np.nextafter(rounded, np.float32(0)), rounded)
        return turns.astype("f8") * (2 * np.pi)
    # The CPU advances the frequency by one FP32 multiply at a time.
    theta = np.full((len(positions), width // 2), ratio, dtype="f4")
    theta[:, 0] = positions
    return np.cumprod(theta, axis=1)


def rotate(x, theta, adjacent=False):
    # Llama rotates adjacent pairs. Qwen3 pairs the two half-vectors.
    a, b = (x[..., ::2], x[..., 1::2]) if adjacent else np.split(x, 2, axis=2)
    c = np.cos(theta[:, None]).astype("f4")
    s = np.sin(theta[:, None]).astype("f4")
    pair = (a * c - b * s, a * s + b * c)
    return np.stack(pair, axis=-1).reshape(x.shape) if adjacent else np.concatenate(pair, axis=2)


def graph(file, weights, embeddings, config, cuda, errors, position):
    """Rebuild inputs between recorded operators, including the residual stream."""
    stream = records(file)
    layers, width, epsilon, base, llama = config

    def take(name, rows):
        entry = next(stream, None)
        check(entry and entry[0] == name, f"expected {name} in trace")
        row = entry[1]
        check(len(row["output"]) == rows, f"{name} microbatch size")
        return row

    def norm(x, key):
        scale = np.reciprocal(np.sqrt(np.mean(x * x, axis=-1, keepdims=True) + epsilon))
        return (x * scale) * weights[key + ".weight"].data

    def verify(key, actual, ref, rotary=False):
        limit = 2.e-5 if rotary else 1.e-6
        error = validate(key, actual, ref, limit)
        errors[int(rotary)] = max(errors[int(rotary)], error)

    for start in range(0, len(embeddings), 128):
        x = embeddings[start:start + 128]
        n = len(x)
        offset = position + start
        theta = angles(np.arange(offset, offset + n, dtype="f4"), width, base, cuda)
        last = start + n == len(embeddings)
        for layer in range(layers):
            prefix = f"blk.{layer}."
            qkv = {}
            for kind in ("q", "k", "v"):
                name = prefix + "attn_" + kind + ".weight"
                row = qkv[kind] = take(name, n)
                if kind == "q":
                    verify(name, row["input"], norm(x, prefix + "attn_norm"))
                else:
                    check(np.array_equal(qkv["q"]["input"], row["input"]), f"{name} input differs")
                yield name, row

            name = f"__fattn__-{layer}"
            attn = take(name, n)
            query = attn["query"].transpose(1, 0, 2)
            for kind, actual in (("q", query), ("k", attn["rows"][0][0])):
                heads = qkv[kind]["output"].reshape(n, -1, width)
                if not llama:
                    heads = norm(heads, prefix + "attn_" + kind + "_norm")
                verify(name + kind, actual, rotate(heads, theta, llama).reshape(actual.shape), True)
            check(np.array_equal(attn["rows"][1][0], qkv["v"]["output"]), "V rows differ")
            yield name, attn

            name = prefix + "attn_output.weight"
            out = take(name, n)
            check(np.array_equal(out["input"], attn["output"].reshape(n, -1)), "head order differs")
            yield name, out
            x = x + out["output"]
            # The final layer gathers only tokens that request logits.
            if layer == layers - 1:
                x = x[-1:] if last else x[:0]
            gate, up, down = (prefix + "ffn_" + k + ".weight" for k in ("gate", "up", "down"))
            g, u, d = (take(key, len(x)) for key in (gate, up, down))
            if len(x):
                verify(gate, g["input"], norm(x, prefix + "ffn_norm"))
                check(np.array_equal(g["input"], u["input"]), f"{up} input differs")
                # Evaluate SiLU in FP64 to avoid overflowing exp(-x) for
                # large negative FP32 gate inputs.
                v = g["output"].astype("f8")
                verify(down, d["input"], (v / (1 + np.exp(-v))) * u["output"])
                yield gate, g
                yield up, u
                yield down, d
                x = x + d["output"]
        logits = take("output.weight", int(last))
        if last:
            verify("output_norm", logits["input"], norm(x, "output_norm"))
            yield "output.weight", logits
    check(next(stream, None) is None, "unexpected trailing operation")


def trace_graphs(gguf, file, weights, config, cuda, errors):
    # A prefill may be followed by isolated single-token decoding. Read
    # each backend's own tokens after the first differing decision.
    table = weights["token_embd.weight"]
    position = 0
    while True:
        ids = prompt(file, first=position == 0)
        if ids is None:
            return
        check(np.all((ids >= 0) & (ids < len(table.data))), "invalid input token ID")
        yield "tokens", ids
        embeddings = gguf.dequantize(table.data[ids], table.tensor_type)
        yield from graph(file, weights, embeddings, config, cuda, errors, position)
        position += len(ids)


def winner(name, output, ref):
    check(output.shape[0] == 1 and output.shape[1] > 1, "expected final logits")
    logits = output[0]
    best, other = np.argsort(-logits, kind="stable")[:2]
    check(best == np.argmax(ref), f"{name} greedy token differs from reference")
    print(f"{name} first={best} second={other} gap={logits[best] - logits[other]:.6g}")
    return int(best)


def audit(model, paths, verbose, generated, mode):
    import gguf
    reader = gguf.GGUFReader(model)
    weights = {t.name: t for t in reader.tensors}
    arch = reader.fields["general.architecture"].contents()
    check(arch in ("llama", "qwen3"), f"unsupported model {arch}")

    def field(key):
        return reader.fields[f"{arch}.{key}"].contents()

    layers = field("block_count")
    width = int(weights["blk.0.attn_q.weight"].shape[1]) // field("attention.head_count")
    epsilon = np.float32(field("attention.layer_norm_rms_epsilon"))
    base = field("rope.freq_base") if f"{arch}.rope.freq_base" in reader.fields else 10000
    config = layers, width, epsilon, base, arch == "llama"
    caches = [{}, {}]
    counts = [0, 0]
    errors = np.zeros((2, 2))
    decisions = []
    position = batches = steps = 0
    block_size = {"q4": 18, "q8": 34, "f16": 2}.get(mode)
    gpu_attention = 0
    output_diff = token_diff = False
    with ExitStack() as stack:
        files = [stack.enter_context(path.open("rb")) for path in paths]
        inputs = np.zeros((2, 2))
        traces = [trace_graphs(gguf, file, weights, config, i == 1, inputs[i])
                  for i, file in enumerate(files)]
        for items in zip_longest(*traces):
            index = sum(counts)
            check(all(items) and items[0][0] == items[1][0], f"graph order at {index}")
            name = items[0][0]
            pair = [item[1] for item in items]
            if name == "tokens":
                if not steps:
                    check(np.array_equal(*pair), "prompt token IDs differ")
                else:
                    check(len(decisions) == steps and all(len(ids) == 1 for ids in pair),
                          "missing or invalid incremental decode")
                    check([int(ids[0]) for ids in pair] == decisions[-1], "wrong input token")
                position += len(pair[0])
                batches += (len(pair[0]) + 127) // 128
                steps += 1
                continue
            attn = "query" in pair[0]
            if attn:
                check(pair[0]["backend"] == "cpu", "wrong CPU attention backend")
                gpu_attention += pair[1]["backend"] == "cuda"
                if block_size is None:
                    block_size = pair[0]["key"].dtype.itemsize
                check(all(row[k].dtype.itemsize == block_size for row in pair for k in ("key", "value")),
                      "KV cache format differs")
                refs = [attention(row, caches[i].setdefault(name, {}), i == 1)
                        for i, row in enumerate(pair)]
                limit = 0.002
            else:
                refs = projections(gguf, weights[name], pair, index < 3)
                limit = 1.e-5
            site = f"step={steps-1} op={index} {name}"
            row_errors = [validate(f"{backend} {site}", row["output"], ref, limit)
                          for backend, row, ref in zip(("CPU", "CUDA"), pair, refs)]
            # Different activation quantizers can legitimately diverge.
            # Keep the first cross-backend discrepancy separate from the
            # checks against each backend's own input and arithmetic.
            if not output_diff:
                cpu, cuda = (row["output"] for row in pair)
                error, pos = compare(cuda, cpu, limit)
                if pos is not None:
                    output_diff = True
                    print(f"First CPU/CUDA output beyond tolerance {site} relative L2={error:.6g}, "
                          f"largest error at {pos} CPU={cpu[pos]} CUDA={cuda[pos]}")
            errors[int(attn)] = np.maximum(errors[int(attn)], row_errors)
            counts[int(attn)] += 1
            if not index or verbose:
                field = "query" if attn else "input"
                x = relative(pair[0][field], pair[1][field])
                y = relative(pair[0]["output"], pair[1]["output"])
                print(f"{index:4d} {name} input={x:.6g} output={y:.6g} "
                      f"cpu_ref={row_errors[0]:.6g} cuda_ref={row_errors[1]:.6g}", flush=True)
            if name == "output.weight":
                tokens = [winner(backend, row["output"], ref)
                          for backend, row, ref in zip(("CPU", "CUDA"), pair, refs)]
                decisions.append(tokens)
                if tokens[0] != tokens[1] and not token_diff:
                    token_diff = True
                    print(f"First greedy difference {site} CPU={tokens[0]} CUDA={tokens[1]}")
    # Each layer computes seven projections and one attention operation.
    # Only the final microbatch needs the last FFN and output projection.
    expected = [(7 * layers - 3) * batches + 4 * steps, layers * batches]
    check(counts == expected and steps == len(decisions) > 0, f"incomplete trace {counts}")
    if generated:
        for path, tokens in zip(generated, zip(*decisions)):
            lines = [f"Greedy step={i} token={token}" for i, token in enumerate(tokens)]
            check(path.read_text().splitlines() == lines, "output token mismatch")
    for cache in caches:
        check(len(cache) == layers, "missing KV layer")
        for layer in cache.values():
            check(len(layer["key"]) == len(layer["value"]) == position,
                  "incomplete KV cache")
    print(f"Attention in CUDA run GPU={gpu_attention} CPU={counts[1] - gpu_attention}")
    for kind, (cpu, gpu) in zip(("normalization and SiLU", "RoPE"), inputs.T):
        print(f"{kind} max_relative_l2 CPU={cpu:.6g} CUDA={gpu:.6g}")
    for count, kind, (cpu, gpu) in zip(counts, ("projections", "attention"), errors):
        print(f"{kind}={count} max_relative_l2 CPU={cpu:.6g} CUDA={gpu:.6g}")
    if steps > 1:
        print(f"Verified {steps} greedy decisions across {position} input tokens")
    print(f"Prefill references passed. First token CPU={decisions[0][0]} CUDA={decisions[0][1]}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("cpu", type=Path)
    parser.add_argument("cuda", type=Path)
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--kv", choices=["q4", "q8", "f16"], help="require the selected KV format")
    parser.add_argument("--tokens", nargs=2, type=Path, metavar=("CPU", "CUDA"))
    opts = parser.parse_args()
    audit(opts.model, [opts.cpu, opts.cuda], opts.verbose, opts.tokens, opts.kv)
