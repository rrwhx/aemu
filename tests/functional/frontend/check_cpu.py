"""Compare the CPU catalog with guest-visible architectural and Linux ABI data."""
import re
import struct

from frontend_common import run


def x86_level_features(level, is32):
    features = set()
    if level >= 2:
        features.update(b"sse3 ssse3 sse4.1 sse4.2 popcnt".split())
        if not is32:
            features.update((b"cx16", b"lahf_lm"))
    if level >= 3:
        features.update(b"avx avx2 xsave bmi1 bmi2 f16c fma lzcnt movbe".split())
    if level >= 4:
        features.update(b"avx512f avx512dq avx512cd avx512bw avx512vl".split())
    return features


class CPUHelp:
    def __init__(self, output):
        models, sep, self.catalog = output.partition(b"\nBaseline extensions (")
        if not sep or b"\nExtensions:\n" not in self.catalog:
            raise SystemExit("CPU help omitted baseline or extension catalog")
        self.default = re.search(rb"^Default CPU: (.*)$", models, re.M)[1]
        baseline_name, extensions = self.catalog.splitlines()[0].split(b"):", 1)
        self.baseline = set(extensions.split())
        self.toggles = re.findall(rb"^  (\S+) \(\+/-\)$", self.catalog, re.M)
        models, _, notes = models.partition(b"\nLimitations:\n")
        limits = dict(re.findall(rb"^  (\[\d+\]) ((?:System|Security): .+)$", notes, re.M))
        if len(set(limits.values())) != len(limits):
            raise SystemExit("CPU help repeated a limitation")
        self.entries, self.extras, self.features = {}, {}, {}
        self.levels = {}
        for name, tags, detail in re.findall(rb"^  (\S+)([^\n]*)\n((?:    [^\n]+\n)+)", models, re.M):
            for tag in tags.split():
                if tag not in limits:
                    raise SystemExit(f"CPU help references an unknown limitation {tag!r}")
                detail += b"    " + limits[tag] + b"\n"
            self.entries[name] = tags, detail
            added = re.search(rb"^    Extra extensions: (.*)$", detail, re.M)
            if not added:
                raise SystemExit(f"CPU help omitted extensions for {name!r}")
            removed = re.search(rb"^    Disabled baseline extensions: (.*)$", detail, re.M)
            self.extras[name] = added[1].split()
            enabled = (self.baseline | set(self.extras[name])) - {b"none"}
            level = re.search(rb"^    ISA level: x86-64-v([1-4])(.*)$", detail, re.M)
            if level:
                self.levels[name] = int(level[1])
                is32 = baseline_name == b"i686"
                if level[2] != (b" (32-bit subset)" if is32 else b""):
                    raise SystemExit(f"{name!r}: invalid ISA level description")
                inherited = x86_level_features(self.levels[name], is32)
                if inherited.intersection(self.extras[name]):
                    raise SystemExit(f"{name!r}: repeated ISA level features")
                enabled |= inherited
            self.features[name] = enabled - (set(removed[1].split()) if removed else set())


