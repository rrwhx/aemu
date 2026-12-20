#!/usr/bin/env python3
"""Compare A64 integer, scalar FP and AdvSIMD results with QEMU's Armv8 CPU."""

import argparse
from regdump import MODES, compare


def scalar_fp_operations():
    ops = []
    for typ, size in (("s", 32), ("d", 64)):
        n, m, r, a = [typ + str(i) for i in (0, 1, 3, 2)]
        for op in "fmul fdiv fadd fsub fmax fmin fmaxnm fminnm fnmul".split():
            ops.append(f"{op} {r}, {n}, {m}")
        for op in "fmadd fmsub fnmadd fnmsub".split():
            ops.append(f"{op} {r}, {n}, {m}, {a}")
        for op in "fmov fabs fneg fsqrt frintn frintp frintm frintz frinta frintx frinti".split():
            ops.append(f"{op} {r}, {n}")
        for op in ("fcmp", "fcmpe"):
            for rhs in (m, "#0.0"):
                ops.append(f"{op} {n}, {rhs}")
        for op in ("fccmp", "fccmpe"):
            for cond in ("eq", "ne"):
                ops.append(f"{op} {n}, {m}, #5, {cond}")
        ops.extend([f"fcsel {r}, {n}, {m}, ne", f"fmov {r}, #-1.5"])
        for gpr, width in (("w", 32), ("x", 64)):
            for sign in ("s", "u"):
                for rounding in "npmaz":
                    ops.append(f"fcvt{rounding}{sign} {gpr}3, {n}")
                ops.append(f"{sign}cvtf {r}, {gpr}0")
                for scale in (1, width // 2, width):
                    ops.extend([f"fcvtz{sign} {gpr}3, {n}, #{scale}",
                                f"{sign}cvtf {r}, {gpr}0, #{scale}"])
            if size == width:
                ops.extend([f"fmov {r}, {gpr}0", f"fmov {gpr}3, {n}"])
    for dest in "hsd":
        for src in "hsd":
            if dest != src:
                ops.append(f"fcvt {dest}3, {src}0")
    return ops + ["fmov x3, v0.d[1]", "fmov v3.d[1], x0"]


def vector_operations():
    ops = []
    for bits, elem in ((8, "b"), (16, "h"), (32, "s"), (64, "d")):
        for length in (64, 128):
            lanes = length // bits
            if lanes == 1:
                continue
            shape = f"{lanes}{elem}"
            names = ("add sub sqadd uqadd sqsub uqsub cmgt cmhi cmge cmhs cmeq cmtst "
                     "sshl ushl srshl urshl sqshl uqshl sqrshl uqrshl addp").split()
            if bits < 64:
                names += ("shadd uhadd shsub uhsub srhadd urhadd smax umax smin umin "
                          "sabd uabd saba uaba mul mla mls smaxp umaxp sminp uminp").split()
            if bits in (16, 32):
                names += ["sqdmulh", "sqrdmulh"]
            if bits == 8:
                names += ["pmul"]
            ops.extend(f"{name} v3.{shape},v0.{shape},v1.{shape}" for name in names)
            unary = ["abs", "neg", "sqabs", "sqneg", "suqadd", "usqadd"]
            if bits < 64:
                unary.extend(["rev64", "cls", "clz"])
                for name in ("saddlp", "uaddlp", "sadalp", "uadalp"):
                    dest = f"{lanes // 2}" + {8: "h", 16: "s", 32: "d"}[bits]
                    ops.append(f"{name} v3.{dest},v0.{shape}")
                if bits != 32 or length == 128:
                    for name in ("smaxv", "umaxv", "sminv", "uminv", "addv"):
                        ops.append(f"{name} {elem}3,v0.{shape}")
                    le = {8: "h", 16: "s", 32: "d"}[bits]
                    for name in ("saddlv", "uaddlv"):
                        ops.append(f"{name} {le}3,v0.{shape}")
            if bits < 32:
                unary.append("rev32")
            if bits == 8:
                unary += ["rev16", "cnt", "rbit", "not"]
                for k in range(1, 5):
                    regs = ",".join(f"v{j}.16b" for j in range(k))
                    for name in ("tbl", "tbx"):
                        ops.append(f"{name} v3.{shape},{{{regs}}},v1.{shape}")
            ops += [f"{name} v3.{shape},v0.{shape}" for name in unary]
            ops += [f"{name} v3.{shape},v0.{shape},#0" for name in
                    ("cmgt", "cmge", "cmeq", "cmle", "cmlt")]
            for op in ("zip1", "zip2", "uzp1", "uzp2", "trn1", "trn2"):
                ops.append(f"{op} v3.{shape},v0.{shape},v1.{shape}")
            for shift in (1, bits // 2, bits):
                for op in "sshr ushr ssra usra srshr urshr srsra ursra sri".split():
                    ops.append(f"{op} v3.{shape},v0.{shape},#{shift}")
            for shift in (0, bits // 2, bits - 1):
                for op in ("sli", "shl", "sqshl", "uqshl", "sqshlu"):
                    ops.append(f"{op} v3.{shape},v0.{shape},#{shift}")
            ops += [f"dup v3.{shape},v0.{elem}[{lanes - 1}]",
                    f"dup v3.{shape},{'x' if bits == 64 else 'w'}0"]
        for idx in (0, 128 // bits - 1):
            gpr = "x" if bits == 64 else "w"
            ops += [f"umov {gpr}3,v0.{elem}[{idx}]", f"mov v3.{elem}[{idx}],{gpr}0",
                    f"mov v3.{elem}[{idx}],v0.{elem}[{idx}]",
                    f"mov {elem}3,v0.{elem}[{idx}]"]
            if bits < 64:
                ops.append(f"smov x3,v0.{elem}[{idx}]")
            if bits < 32:
                ops.append(f"smov w3,v0.{elem}[{idx}]")
        scalar = "sqadd uqadd sqsub uqsub sqshl uqshl sqrshl uqrshl".split()
        if bits in (16, 32):
            scalar += ["sqdmulh", "sqrdmulh"]
        if bits == 64:
            scalar += "add sub cmeq cmgt cmhi cmge cmhs cmtst sshl ushl srshl urshl".split()
        ops.extend(f"{name} {elem}3,{elem}0,{elem}1" for name in scalar)
        if bits == 64:
            continue
        long_elem = {8: "h", 16: "s", 32: "d"}[bits]
        long_shape = f"{64 // bits}{long_elem}"
        for upper in (False, True):
            suffix = "2" if upper else ""
            shape = f"{(128 if upper else 64) // bits}{elem}"
            names = ("saddl uaddl ssubl usubl sabal uabal sabdl uabdl smlal umlal "
                     "smlsl umlsl smull umull").split()
            if bits == 8:
                names += ["pmull"]
            else:
                names += ["sqdmlal", "sqdmlsl", "sqdmull"]
            ops.extend(f"{name}{suffix} v3.{long_shape},v0.{shape},v1.{shape}"
                       for name in names)
            ops.extend(f"{name}{suffix} v3.{long_shape},v0.{long_shape},v1.{shape}"
                       for name in ("saddw", "uaddw", "ssubw", "usubw"))
            ops.extend(f"{name}{suffix} v3.{shape},v0.{long_shape},v1.{long_shape}"
                       for name in ("addhn", "subhn", "raddhn", "rsubhn"))
            ops += [f"{name}{suffix} v3.{shape},v0.{long_shape}"
                    for name in ("xtn", "sqxtn", "uqxtn", "sqxtun")]
            ops.append(f"shll{suffix} v3.{long_shape},v0.{shape},#{bits}")
            for shift in (1, bits // 2, bits):
                for name in ("shrn", "rshrn", "sqshrn", "uqshrn", "sqrshrn",
                             "uqrshrn", "sqshrun", "sqrshrun"):
                    ops.append(f"{name}{suffix} v3.{shape},v0.{long_shape},#{shift}")
            for shift in (0, bits - 1):
                for name in ("sshll", "ushll"):
                    ops.append(f"{name}{suffix} v3.{long_shape},v0.{shape},#{shift}")
        if bits != 8:
            ops.extend(f"{name} {long_elem}3,{elem}0,{elem}1"
                       for name in ("sqdmlal", "sqdmlsl", "sqdmull"))
    return ops


def neon_fp_operations():
    ops = []
    for typ, lanes in (("s", 2), ("s", 4), ("d", 2)):
        shape = f"{lanes}{typ}"
        dst, n, m = [f"v{r}.{shape}" for r in (3, 0, 1)]
        binary = ("fadd fsub fmul fmulx fdiv fmla fmls fmax fmin fmaxnm fminnm "
                  "fcmeq fcmge fcmgt facge facgt fabd frecps frsqrts faddp fmaxp fminp "
                  "fmaxnmp fminnmp").split()
        ops.extend(f"{name} {dst},{n},{m}" for name in binary)
        unary = ("fabs fneg fsqrt frecpe frsqrte frintn frintp frintm frintz "
                 "frinta frintx frinti scvtf ucvtf fcvtas fcvtau fcvtms fcvtmu "
                 "fcvtns fcvtnu fcvtps fcvtpu fcvtzs fcvtzu").split()
        if typ == "s":
            unary += ["urecpe", "ursqrte"]
        ops.extend(f"{name} {dst},{n}" for name in unary)
        ops.extend(f"{name} {dst},{n},#0.0" for name in ("fcmeq", "fcmgt", "fcmge", "fcmle", "fcmlt"))
        for name in ("scvtf", "ucvtf", "fcvtzs", "fcvtzu"):
            for shift in (1, 32 if typ == "s" else 64):
                ops.append(f"{name} {dst},{n},#{shift}")
    for typ in "sd":
        ops.extend(f"{op} {typ}3,{typ}0,{typ}1" for op in
                   "fmulx fcmeq fcmgt fcmge facgt facge fabd frecps frsqrts".split())
        ops.extend(f"{op} {typ}3,{typ}0" for op in
                   "frecpx frecpe frsqrte scvtf ucvtf fcvtzs fcvtzu".split())
        ops.extend(f"{op} {typ}3,v0.2{typ}" for op in
                   "faddp fminp fmaxp fminnmp fmaxnmp".split())
    ops.extend(f"{op} s3,v0.4s" for op in "fminv fmaxv fminnmv fmaxnmv".split())
    for short, long, cnt in (("h", "s", 4), ("s", "d", 2)):
        for upper in (0, 1):
            src = f"{cnt << upper}{short}"
            dst = f"{cnt}{long}"
            suffix = "2" if upper else ""
            ops.extend([f"fcvtn{suffix} v3.{src},v0.{dst}",
                        f"fcvtl{suffix} v3.{dst},v0.{src}"])
            if short == "s":
                ops.append(f"fcvtxn{suffix} v3.{src},v0.{dst}")
    ops.append("fcvtxn s3,d0")
    return ops


def indexed_operations():
    ops = []
    for bits, elem in ((16, "h"), (32, "s"), (64, "d")):
        for index in range(128 // bits):
            rhs = f"v1.{elem}[{index}]"
            for length in (64, 128):
                count = length // bits
                if count != 1:
                    shape = f"{count}{elem}"
                    names = []
                    if bits < 64:
                        names += ["mul", "mla", "mls", "sqdmulh", "sqrdmulh"]
                    if bits >= 32:
                        names += ["fmul", "fmulx", "fmla", "fmls"]
                    ops.extend(f"{name} v3.{shape},v0.{shape},{rhs}" for name in names)
                if bits < 64:
                    le = "s" if bits == 16 else "d"
                    dest = f"{64 // bits}{le}"
                    shape = f"{count}{elem}"
                    suffix = "2" if length == 128 else ""
                    ops.extend(f"{name}{suffix} v3.{dest},v0.{shape},{rhs}"
                               for name in ("smull", "umull", "smlal", "umlal", "smlsl", "umlsl",
                                            "sqdmull", "sqdmlal", "sqdmlsl"))
            if bits >= 32:
                ops.extend(f"{name} {elem}3,{elem}0,{rhs}"
                           for name in ("fmul", "fmulx", "fmla", "fmls"))
            if bits < 64:
                le = "s" if bits == 16 else "d"
                ops.extend(f"{name} {le}3,{elem}0,{rhs}"
                           for name in ("sqdmull", "sqdmlal", "sqdmlsl"))
                ops.extend(f"{name} {elem}3,{elem}0,{rhs}" for name in ("sqdmulh", "sqrdmulh"))
    return ops


def integer_operations():
    ops = []
    for gpr, bits in (("w", 32), ("x", 64)):
        d, n, m = [f"{gpr}{r}" for r in (3, 0, 5)]
        for op in ("add", "adds", "sub", "subs"):
            ops.extend(f"{op} {d},{n},#{x}{shift}" for x in (0, 1, 4095)
                       for shift in ("", ",lsl #12"))
            for ext in ("uxtb", "sxtb", "uxth", "sxth", "uxtw", "sxtw", "uxtx", "sxtx"):
                src = m if ext.endswith("x") else "w5"
                if bits == 32 and ext.endswith("x"):
                    continue
                ops.extend(f"{op} {d},{n},{src},{ext} #{s}" for s in (0, 1, 4))
        for op in ("and", "ands", "bic", "bics", "orr", "orn", "eor", "eon",
                   "add", "adds", "sub", "subs"):
            shifts = ["lsl", "lsr", "asr"]
            if op[0] not in "as" or op.startswith("and"):
                shifts.append("ror")
            ops.extend(f"{op} {d},{n},{m},{s} #{amt}" for s in shifts
                       for amt in (0, 1, bits // 2, bits - 1))
        for op in ("ands", "and", "orr", "eor"):
            repeated = 0xff00ff00ff00ff00 & ((1 << bits) - 1)
            for mask in (1, repeated, 0x1fe, (1 << (bits - 1)) + 1):
                ops.append(f"{op} {d},{n},#{mask}")
        for op in ("sbfm", "ubfm", "bfm"):
            ops.extend(f"{op} {d},{n},#{lo},#{hi}" for lo in (0, 1, bits // 2, bits - 1)
                       for hi in (0, 1, bits // 2, bits - 1))
        for op in ("movk", "movn", "movz"):
            ops.extend(f"{op} {d},#0x80ab,lsl #{s}" for s in range(0, bits, 16))
        ops.extend(f"extr {d},{n},{m},#{shift}" for shift in (0, 1, bits - 1))
        for op in ("rbit", "rev", "rev16", "clz", "cls"):
            ops.append(f"{op} {d},{n}")
        if bits == 64:
            ops.append("rev32 x3,x0")
        for op in ("udiv", "sdiv", "lslv", "lsrv", "asrv", "rorv",
                   "adc", "adcs", "sbc", "sbcs"):
            ops.append(f"{op} {d},{n},{m}")
        for op in ("madd", "msub"):
            ops.append(f"{op} {d},{n},{m},{gpr}4")
        conds = "eq ne cs cc mi pl vs vc hi ls ge lt gt le al nv".split()
        for cond in conds:
            for op in ("csel", "csinc", "csinv", "csneg"):
                ops.append(f"{op} {d},{n},{m},{cond}")
            for op in ("ccmp", "ccmn"):
                ops.extend(f"{op} {n},{rhs},#13,{cond}" for rhs in (m, "#31"))
    ops.extend(f"{op} x3,x0,x5" for op in ("smulh", "umulh"))
    ops.extend(f"{op} x3,w0,w5,x4" for op in ("smaddl", "umaddl", "smsubl", "umsubl"))
    return ops


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("emulator")
    p.add_argument("--qemu", default="qemu-aarch64")
    p.add_argument("--cc")
    suites = {"scalar-fp": scalar_fp_operations, "neon": vector_operations,
              "neon-fp": neon_fp_operations, "indexed": indexed_operations,
              "integer": integer_operations}
    p.add_argument("--suite", choices=suites, default="scalar-fp")
    opts = p.parse_args()
    ops = suites[opts.suite]()
    modes = [0] if opts.suite in ("integer", "neon") else MODES
    count = compare(opts, ops, modes)
    print(f"{len(ops)} {opts.suite} forms, {count} register and status comparisons passed")


if __name__ == "__main__":
    main()
