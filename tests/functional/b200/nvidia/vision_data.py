"""Load verified Torchvision FP32 tensors and the ImageNet test image."""
from collections import OrderedDict
import pickle
import struct
import zipfile

import numpy as np
from PIL import Image

from model_data import fetch, fetch_image


class Weights(pickle.Unpickler):
    """Read only the float storage and contiguous views in the pinned checkpoint."""
    def __init__(self, archive):
        self.archive = archive
        super().__init__(archive.open("archive/data.pkl"))

    def persistent_load(self, spec):
        kind, dtype, key, _, count = spec
        if kind != "storage" or dtype != "float":
            raise ValueError("Unexpected tensor storage")
        return np.frombuffer(self.archive.read(f"archive/data/{key}"), "<f4", count)

    @staticmethod
    def tensor(data, offset, shape, strides, *_):
        result = data[offset:].reshape(shape)
        if tuple(s // 4 for s in result.strides) != strides:
            raise ValueError("Unexpected tensor strides")
        return result

    def find_class(self, module, name):
        return {("collections", "OrderedDict"): OrderedDict, ("torch", "FloatStorage"): "float",
                ("torch._utils", "_rebuild_tensor_v2"): self.tensor,
                ("torch._utils", "_rebuild_parameter"): lambda value, *_: value}[module, name]


def load_model(directory, filename, digest):
    checkpoint = fetch(directory, "https://download.pytorch.org/models/", filename, digest)
    photo = fetch_image(directory)
    with zipfile.ZipFile(checkpoint) as archive:
        weights = Weights(archive).load()
    with Image.open(photo) as image:
        image = image.convert("RGB")
        w, h = image.size
        short = min(w, h)
        image = image.resize((256 * w // short, 256 * h // short), Image.Resampling.BILINEAR)
        x, y = (round((s - 224) / 2) for s in image.size)
        rgb = np.asarray(image.crop((x, y, x + 224, y + 224))) / 255.
    return weights, (rgb - [0.485, 0.456, 0.406]) / [0.229, 0.224, 0.225]


def write_tensor(output, array, dtype):
    """Store one length-prefixed record and return the rounded FP32 reference input."""
    data = array.astype(dtype, copy=False)
    if output is not None:
        output.write(struct.pack("<I", data.size))
        data.tofile(output)
    return data.astype(np.float32, copy=False)


def half(x):
    """Round a tensor to FP16 before the next FP32 product."""
    return x.astype(np.float16).astype(np.float32)


def reference_attention(qkv, heads, *, half_scores):
    """Unpack projected tokens and compute independent per-head attention."""
    tokens = len(qkv)
    q, k, v = half(qkv).reshape(tokens, 3, heads, -1).transpose(1, 2, 0, 3)
    scores = q @ k.transpose(0, 2, 1)
    if half_scores:
        scores = half(scores)
    scores /= np.sqrt(np.float32(q.shape[-1]))
    prob = np.exp(scores - scores.max(axis=-1, keepdims=True))
    attended = half(prob / prob.sum(axis=-1, keepdims=True)) @ v
    return attended.transpose(1, 0, 2).reshape(tokens, -1)
