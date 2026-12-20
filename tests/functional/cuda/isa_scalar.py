"""Small SM100 conversion and arithmetic checks using exact input bits."""
import struct


def scalar_probes():
    def word(value):
        return struct.pack("<I", value & 0xffffffff)

    # A positive and a negative overflow exercise different sign LUTs.
    lo, hi = -(1 << 31), (1 << 31) - 1
    for op, vectors in (
        ("add", ((hi, 1, hi), (lo, -1, lo), (lo, hi, -1))),
        ("sub", ((hi, -1, hi), (lo, 1, lo), (hi, hi, 0))),
        ("mad.hi", ((lo, lo, hi, hi), (lo, hi, lo, lo), (lo, hi, 3, 3 - (1 << 30)))),
    ):
        yield f"{op}.sat.s32", [32] * (len(vectors[0]) - 1), 32, [
            ([word(x) for x in args], word(expected)) for *args, expected in vectors]
    for kind in ("s16x2", "u16x2"):
        yield f"add.{kind}", [32, 32], 32, [
            ([word(0x1234ffff), word(0x43210001)], word(0x55550000))]
    for bits in (8, 16):
        for kind, minimum in (("s", -(1 << (bits - 1))), ("u", 0)):
            maximum = minimum + (1 << bits) - 1
            yield f"cvt.sat.{kind}{bits}.s32", [32], 32, [
                ([word(x)], word(min(maximum, max(minimum, x))))
                for x in (lo, -1, maximum, maximum + 1)]

    # Squaring 1 + 2^-23 gives just over 1 + 2^-22. Use opposite
    # signs so directed rounding differs within each pair.
    def pair(a, b):
        return struct.pack("<II", a, b)

    one, sign = 0x3f800000, 0x80000000
    for rd in ("rn", "rz", "rp", "rm"):
        for op in ("add", "sub", "mul", "fma"):
            if op == "mul":
                args = [pair(one + 1, one + 1), pair(one + 1, sign | (one + 1))]
                base = one + 2
            else:
                half_ulp = 0x33800000 | (sign if op == "sub" else 0)
                args = [pair(one, sign | one), pair(half_ulp, sign ^ half_ulp)]
                if op == "fma":
                    args.insert(1, pair(one, one))
                base = one
            result = pair(base + (rd == "rp"), sign | (base + (rd == "rm")))
            yield f"{op}.{rd}.ftz.f32x2", [64] * len(args), 64, [(args, result)]

    # Floating conversions pack A above B. ReLU and saturation apply
    # independently, including when only one component is stored.
    for fmt, maximum in (("f16", 0x7bff), ("bf16", 0x7f7f)):
        for rd in ("rn", "rz"):
            yield f"cvt.{rd}.relu.satfinite.{fmt}.f32", [32], 16, [
                ([word(value)], struct.pack("<H", expected))
                for value, expected in ((0xc0000000, 0), (0x7f800000, maximum), (0x7fc00000, 0x7fff))]
    for fmt, one, sign, width in (("e2m1", 2, 8, 4), ("e2m3", 8, 32, 8),
                                  ("e3m2", 12, 32, 8), ("e4m3", 56, 128, 8),
                                  ("e5m2", 60, 128, 8)):
        yield f"cvt.rn.relu.f16x2.{fmt}x2", [2 * width], 32, [
            ([(one << width | sign | one).to_bytes(width // 4, "little")], word(0x3c000000))]
    for rd in ("rn", "rz"):
        yield f"cvt.{rd}.satfinite.relu.tf32.f32", [32], 32, [
            ([word(value)], word(expected)) for value, expected in
            ((0x3f801000, 0x3f800000), (0x3f803000, 0x3f804000 if rd == "rn" else 0x3f802000),
             (0xff800000, 0), (0x7f800000, 0x7f7fe000))]
