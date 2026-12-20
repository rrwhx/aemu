#!/usr/bin/env python3
"""Export the first Stories42M query projection for the Linux CUDA test."""
import argparse
from pathlib import Path

import mxfp4


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path, help="Stories42M MXFP4 GGUF")
    parser.add_argument("output", type=Path, help="path to mxfp4Query.bin")
    args = parser.parse_args()
    weights, vocab, prompt = mxfp4.load_model(args.model)

    # llama.cpp b6500 tokenization of journey() in inference.cpp. The
    # first 128 tokens end at "They drew" on the way to Oslo.
    sentence = ("▁On ▁the ▁way ▁to {} , ▁the ▁children ▁looked ▁out ▁of ▁the ▁train ▁window . "
                "▁They ▁drew ▁a ▁map ▁of ▁the ▁streets ▁and ▁wrote ▁the ▁names ▁of ▁the "
                "▁countries ▁in ▁a ▁little ▁blue ▁book . <0x0A>")
    pieces = ["▁"]
    for city in ("▁London", "▁Paris", "▁Rome", "▁Os lo"):
        pieces.extend(sentence.format(city).split())
    tokens = [prompt[0]] + [vocab.index(piece) for piece in pieces[:127]]
    x = mxfp4.embed(None, weights["token_embd"][tokens])
    a = mxfp4.quantize(None, mxfp4.normalize(None, x, weights["blk.0.attn_norm"]))
    b = weights["blk.0.attn_q"]
    expected = mxfp4.project(None, a, b)
    with args.output.open("wb") as output:
        a.tofile(output)
        b.tofile(output)
        expected.astype("<f4", copy=False).tofile(output)


if __name__ == "__main__":
    main()
