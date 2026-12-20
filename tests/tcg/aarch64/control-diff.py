#!/usr/bin/env python3
"""Check normal A64 EL0 execution and the default Linux signal on guest faults."""
import argparse
from pathlib import Path
import sys
import resource
import signal
import struct
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def vector_profile(emulator, model, guest):
    cpu = ["-cpu", model] if model else []
    raw = subprocess.check_output([emulator, *cpu, guest, "vector"])
    # Vector-related auxv bits and ID fields.
    masks = (
        (1 << 22) | (3 << 35) | (0x1ff << 39),
        (0x3f << 1) | (15 << 9) | (0xff << 23) |
        (0x7f << 36) | (1 << 45) | (0x3f << 57),
        0xf << 32, 0xf << 24, 0xffffffffffffffff,
        0xffffffffffffffff,
    )
    values = struct.unpack("<6Q4q", raw)
    return tuple(value & mask for value, mask in zip(values, masks)) + values[6:]


def check_vector_profiles(args, guest):
    profiles = (
        (None, None, 64, 32),
        ("max", "max", 64, 32),
        ("max-v8", "max-v8", 64, -22),
        ("max-v9", "max-v9", 64, 32),
        ("max-v9,sve-max-vq=1", "max-v9,sve-max-vq=1", 16, 32),
        ("max-v8,sve-max-vq=3", "max-v8,sve-max-vq=3", 48, -22),
        ("max,+sve,+sme", "max", 64, 32),
        ("max,-sve", "max,sve=off", -22, 32),
        ("max,-sme", "max,sme=off", 64, -22),
        ("max,-sve,-sme", "max,sve=off,sme=off", -22, -22),
        ("cortex-a53", "cortex-a53", -22, -22),
        ("neoverse-v1", "neoverse-v1", 32, -22),
        ("cortex-a710", "cortex-a710", 16, -22),
        ("neoverse-n2", "neoverse-n2", 16, -22),
        ("neoverse-v1,-sve", "neoverse-v1,sve=off", -22, -22),
    )
    for model, reference_model, vl, svl in profiles:
        expected = vector_profile(args.qemu, reference_model, guest)
        actual = vector_profile(args.emulator, model, guest)
        assert expected[6:] == (vl, max(vl, 0), svl, max(svl, 0)), (reference_model, expected)
        if actual != expected:
            raise SystemExit(f"{model}: vector auxv, ID or VL mismatch\nQEMU={expected}\nAEMU={actual}")
    # AEMU also allows the independent streaming vector length to be capped.
    capped = vector_profile(args.emulator, "max-v9,sve-max-vq=3,sme-max-vq=1", guest)
    if capped[6:] != (48, 48, 16, 16):
        raise SystemExit(f"incorrect SVE/SME caps: {capped[6:]}")
    for cpu, case, status in (
        ("max-v8", "eor3", -signal.SIGILL), ("max-v9", "eor3", 0),
        ("max-v9,sve-max-vq=1", "f64mm", -signal.SIGILL),
        ("max-v8,sve-max-vq=2", "f64mm", 0),
        ("max-v9,sve-max-vq=3", "large", 48),
    ):
        for emulator in (args.qemu, args.emulator):
            result = subprocess.run([emulator, "-cpu", cpu, guest, "z", case], capture_output=True)
            if result.returncode != status:
                raise SystemExit(f"{emulator}: {cpu} {case}: expected {status}, got {result.returncode}")
    for model, vl in (("neoverse-v1", 32), ("cortex-a710", 16), ("neoverse-n2", 16)):
        for emulator in (args.qemu, args.emulator):
            without_sve = model + (",sve=off" if emulator == args.qemu else ",-sve")
            for cpu, case, status in (
                (model, "small", 16), (model, "large", vl), (without_sve, "large", -signal.SIGILL),
                (model, "eor3", -signal.SIGILL if model == "neoverse-v1" else 0),
                (model, "aes", -signal.SIGILL if model == "neoverse-v1" else 0),
                (model, "predicate-counter", -signal.SIGILL), (model, "x", 0),
                ("cortex-a53", "x", -signal.SIGBUS),
            ):
                result = subprocess.run([emulator, "-cpu", cpu, guest, "z", case], capture_output=True)
                if result.returncode != status:
                    raise SystemExit(f"{emulator}: {cpu} {case}: expected {status}, got {result.returncode}")
    # Arm requires SVE_B16B16 for indexed BFMUL and SSBS2 for register access.
    for cpu, case, status in (
        ("neoverse-v1", "bfmul", -signal.SIGILL), ("neoverse-n2", "bfmul", -signal.SIGILL),
        ("cortex-a710", "bfmul", -signal.SIGILL), ("cortex-a53", "dot", -signal.SIGILL),
        ("cortex-a76", "dot", 0), ("cortex-a76", "register", -signal.SIGILL),
        ("neoverse-n1", "register", 0),
    ):
        result = subprocess.run([args.emulator, "-cpu", cpu, guest, "z", case], capture_output=True)
        if result.returncode != status:
            raise SystemExit(f"{cpu} {case}: expected {status}, got {result.returncode}")
    for emulator, restricted in ((args.qemu, "max,sve=off"), (args.emulator, "max,-sve")):
        subprocess.run([emulator, "-cpu", restricted, guest, "mode", "s"], check=True)
        for model in ("max", restricted):
            subprocess.run([emulator, "-cpu", model, guest, "mode", "k"], check=True)
        for case in ("a", "f", "g", "b", "n", "d", "u", "h"):
            subprocess.run([emulator, "-cpu", "max", guest, "mode", case], check=True)
            result = subprocess.run([emulator, "-cpu", restricted, guest, "mode", case],
                                    stderr=subprocess.PIPE)
            if result.returncode != -signal.SIGILL:
                raise SystemExit(f"{emulator} streaming case {case}: expected SIGILL, got {result.returncode}")
    # QEMU omits the FEAT_SVE_B16B16 check on indexed BFMUL.
    subprocess.run([args.emulator, "-cpu", "max", guest, "mode", "i"], check=True)
    result = subprocess.run([args.emulator, "-cpu", "max,-sve", guest, "mode", "i"],
                            stderr=subprocess.PIPE)
    if result.returncode != -signal.SIGILL:
        raise SystemExit("indexed BFMUL requires SVE_B16B16")
    for emulator, cpu in ((args.qemu, "cortex-a53,sve=on"), (args.emulator, "cortex-a53,+sve"),
                          (args.qemu, "cortex-a53,sme=on"), (args.emulator, "cortex-a53,+sme")):
        result = subprocess.run([emulator, "-cpu", cpu, guest, "vector"], capture_output=True)
        if result.returncode not in (1, 2) or result.stdout:
            raise SystemExit(f"{emulator}: {cpu} expected a CPU option error, got {result.returncode}")
    print("AArch64 vector auxv, CPU ID, default lengths and SME-only access checks match QEMU")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("emulator")
    parser.add_argument("--qemu", default="qemu-aarch64")
    parser.add_argument("--cc")
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    with tcg.workspace() as tmp:
        guest = Path(tmp) / "guest"
        tcg.assemble("aarch64", guest, Path(__file__).with_name("control.S").read_text(),
                     cc=args.cc, flags=["-march=armv8-a"], cpp=True)
        for emulator in (args.qemu, args.emulator):
            cmd = [emulator, "-cpu", "cortex-a53", guest]
            subprocess.run(cmd, check=True)
            subprocess.run(cmd + ["j"], check=True)
            for case, expected in (("u", signal.SIGILL), ("n", signal.SIGILL),
                                   ("p", signal.SIGILL), ("b", signal.SIGTRAP),
                                   ("a", signal.SIGBUS), ("i", signal.SIGBUS),
                                   ("w", signal.SIGSEGV), ("x", signal.SIGSEGV),
                                   ("t", signal.SIGILL), ("c", signal.SIGILL),
                                   ("l", signal.SIGILL), ("h", signal.SIGILL),
                                   ("r", signal.SIGSEGV)):
                result = subprocess.run(cmd + [case], stderr=subprocess.PIPE)
                if result.returncode != -expected:
                    raise SystemExit(f"{cmd[0]} case {case}: expected {expected.name},"
                                     f" returncode={result.returncode}")
        if subprocess.run([args.emulator, guest, "s"]).returncode != -signal.SIGBUS:
            raise SystemExit("misaligned SP access did not deliver SIGBUS")
        check_vector_profiles(args, guest)
    print("auxv, FP trap controls/status, TLS, virtual timer, TBI, cache maintenance, "
          "exclusive monitor, HINT fallback, code replacement, 13 differential faults and misaligned SP passed")


if __name__ == "__main__":
    main()
