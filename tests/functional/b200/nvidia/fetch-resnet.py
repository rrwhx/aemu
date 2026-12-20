#!/usr/bin/env python3
"""Build FP16 ResNet-18/50 inputs and NumPy layer references for a single image."""
import argparse
from pathlib import Path

import numpy as np

from vision_data import load_model, write_tensor


MODELS = {
    18: ("resnet18-f37072fd.pth", "f37072fd47e89c5e827621c5baffa7500819f7896bbacec160b1a16c560e07ec"),
    50: ("resnet50-0676ba61.pth", "0676ba61b6795bbe1773cffd859882e5e297624d384b6993f7c9e683e722fb8a"),
}


def reference(weights, x, depth, output):
    # A record starts with the number of scalar values. Save GPU weights
    # in OHWI order and activations in HWC. CPU products use flattened OIHW.
    def emit(array, dtype="<f2"):
        return write_tensor(output, array, dtype)

    def conv_bn(a, conv, bn, stride):
        filt = weights[conv + ".weight"].astype(np.float16).astype(np.float32)
        out, channels, k, _ = filt.shape
        if channels != a.shape[-1]:
            raise ValueError(f"{conv} input channel mismatch")
        emit(filt.transpose(0, 2, 3, 1))
        pad = k // 2
        a = np.pad(a, ((pad, pad), (pad, pad), (0, 0)))
        windows = np.lib.stride_tricks.sliding_window_view(a, (k, k), axis=(0, 1))[::stride, ::stride]
        y = windows.reshape(*windows.shape[:2], -1) @ filt.reshape(out, -1).T
        y = emit(y)
        scale, bias, mean, var = [emit(weights[bn + "." + field], "<f4")
                                   for field in ("weight", "bias", "running_mean", "running_var")]
        return emit((y - mean) * scale / np.sqrt(var + 1e-5) + bias)

    x = emit(x)
    x = np.maximum(0, conv_bn(x, "conv1", "bn1", 2))
    padded = np.pad(x, ((1, 1), (1, 1), (0, 0)), constant_values=-np.inf)
    x = emit(np.lib.stride_tricks.sliding_window_view(padded, (3, 3), axis=(0, 1))[::2, ::2]
             .max(axis=(-1, -2)))
    stages = (3, 4, 6, 3) if depth == 50 else (2, 2, 2, 2)
    for layer, blocks in enumerate(stages, 1):
        for block in range(blocks):
            prefix = f"layer{layer}.{block}."
            stride = 2 if layer > 1 and block == 0 else 1
            y = x
            # Torchvision's bottleneck puts stride on the middle 3x3.
            strides = (1, stride, 1) if depth == 50 else (stride, 1)
            for i, step in enumerate(strides, 1):
                y = conv_bn(y, prefix + f"conv{i}", prefix + f"bn{i}", step)
                if i < len(strides):
                    y = np.maximum(0, y)
            if prefix + "downsample.0.weight" in weights:
                x = conv_bn(x, prefix + "downsample.0", prefix + "downsample.1", stride)
            x = emit(np.maximum(0, x + y))

    x = emit(x.mean(axis=(0, 1)))
    w = emit(weights["fc.weight"])
    bias = emit(weights["fc.bias"], "<f4")
    logits = emit(w @ x + bias, "<f4")
    print("CPU top five", np.argsort(-logits)[:5])
    if logits.argmax() != 258:
        raise ValueError(f"Unexpected ResNet-{depth} classification")

    return logits


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--onnx", type=Path, help="export a TensorRT model and reference instead")
    parser.add_argument("--depth", type=int, choices=MODELS, default=18)
    args = parser.parse_args()
    directory = args.directory
    directory.mkdir(parents=True, exist_ok=True)
    weights, x = load_model(directory, *MODELS[args.depth])
    if args.onnx:
        if args.depth != 18:
            parser.error("--onnx supports ResNet-18")
        from export_vision import resnet18
        resnet18(args.onnx, weights, x, reference(weights, x, 18, None))
        return
    with (directory / f"resnet{args.depth}.bin").open("wb") as output:
        reference(weights, x, args.depth, output)


if __name__ == "__main__":
    main()
