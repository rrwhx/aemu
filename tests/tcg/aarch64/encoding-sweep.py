#!/usr/bin/env python3
"""Cross-check integer, FP and AdvSIMD register decode rows against QEMU."""
import argparse
from pathlib import Path
import sys
import re
import resource
import subprocess
from regdump import MODES, compare

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg


def patterns(source):
    """Each row's fixed bits constrain q/U/size/lanes; vary remaining fields."""
    words = {}
    groups = (5, 7, 8, 9, 13, 15)  # immediate and register data processing
    for line in source.read_text().splitlines():
        fields = line.split("#", 1)[0].split()
        if not fields or not fields[0][0].isupper():
            continue
        pattern = ""
        for token in fields[1:]:
            if re.fullmatch(r"[.01-]+", token):
                pattern += token
            elif match := re.fullmatch(r"\w+:s?(\d+)", token):
                pattern += "." * int(match[1])
            else:
                break
        if len(pattern) != 32:
            continue
        fixed = int("".join("1" if b in "01" else "0" for b in pattern), 2)
        value = int(re.sub(r"[.-]", "0", pattern), 2)
        for size in range(4):
            for variant in range(8):
                for imm in (0, 3, 7, 8, 15, 16, 31, 32, 63):
                    # Use caller-save integer and vector registers. Vary
                    # immediate fields, lane width, Q, sf and alternate sizes.
                    fields_value = (variant << 29 | size << 22 | (imm & 3) << 20 |
                                    1 << 16 | imm << 10 | 3)
                    insn = value | (fields_value & ~fixed)
                    if insn >> 25 & 15 in groups:
                        words.setdefault(insn, fields[0])
    # Flip fixed opcode/size bits around known decode rows. This catches a
    # loose mask accepting instructions in an unallocated or later ISA space.
    for word, name in list(words.items()):
        for bit in (10, 11, 16, 21, 22, 23, 28, 29, 30, 31):
            near = word ^ (1 << bit)
            if near >> 25 & 15 in groups:
                words.setdefault(near, f"adjacent to {name}")
    # INS (element) takes only the upper part of imm4 for H/S/D. Exercise
    # noncanonical but allocated immediates, which assemblers normalize.
    for imm5 in range(1, 32):
        for imm4 in range(16):
            words[0x6e000403 | (imm5 << 16) | (imm4 << 11)] = "INS_element"
    return words


def build(cc, out, words):
    asm = [".text", ".balign 4", ".globl probes, probes_end", "probes:"]
    asm.extend(f".inst 0x{word:08x}\nret" for word in words)
    asm.append("probes_end:")
    subprocess.run([*tcg.compiler("aarch64", cc), "-march=armv8-a", "-O2", "-static", "-fno-pie", "-no-pie",
                    Path(__file__).with_name("encoding-probe.c"), "-x", "assembler",
                    "-", "-o", out], input=("\n".join(asm) + "\n").encode(), check=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("emulator")
    p.add_argument("qemu_source")
    p.add_argument("--qemu", default="qemu-aarch64")
    p.add_argument("--cc")
    p.add_argument("--cpu", choices=("cortex-a53", "max"), default="cortex-a53")
    p.add_argument("--report-missing", action="store_true",
                   help="report missing allocations and compare the accepted encodings")
    args = p.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    all_words = patterns(Path(args.qemu_source) / "target/arm/tcg/a64.decode")
    if len(all_words) < 1000:
        raise SystemExit("incomplete upstream encoding input")
    with tcg.workspace() as tmp:
        elf = Path(tmp) / "probe"
        build(args.cc, elf, all_words)
        mask = subprocess.check_output([args.qemu, "-cpu", args.cpu, elf])
        if len(mask) != len(all_words):
            raise SystemExit("incomplete reference allocation results")
        actual = subprocess.check_output([args.emulator, "-cpu", args.cpu, elf])
        if len(actual) != len(mask):
            raise SystemExit("incomplete interpreter allocation results")
        rejected = {}
        missing = {}
        missing_count = 0
        for (word, name), ref, seen in zip(all_words.items(), mask, actual):
            if not ref and seen:
                rejected.setdefault(name, word)
            if ref and not seen:
                missing.setdefault(name, word)
                missing_count += 1
        if rejected:
            raise SystemExit("spurious instructions: " + ", ".join(
                f"{name}=0x{word:08x}" for name, word in rejected.items()))
        print(f"{len(all_words)} encodings checked, {sum(mask)} allocated by {args.cpu}", flush=True)
        if missing:
            message = f"{missing_count} missing encodings: " + ", ".join(
                f"{name}=0x{word:08x}" for name, word in missing.items())
            if not args.report_missing:
                raise SystemExit(message)
            print(message, flush=True)
        valid = [word for word, ref, seen in zip(all_words, mask, actual) if ref and seen]
    # Binutils mnemonic aliases do not cover every encoding. Check the raw
    # allocated words as well, including the FP status and upper register bits.
    # Process PAC keys and the IRG random tag differ per run. These words
    # take part in the allocation sweep; dedicated guests verify their results.
    def nondeterministic(word):
        return ((word & 0xffffc000) == 0xdac10000 or
                (word & 0xffe0fc00) in (0x9ac03000, 0x9ac01000))

    deterministic = [word for word in valid if not nondeterministic(word)]
    print(f"{len(valid) - len(deterministic)} key- or entropy-dependent encodings "
          "checked for allocation", flush=True)
    valid = deterministic
    total = 0
    for first in range(0, len(valid), 512):
        ops = [f".inst 0x{w:08x} // {all_words[w]}" for w in valid[first:first + 512]]
        total += compare(args, ops, MODES, cpu=args.cpu)
    print(f"{total} encoding-sweep register and status comparisons passed")


if __name__ == "__main__":
    main()
