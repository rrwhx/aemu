"""Build deterministic two-head attention with explicit ONNX Q/DQ projections."""
from pathlib import Path
import sys

import ml_dtypes
import numpy as np
from onnx import TensorProto

from export_vision import Graph
from vision_data import half, reference_attention


def generate(path):
    g = Graph()
    rng = np.random.default_rng(42)
    fp8 = path.name == "trtFp8"
    dtype = ml_dtypes.float8_e4m3fn if fp8 else np.int8
    tokens, heads, width = 64, 2, 128
    x = rng.uniform(-1, 1, (tokens, width)).astype(np.float16)
    w = rng.uniform(-0.125, 0.125, (3 * width, width)).astype(np.float16)

    def qdq(name, scale):
        step = g.constant(scale)
        zero = g.constant(0, dtype)
        q = g.node("QuantizeLinear", name, step, zero)
        return g.node("DequantizeLinear", q, step, zero)

    def reference(data, scale):
        values = data.astype(np.float32) / scale
        if not fp8:
            values = np.rint(values).clip(-128, 127)
        return values.astype(dtype).astype(np.float32) * scale

    xs, ws = 1/64, 1/512
    activation = qdq(g.node("Cast", "image", to=TensorProto.FLOAT16), xs)
    weight = qdq(g.constant(w), ws)
    projected = g.node("MatMul", activation, g.node("Transpose", weight, perm=[1, 0]))
    result = g.attention(projected, tokens, heads)

    # Round at the same FP16 tensor boundaries as the ONNX graph.
    qkv = reference(x, xs) @ reference(w, ws).T
    y = half(reference_attention(qkv, heads, half_scores=True))
    g.save(path, result, x, y, opset=19)


if __name__ == "__main__":
    generate(Path(sys.argv[1]))
