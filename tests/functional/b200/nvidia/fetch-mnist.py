#!/usr/bin/env python3
"""Extract the fixed MNIST-12 tensors and the first ten MNIST test images."""
import argparse
import gzip
from pathlib import Path
import struct
import tarfile

from model_data import fetch


MODEL = "https://media.githubusercontent.com/media/onnx/models/c5cae0f1942c8d7727372c7b1f6b485aa39e4421/validated/vision/classification/mnist/model/"
DATA = "https://storage.googleapis.com/cvdf-datasets/mnist/"


# Only the verified ONNX archive is read. Its model, graph and tensor
# messages use varints and length-delimited fields at these three levels.
def varint(data, pos):
    value = 0
    for shift in range(0, 64, 7):
        byte = data[pos]
        pos += 1
        value |= (byte & 127) << shift
        if byte < 128:
            return value, pos
    raise ValueError("Invalid varint")


def fields(data):
    pos = 0
    while pos < len(data):
        tag, pos = varint(data, pos)
        value, pos = varint(data, pos)
        if tag & 7 == 2:
            value, pos = data[pos:pos + value], pos + value
        elif tag & 7:
            raise ValueError(f"Unexpected field type {tag & 7}")
        yield tag >> 3, value


def emit(out, name, kind, values):
    print(f"static const {kind} {name}[] = {{", file=out)
    for start in range(0, len(values), 12):
        print("    " + ", ".join(map(str, values[start:start + 12])) + ",", file=out)
    print("};", file=out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    directory = parser.parse_args().directory
    directory.mkdir(exist_ok=True, parents=True)
    model = fetch(directory, MODEL, "mnist-12.tar.gz",
                  "a53a59dcaca8804a0f6dfda9a3cf2e082979589391dbde73640b60684f1d24e9")
    images = fetch(directory, DATA, "t10k-images-idx3-ubyte.gz",
                   "8d422c7b0a1c1c79245a5bcf07fe86e33eeafee792b84584aec276f5a2dbc4e6")
    labels = fetch(directory, DATA, "t10k-labels-idx1-ubyte.gz",
                   "f7ae60f92e00ec6debd23a6088c31dbd2371eca3ffa0defaefb259924204aec6")
    with tarfile.open(model) as archive:
        model_data = archive.extractfile("mnist-12/mnist-12.onnx").read()
        (directory / "mnist-12.onnx").write_bytes(model_data)
        graph = dict(fields(model_data))[7]
        weights = {}
        for key, value in fields(graph):
            if key == 5:  # GraphProto.initializer
                tensor = dict(fields(value))
                if tensor[2] == 1:  # FLOAT, packed float_data
                    weights[tensor[8].decode()] = tensor[4]
        for key in ("input", "output"):
            case = archive.extractfile(f"mnist-12/test_data_set_0/{key}_0.pb")
            weights[key] = dict(fields(case.read()))[9]  # TensorProto.raw_data

    with (directory / "mnist-data.h").open("w") as out:
        for name, key, size in (("filter1", "Parameter5", 200), ("bias1", "Parameter6", 8),
                                ("filter2", "Parameter87", 3200), ("bias2", "Parameter88", 16),
                                ("matrix", "Parameter193", 2560), ("bias3", "Parameter194", 10),
                                ("sample", "input", 784), ("logits", "output", 10)):
            values = struct.unpack(f"<{size}f", weights[key])
            emit(out, name, "float", [v.hex() + "f" for v in values])
        emit(out, "pixels", "unsigned char", gzip.decompress(images.read_bytes())[16:16 + 7840])
        emit(out, "labels", "unsigned char", gzip.decompress(labels.read_bytes())[8:18])


if __name__ == "__main__":
    main()
