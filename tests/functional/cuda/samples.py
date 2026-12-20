#!/usr/bin/env python3
"""Verify prebuilt Linux x86-64 CUDA 12.8 programs against the host runtime."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from atomics import check_atomics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bin", type=Path, help="directory containing the dynamically linked samples")
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--model", type=Path, help="also run stories with these checkpoint/tokenizer inputs")
    parser.add_argument("--tokens", type=int, default=32)
    parser.add_argument("--reference", type=Path, help="compare the complete generated text")
    args = parser.parse_args()
    if args.reference and not args.model:
        parser.error("--reference needs --model")
    env = dict(os.environ, LD_LIBRARY_PATH=str((args.build_dir / "cuda").resolve()),
               AEMU_CUDA_TRACE="1")

    def run(name, flags, markers, minimum=1, cwd=None):
        proc = subprocess.run([(args.bin / name).resolve(), *flags], cwd=cwd, env=env,
                              timeout=300, capture_output=True, text=True)
        match = re.search(r"^aemu-cuda: launches=(\d+)$", proc.stderr, re.M)
        launches = int(match[1]) if match else 0
        if name == "simpleAtomicIntrinsics":
            minimum = check_atomics(proc.stdout)
        if (proc.returncode or launches < minimum or "mismatch i=" in proc.stdout or
                re.search(r"^aemu-cuda: launch .* failed", proc.stderr, re.M) or
                any(m not in proc.stdout for m in markers) or "Test failed" in proc.stdout):
            raise SystemExit(f"{name} failed ({proc.returncode})\n{proc.stdout}\n{proc.stderr}")
        print(f"{name}: {launches} launches passed" if minimum else f"{name}: device query passed")
        return proc.stdout

    for query in ("deviceQuery", "deviceQueryDrv"):
        run(query, [], ["AEMU Blackwell SM100", "Result = PASS"], 0)
    vector = run("vectorAdd", [], [])
    if not any(marker in vector for marker in ("Test PASSED", "Unified Memory: CPU and GPU answers match")):
        raise SystemExit("vectorAdd did not verify its result")
    run("matrixMul", ["-wA=64", "-hA=32", "-wB=32", "-hB=64"], ["Result = PASS"], 301)
    for variant in (6, 7):
        output = run("reduction", ["-n=8192", "-threads=128", f"-kernel={variant}", "-type=int"],
                     ["Test passed"], 101)
        results = re.findall(r"[GC]PU result = (\d+)", output)
        if len(results) != 2 or results[0] != results[1]:
            raise SystemExit(f"reduction {variant}: {results}")
    run("simpleAtomicIntrinsics", [], [])
    run("simpleStreams", ["-sync_method=0", "-use_cuda_malloc_host"], ["4 streams:"], 501)
    run("transpose", ["-dimX=64", "-dimY=64"], ["Test passed"], 808)
    output = run("scan", [], ["Shutting down..."], 33)
    if output.count("Results Match") != 17:
        raise SystemExit("scan did not validate every size")
    run("cudaTensorCoreGemm", [], ["high performance kernel compute_gemm",
                                   "Verifying correctness of the computations..."])
    optional = {
        "vmGraph": (779, ["VMM aliases passed", "CUDA Graph replay passed", "Async pool passed",
                          "Managed prefetch passed", "Managed replay passed", "Managed async transfer passed"]),
        "dynamic": (6, ["Dynamic child launches passed"]),
        "deviceGraph": (8, ["Device graph tail launch passed", "Device graph fire and forget passed"]),
        "cdpSimpleQuicksort": (2, ["Validating results: OK"]),
        "operations": (21, ["Packed arithmetic and 64-bit warp matches passed",
                            "Launch geometry passed", "CUDA operations passed"]),
        "precision": (3, ["FP16 BF16 FP4 FP8 round trips passed", "MMA FP16 passed", "MMA BF16 passed"]),
        "dependent": (9, ["Dependent launch passed", "Captured kernels passed",
                          "Cluster ranks passed"]),
        "blackwell": (4, ["TMA gather4 and scatter4 passed", "TMA max reduction passed",
                          "TMA im2col and bulk reduction passed", "Fused SM100 attention passed"]),
        "tensorMap": (4, ["Packed tensor maps passed", "1D TMA boundaries and reduction passed"]),
        "cutlassGemm": (1, ["Dense GEMM passed"]),
        "cutlassPrimitives": (11, ["CUB and CUTLASS primitives passed"]),
        "cutlassGen": (2, ["GQA generation passed elements=4096"]),
        "cutlassMla": (1, ["MLA paged attention passed elements=131072"]),
        "cutlassFmha": (3, [f"CUTLASS FMHA {kind} passed elements=16384"
                            for kind in ("FP16", "FP8", "causal")]),
        "cutlassFp4": (6, [f"CUTLASS {kind} passed elements=16384" for kind in ("MXFP4", "NVFP4")]),
        "cutlassGrouped": (6, ["Grouped FP8 MoE passed", "products=12288 outputs=3072"]),
        "cutlassSparse": (8, [f"Sparse {kind} passed elements=32768"
                              for kind in ("FP16", "NVFP4", "MXFP8 x MXFP4", "MXFP8 x MXFP6")]),
        "flashinferDecode": (32, ["FlashInfer paged decode passed elements=2048",
                                  "FlashInfer split decode passed elements=2048",
                                  "FlashInfer page boundary passed steps=3",
                                  "FlashInfer paged append and reuse passed steps=4"]),
    }
    for name, (launches, expected) in optional.items():
        if (args.bin / name).is_file():
            run(name, [], expected, launches, args.bin)
    run("transformer", [], ["RMSNorm passed", "Causal softmax passed",
                            "Attention passed", "Transformer block passed"], 12)
    if args.model:
        text = run("stories", [str(args.tokens), "Once", "upon", "a", "time"],
                   ["Stories260K passed steps="], 62, args.model)
        generated = text.split("\n", 1)[1].split("\nStories260K passed", 1)[0]
        if args.reference and generated.rstrip("\n") != args.reference.read_text().rstrip("\n"):
            raise SystemExit("generated text differs from the reference")
        print(text.rstrip().splitlines()[-1])


if __name__ == "__main__":
    main()
