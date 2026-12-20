"""Optional ONNX exports for TensorRT. Import only when --onnx is selected."""
import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

from vision_data import write_tensor


class Graph:
    def __init__(self):
        self.nodes = []
        self.constants = []

    def constant(self, array, dtype=np.float16):
        name = f"c{len(self.constants)}"
        self.constants.append(numpy_helper.from_array(np.asarray(array, dtype=dtype), name))
        return name

    def node(self, op, *inputs, **attrs):
        name = f"v{len(self.nodes)}"
        self.nodes.append(helper.make_node(op, inputs, [name], **attrs))
        return name

    def reshape(self, x, *dims):
        return self.node("Reshape", x, self.constant(dims, np.int64))

    def attention(self, qkv, tokens, heads):
        # All attention fixtures use 64-wide heads.
        qkv = self.reshape(qkv, tokens, 3, heads, 64)
        q, k, v = [self.node("Gather", qkv, self.constant(i, np.int64), axis=1) for i in range(3)]
        scores = self.node("MatMul", self.node("Transpose", q, perm=[1, 0, 2]),
                           self.node("Transpose", k, perm=[1, 2, 0]))
        prob = self.node("Softmax", self.node("Mul", scores, self.constant(0.125)), axis=-1)
        y = self.node("MatMul", prob, self.node("Transpose", v, perm=[1, 0, 2]))
        return self.reshape(self.node("Transpose", y, perm=[1, 0, 2]), tokens, heads * 64)

    def save(self, path, x, pixels, logits, *, opset=17):
        if pixels.ndim == 3:
            pixels = pixels.transpose(2, 0, 1)[None]
            logits = logits.reshape(1, -1)
        y = self.node("Cast", x, to=TensorProto.FLOAT)
        graph = helper.make_graph(self.nodes, path.stem,
            [helper.make_tensor_value_info("image", TensorProto.FLOAT, list(pixels.shape))],
            [helper.make_tensor_value_info(y, TensorProto.FLOAT, list(logits.shape))], self.constants)
        model = helper.make_model(graph, opset_imports=[helper.make_opsetid("", opset)], ir_version=9)
        onnx.checker.check_model(model)
        onnx.save(model, path.with_suffix(".onnx"))
        with path.with_suffix(".bin").open("wb") as out:
            write_tensor(out, pixels, "<f4")
            write_tensor(out, logits, "<f4")


def resnet18(path, weights, image, logits):
    g = Graph()

    def conv(x, name, bn, stride):
        w = weights[name + ".weight"]
        k = w.shape[2]
        # Fold inference batch normalization into the convolution.
        scale = weights[bn + ".weight"] / np.sqrt(weights[bn + ".running_var"] + 1e-5)
        bias = weights[bn + ".bias"] - weights[bn + ".running_mean"] * scale
        return g.node("Conv", x, g.constant(w * scale[:, None, None, None]), g.constant(bias),
                      kernel_shape=[k, k], pads=[k // 2] * 4, strides=[stride] * 2)

    x = g.node("Cast", "image", to=TensorProto.FLOAT16)
    x = g.node("Relu", conv(x, "conv1", "bn1", 2))
    x = g.node("MaxPool", x, kernel_shape=[3, 3], pads=[1]*4, strides=[2, 2])
    for stage in range(1, 5):
        for block in range(2):
            base = f"layer{stage}.{block}."
            stride = 2 if stage > 1 and block == 0 else 1
            y = g.node("Relu", conv(x, base + "conv1", base + "bn1", stride))
            y = conv(y, base + "conv2", base + "bn2", 1)
            if stride > 1:
                x = conv(x, base + "downsample.0", base + "downsample.1", stride)
            x = g.node("Relu", g.node("Add", x, y))
    x = g.node("Flatten", g.node("GlobalAveragePool", x))
    x = g.node("Gemm", x, g.constant(weights["fc.weight"]), g.constant(weights["fc.bias"]), transB=1)
    g.save(path, x, image, logits)


def vit(path, weights, image, logits):
    g = Graph()

    def cast(x, dtype):
        return g.node("Cast", x, to=dtype)

    def linear(x, name):
        w = weights[name + "weight"]
        matrix = g.constant(w.reshape(w.shape[0], -1).T)
        prod = g.node("MatMul", cast(x, TensorProto.FLOAT16), matrix)
        return g.node("Add", cast(prod, TensorProto.FLOAT), g.constant(weights[name + "bias"], np.float32))

    def norm(x, name):
        return g.node("LayerNormalization", x, g.constant(weights[name + ".weight"], np.float32),
                      g.constant(weights[name + ".bias"], np.float32), axis=-1, epsilon=1e-6)

    # NCHW to 196 row-major 16x16 patches, with channels inside each patch.
    patches = g.reshape("image", 3, 14, 16, 14, 16)
    patches = g.node("Transpose", patches, perm=[1, 3, 0, 2, 4])
    x = linear(g.reshape(patches, 196, 768), "conv_proj.")
    cls = g.constant(weights["class_token"].reshape(1, 768), np.float32)
    pos = g.constant(weights["encoder.pos_embedding"].reshape(197, 768), np.float32)
    x = g.node("Add", g.node("Concat", cls, x, axis=0), pos)
    for layer in range(12):
        base = f"encoder.layers.encoder_layer_{layer}."
        qkv = linear(norm(x, base + "ln_1"), base + "self_attention.in_proj_")
        y = g.attention(cast(qkv, TensorProto.FLOAT16), 197, 12)
        x = g.node("Add", x, linear(y, base + "self_attention.out_proj."))
        y = linear(norm(x, base + "ln_2"), base + "mlp.linear_1.")
        erf = g.node("Erf", g.node("Mul", y, g.constant(0.5**0.5, np.float32)))
        y = g.node("Mul", g.node("Mul", y, g.constant(0.5, np.float32)),
                   g.node("Add", erf, g.constant(1, np.float32)))
        x = g.node("Add", x, linear(y, base + "mlp.linear_2."))
    cls = g.node("Gather", x, g.constant([0], np.int64), axis=0)
    x = linear(norm(cls, "encoder.ln"), "heads.head.")
    g.save(path, x, image, logits)