def check_guest_cpu(arch, cmd, output, features):
    """Compare raw guest auxv and ID fields against the selected features."""
    data = run([*cmd, "@"], 0).stdout
    width = 4 if arch == "i386" else 8
    hwcap, hwcap2 = struct.unpack_from("<2I" if width == 4 else "<2Q", data)
    data = data[2 * width:]
    expected = re.search(rb"AT_HWCAP=0x(\w+) AT_HWCAP2=0x(\w+)", output)
    if not expected or (hwcap, hwcap2) != tuple(int(x, 16) for x in expected.groups()):
        raise SystemExit(f"{cmd}: monitor and guest auxv disagree")

    def bits(value, fields):
        for bit, name in fields.items():
            if bool(value & (1 << bit)) != (name.encode() in features):
                raise SystemExit(f"{cmd}: guest bit {bit} disagrees with {name}")

    if arch in ("i386", "x86_64"):
        base, version, seven, ext, xsave, tmul, avx10, aux, legacy = struct.iter_unpack("<4I", data)
        if hwcap != version[3] or (hwcap & 0x880000) != 0x880000:
            raise SystemExit(f"{cmd}: CPUID.1 EDX and AT_HWCAP disagree")
        if (any(seven) and base[0] < 7) or (any(ext) and seven[0] < 1):
            raise SystemExit(f"{cmd}: populated CPUID leaf is not discoverable")
        bits(version[2], {0: "sse3", 1: "pclmulqdq", 9: "ssse3", 12: "fma", 13: "cx16",
                          19: "sse4.1", 20: "sse4.2", 22: "movbe", 23: "popcnt", 25: "aes",
                          26: "xsave", 28: "avx", 29: "f16c", 30: "rdrand"})
        bits(legacy[2], {0: "lahf_lm", 5: "lzcnt"})
        bits(seven[1], {0: "fsgsbase", 3: "bmi1", 5: "avx2", 8: "bmi2", 14: "mpx", 16: "avx512f",
                        17: "avx512dq", 18: "rdseed", 19: "adx",
                        21: "avx512ifma", 23: "clflushopt", 24: "clwb",
                        28: "avx512cd", 29: "sha-ni", 30: "avx512bw", 31: "avx512vl"})
        bits(seven[2], {1: "avx512vbmi", 3: "pku", 5: "waitpkg", 6: "avx512vbmi2", 7: "shstk",
                        8: "gfni", 9: "vaes", 10: "vpclmulqdq", 11: "avx512vnni", 12: "avx512bitalg",
                        14: "avx512vpopcntdq", 22: "rdpid", 25: "cldemote", 27: "movdiri", 28: "movdir64b"})
        bits(seven[3], {5: "uintr", 8: "avx512vp2intersect", 14: "serialize", 20: "ibt",
                        22: "amx-bf16", 23: "avx512fp16", 24: "amx-tile", 25: "amx-int8"})
        bits(ext[0], {0: "sha512", 1: "sm3", 2: "sm4", 3: "rao-int", 4: "avx-vnni", 5: "avx512bf16",
                      7: "cmpccxadd", 21: "amx-fp16", 23: "avx-ifma", 31: "movrs"})
        bits(ext[2], {11: "ace"})
        bits(ext[3], {4: "avx-vnni-int8", 5: "avx-ne-convert", 8: "amx-complex", 10: "avx-vnni-int16",
                      15: "user-msr", 21: "apx"})
        bits(xsave[0], {0: "xsaveopt", 1: "xsavec", 2: "xgetbv1", 3: "xsaves"})
        bits(tmul[0], {4: "amx-fp8", 7: "amx-avx512", 8: "amx-movrs"})
        bits(aux[2], {1: "avx10-bmm", 3: "avx10-v2-aux"})
        bits(legacy[3], {27: "rdtscp"})
        if (avx10[1] & 255) != (b"avx10.1" in features) + (b"avx10.2" in features):
            raise SystemExit(f"{cmd}: AVX10 version mismatch")
    elif arch == "aarch64":
        pfr0, pfr1, isar0, smfr0 = struct.unpack("<4Q", data)
        bits(hwcap, {0: "fp", 1: "asimd", 3: "aes", 4: "pmull", 7: "crc32", 8: "lse", 22: "sve"})
        bits(hwcap, {42: "sme2p2", 43: "sme_sbitperm", 44: "sme_aes", 45: "sme_sfexpa",
                     46: "sme_stmop", 47: "sme_smop4"})
        bits(hwcap2, {23: "sme", 24: "sme_i16i64", 25: "sme_f64f64", 26: "sme_i8i32",
                      27: "sme_f16f32", 28: "sme_b16f32", 29: "sme_f32f32", 30: "sme_fa64",
                      37: "sme2", 38: "sme2p1", 39: "sme_i16i32", 40: "sme_bi32i32",
                      41: "sme_b16b16", 42: "sme_f16f16", 57: "sme_lutv2", 58: "sme_f8f16",
                      59: "sme_f8f32", 60: "sme_sf8fma", 61: "sme_sf8dp4", 62: "sme_sf8dp2"})
        bits(smfr0, {32: "sme_f32f32", 33: "sme_bi32i32", 34: "sme_b16f32", 35: "sme_f16f32",
                     42: "sme_f16f16", 43: "sme_b16b16", 48: "sme_f64f64", 63: "sme_fa64"})
        for shift, value, name in ((36, 15, b"sme_i8i32"), (44, 5, b"sme_i16i32"),
                                   (52, 15, b"sme_i16i64"), (56, 3, b"sme2p2")):
            if smfr0 >> shift & 15 != (value if name in features else 0):
                raise SystemExit(f"{cmd}: SMFR0 disagrees with {name}")
        bits(pfr0, {32: "sve"})
        bits(pfr1, {0: "bti", 25: "sme"})
        bits(hwcap, {30: "paca", 31: "pacg"})
        bits(hwcap2, {17: "bti"})
        if (b"pauth" in features) != (b"paca" in features and b"pacg" in features):
            raise SystemExit(f"{cmd}: PAuth and Linux key capabilities disagree")
        bits(isar0, {5: "pmull", 16: "crc32", 21: "lse"})
    elif arch == "loongarch64":
        prid, cfg = struct.unpack("<2Q", data)
        model = re.search(rb"model=(\S+)", output)[1]
        if prid != {b"la464": 0x0014c010, b"la664": 0x0014d000}[model]:
            raise SystemExit(f"{cmd}: unexpected CPUCFG.0 for {model!r}: {prid:#x}")
        bits(hwcap, {1: "lam", 2: "ual", 3: "fp", 4: "lsx", 5: "lasx", 6: "crc32"})
        bits(cfg, {0: "fp", 6: "lsx", 7: "lasx", 18: "lbt_x86", 19: "lbt_arm", 20: "lbt_mips",
                   24: "hptw", 25: "frecipe", 26: "div32", 27: "lam_bh", 28: "lamcas",
                   29: "llacq_screl", 30: "scq"})
    else:
        _, extensions = struct.unpack("<2Q", data)
        bits(hwcap, {ord(c) - ord("a"): c for c in "imafdcv"})
        # Linux IMA_EXT_0 bit order. The FD bit requires the floating-point
        # register file, as does the Linux Zfa bit when using Zfinx.
        fields = (
            "d c v zba zbb zbs zicboz zbc zbkb zbkc zbkx zknd zkne zknh zksed zksh "
            "zkt zvbb zvbc zvkb zvkg zvkned zvknha zvknhb zvksed zvksh zvkt zfh zfhmin "
            "zihintntl zvfh zvfhmin zfa ztso zacas zicond zihintpause zve32x zve32f zve64x "
            "zve64f zve64d zimop zca zcb zcd zcf zcmop zawrs supm zicntr zihpm zfbfmin "
            "zvfbfmin zvfbfwma zicbom zaamo zalrsc zabha zalasr zicbop zilsd zclsd zicfilp"
        ).split()
        assert len(fields) == 64
        if b"f" not in features:
            features = features - {b"zfa"}
        bits(extensions, dict(enumerate(fields)))
