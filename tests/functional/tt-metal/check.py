#!/usr/bin/env python3
"""Build and run TT-Metalium and TT-NN C++ examples on AEMU Wormhole."""

import argparse
import os
from pathlib import Path
import re
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]

# Several upstream programs only print their result, even on a mismatch.
METAL = {
    "hello_world_datamovement_kernel": ("Data Movement core 0.", "Data Movement core 1."),
    "hello_world_compute_kernel": ("the UNPACK core", "the MATH core", "the PACK core"),
    "hello_world_datatypes_kernel": ("I have retrieved", "It is: 1.23"),
    "add_2_integers_in_riscv": ("Success: Result is 21",),
    "add_2_integers_in_compute": ("Success: Result matches expected value!",),
    "NoC_tile_transfer": ("Result = 14 : Expected = 14",),
    "shard_data_rm": ("Program finished successfully.",),
    "loopback": ("Test Passed",),
    "custom_sfpi_add": ("Test Passed",),
    "custom_sfpi_smoothstep": ("Test Passed",),
    "eltwise_binary": ("Test Passed",),
    "eltwise_sfpu": ("Test Passed",),
    "sfpu_eltwise_chain": (),
    "long_matmul": ("Test Passed",),
    "matmul_single_core": ("Test Passed",),
    "matmul_multi_core": ("Test Passed",),
    "matmul_multicore_reuse": ("Test Passed",),
    "matmul_multicore_reuse_mcast": ("Test Passed",),
}
TTNN = {
    "ttnn_example_add": (),
    "ttnn_add_matmul": ("TT-NN add and matmul matched 4096 BF16 elements each",),
}
CHECKS = METAL | TTNN
MIN_PCC = {
    "sfpu_eltwise_chain": 0.999,
    "matmul_single_core": 0.97,
    "matmul_multi_core": 0.97,
    "matmul_multicore_reuse": 0.99,
    "matmul_multicore_reuse_mcast": 0.98,
}
SMOKE = ("hello_world_compute_kernel", "add_2_integers_in_riscv", "eltwise_binary",
         "matmul_multi_core")
COUNTERS = re.compile(r"AEMU_WORMHOLE cycles=(\d+) bar_read=(\d+) bar_write=(\d+) "
                      r"dma_read=(\d+) dma_write=(\d+)")


def target(name):
    if name in TTNN:
        return name
    if name == "custom_sfpi_smoothstep":
        return "metal_example_custom_smoothstep"
    return "metal_example_" + name.lower()


def build(work, prefix, names, jobs, env):
    projects = sorted({"matmul" if n.startswith("matmul_") else n for n in names})
    out = work / "examples"
    commands = [
        [ROOT / "configure", f"--build-dir={work}/aemu"],
        ["make", f"-j{jobs}", "-f", "Makefile", "-f", HERE / "bridge.mk",
         f"BUILD_DIR={work}/aemu", "tt-metal-bridge"],
        ["cmake", "-S", HERE, "-B", out, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         f"-DSDK={prefix}", "-DEXAMPLES=" + ";".join(projects)],
        ["cmake", "--build", out, "--parallel", str(jobs), "--target", *map(target, names)],
    ]
    log = work / "build.log"
    with log.open("wb") as stream:
        for cmd in commands:
            result = subprocess.run(cmd, env=env, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT)
            if result.returncode:
                raise SystemExit(f"{cmd[0]} failed, see {log}")


def check_result(name, mode, output):
    for marker in CHECKS[name]:
        if marker not in output:
            raise ValueError(f"missing {marker!r}")
    # The initial discovery probe can close the simulator at cycle zero.
    sessions = COUNTERS.findall(output)
    if not sessions:
        raise ValueError("missing AEMU simulator counters")
    cycles, reads, writes, dma_read, dma_write = map(int, sessions[-1])
    if not (cycles and reads and writes):
        raise ValueError("no AEMU clock or BAR traffic")
    if mode == "fast" and not (dma_read and dma_write):
        raise ValueError("missing host DMA traffic")
    summary = f"cycles={cycles} DMA={dma_read}/{dma_write}"
    if name in MIN_PCC:
        match = re.search(r"Metalium vs Golden -- PCC = (\S+)", output)
        if not match or not MIN_PCC[name] < float(match[1]) <= 1:
            raise ValueError("missing or invalid golden correlation")
        summary += f" PCC={match[1]}"
    return summary


def run(work, mode, name, env, timeout):
    env = dict(env, TT_METAL_CACHE=str(work / "cache" / mode))
    if mode == "slow":
        env["TT_METAL_SLOW_DISPATCH_MODE"] = "1"
    if name.startswith("hello_world_"):
        env["TT_METAL_DPRINT_CORES"] = "0,0"
    log = work / f"{mode}-{name}.log"
    try:
        with log.open("wb") as stream:
            subprocess.run([work / "examples/bin" / target(name)], cwd=work, env=env,
                           stdout=stream, stderr=subprocess.STDOUT, timeout=timeout, check=True)
        summary = check_result(name, mode, log.read_text(errors="replace"))
    except (ValueError, subprocess.SubprocessError) as exc:
        raise SystemExit(f"{mode} {name} failed ({exc}), see {log}") from exc
    print(f"PASS {mode} {name} {summary}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", type=Path, required=True, help="TT-Metalium SDK usr directory")
    parser.add_argument("--build-dir", type=Path, default=Path("build/tt-metal"))
    parser.add_argument("--dispatch", choices=("both", "fast", "slow"), default="both")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--all", action="store_true", help="run all 18 TT-Metalium examples")
    group.add_argument("--ttnn", action="store_true", help="run TT-NN add and matmul")
    group.add_argument("--example", choices=METAL, action="append", help="select one or more")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=180, help="seconds per execution")
    args = parser.parse_args()
    names = args.example or SMOKE
    if args.ttnn:
        names = list(TTNN)
    elif args.all:
        names = list(METAL)
    modes = ("slow", "fast") if args.dispatch == "both" else (args.dispatch,)
    prefix, work = args.prefix.resolve(), args.build_dir.resolve()
    home = prefix / "libexec/tt-metalium"
    if not (home / "runtime/sfpi/compiler/bin/riscv-tt-elf-g++").is_file():
        parser.error(f"missing TT-Metalium JIT package under {prefix}")
    if args.jobs < 1 or args.timeout < 1:
        parser.error("jobs and timeout must be positive")

    (work / "tmp").mkdir(parents=True, exist_ok=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith("TT_METAL_")}
    for key, path in (("CMAKE_PREFIX_PATH", prefix), ("LD_LIBRARY_PATH", prefix / "lib")):
        env[key] = str(path) + (os.pathsep + env[key] if env.get(key) else "")
    env.update(TMPDIR=str(work / "tmp"), TT_METAL_HOME=str(home),
               TT_METAL_RUNTIME_ROOT=str(home), TT_METAL_INSPECTOR_RPC="0",
               TT_METAL_KERNEL_PATH=str(prefix / "share/tenstorrent/kernels") + "/",
               TT_METAL_SIMULATOR=str(work / "aemu/libaemu-wh.so"))
    build(work, prefix, names, args.jobs, env)
    for mode in modes:
        for name in names:
            run(work, mode, name, env, args.timeout)


if __name__ == "__main__":
    main()
