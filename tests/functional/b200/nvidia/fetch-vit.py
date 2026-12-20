#!/usr/bin/env python3
"""Build ViT-B/16 weights, a single ImageNet input and NumPy reference tensors."""
import argparse
from math import erf
from pathlib import Path

import numpy as np

from vision_data import half, load_model, reference_attention, write_tensor


def reference(weights, image, output):
    def emit(array, dtype="<f4"):
        return write_tensor(output, array, dtype)

    def linear(x, name):
        weight = emit(weights[name + "weight"], "<f2").reshape(-1, x.shape[-1])
        bias = emit(weights[name + "bias"])
        return half(x) @ weight.T + bias

    def norm(x, name):
        centered = x - x.mean(axis=-1, keepdims=True)
        scale = emit(weights[name + ".weight"])
        bias = emit(weights[name + ".bias"])
        return scale * centered / np.sqrt((centered * centered).mean(axis=-1, keepdims=True) + 1e-6) + bias

    # Each input row matches one C,H,W patch in the projection filter.
    patches = image.reshape(14, 16, 14, 16, 3).transpose(0, 2, 4, 1, 3).reshape(196, 768)
    tokens = linear(emit(patches, "<f2"), "conv_proj.")
    cls = emit(weights["class_token"]).reshape(1, 768)
    pos = emit(weights["encoder.pos_embedding"]).reshape(197, 768)
    x = emit(np.concatenate((cls, tokens)) + pos)
    gelu_erf = np.vectorize(erf, otypes=[np.float32])
    for i in range(12):
        prefix = f"encoder.layers.encoder_layer_{i}."
        y = norm(x, prefix + "ln_1")
        qkv = linear(y, prefix + "self_attention.in_proj_")
        y = reference_attention(qkv, 12, half_scores=False)
        x = emit(x + linear(y, prefix + "self_attention.out_proj."))
        y = linear(norm(x, prefix + "ln_2"), prefix + "mlp.linear_1.")
        y = 0.5 * y * (1 + gelu_erf(y * np.float32(0.5**0.5)))
        x = emit(x + linear(y, prefix + "mlp.linear_2."))
    out = emit(linear(norm(x[:1], "encoder.ln"), "heads.head."))
    print("ViT CPU top five", np.argsort(-out[0])[:5])
    if out.argmax() != 258:
        raise ValueError("Unexpected ViT-B/16 classification")

    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--onnx", type=Path, help="export a TensorRT model and reference instead")
    args = parser.parse_args()
    directory = args.directory
    directory.mkdir(parents=True, exist_ok=True)
    weights, image = load_model(directory, "vit_b_16-c867db91.pth",
                                "c867db91d3e12c6cbadabb610d73c24a546bf82d8c03a9fea34f43a712ddb0e9")
    if args.onnx:
        from export_vision import vit
        vit(args.onnx, weights, image, reference(weights, image, None))
        return
    with (directory / "vit.bin").open("wb") as output:
        reference(weights, image, output)


if __name__ == "__main__":
    main()
