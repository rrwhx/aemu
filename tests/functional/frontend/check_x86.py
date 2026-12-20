import os
import re
import shlex
import signal
import struct
import subprocess

from check_checkpoint import check_checkpoint_state, check_x86_checkpoint_ram
from frontend_common import ICOUNT_OPTIONS, HERE, ROOT, run


def check_x86_v4(user, kernel, cc, binutils, tmp):
    guest = tmp / "x86-v4-user"
    ext_guest = tmp / "x86-v4-ext-user"
    avx10_2_guest = tmp / "x86-avx10-2-user"
    image = tmp / "x86-v4-system"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]
    source = HERE / "x86-v4.S"
    subprocess.run([*link, "-o", guest, source], check=True)
    subprocess.run([*link, "-DTEST_EXTENSIONS", "-o", ext_guest, source], check=True)
    subprocess.run([*link, "-DTEST_EXTENSIONS", "-DTEST_AVX10_2", "-o", avx10_2_guest, source], check=True)
    subprocess.run([*link, "-DTEST_SYSTEM", "-DTEST_EXTENSIONS", "-DTEST_AVX10_2", "-Wl,-Ttext=0x101000",
                    "-o", image, source], check=True)
    run([user, "-cpu", "x86-64-v3", guest], 1)
    run([user, "-cpu", "x86-64-v4", guest], 0)
    run([user, "-cpu", "x86-64-v4", ext_guest], 1)
    avx10_max = "max,-apx,-amx-tile,-avx10-v2-aux,-pku"
    run([user, "-cpu", avx10_max + ",-avx10.2,-avx10-bmm", ext_guest], 0)
    run([user, "-cpu", avx10_max, avx10_2_guest], 0)
    run([user, "-cpu", avx10_max + ",-avx10-bmm", avx10_2_guest], 1)
    run([user, "-cpu", avx10_max + ",-avx10.1", avx10_2_guest], 1)
    run([user, "-cpu", avx10_max + ",-avx512bf16", avx10_2_guest], 1)

    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v4,+avx10.2,+avx10-bmm,+xsavec,+waitpkg",
            "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-v4-checkpoint", b"V")
    print("x86-64-v4 and AVX10: CPUID, XCR0, Linux signal state and system checkpoint passed")


def check_x86_amx(user, kernel, cc, binutils, tmp):
    guest = tmp / "x86-amx-user"
    image = tmp / "x86-amx-system"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-DTEST_AMX_FP",
            "-DTEST_AMX_AVX512"]
    source = HERE / "x86-amx.S"
    subprocess.run([*link, "-o", guest, source], check=True)
    subprocess.run([*link, "-DTEST_SYSTEM", "-Wl,-Ttext=0x101000", "-o", image, source], check=True)
    run([user, "-cpu", "max,-amx-tile", guest], 1)
    for feature in ("bf16", "fp16", "complex", "fp8", "movrs", "avx512"):
        run([user, "-cpu", f"max,-ace,-amx-{feature}", guest], 1)
    run([user, "-cpu", "max,-ace", guest], 0)
    model = "x86-64-v4,+xgetbv1,+amx-int8,+amx-bf16,+amx-fp16,+amx-complex,+amx-fp8,+amx-movrs,+amx-avx512"
    run([user, "-cpu", model, guest], 0)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", model, "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-amx-checkpoint", b"A")
    print("x86-64 AMX: CPUID, XFD, Linux permissions and signal state, and system checkpoint passed")

    ace_guest = tmp / "x86-ace-user"
    ace_image = tmp / "x86-ace-system"
    subprocess.run([*link, "-DTEST_ACE", "-o", ace_guest, source], check=True)
    subprocess.run([*link, "-DTEST_ACE", "-DTEST_SYSTEM", "-Wl,-Ttext=0x101000",
                    "-o", ace_image, source], check=True)
    for feature in ("ace", "avx10-v2-aux", "avx10.2"):
        run([user, "-cpu", f"max,-{feature}", ace_guest], 1)
    run([user, "-cpu", "max", ace_guest], 0)
    ace_model = model + ",+avx10.2,+avx10-v2-aux,+ace"
    run([user, "-cpu", ace_model, ace_guest], 0)
    ace_boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", ace_model, "-kernel", ace_image]
    check_checkpoint_state(kernel, ace_boot, ace_image, binutils, tmp / "x86-ace-checkpoint", b"A")
    print("x86-64 ACE: CPUID, shared XFD, Linux signal state and system checkpoint passed")


def check_x86_user_registers(user, kernel, cc, binutils, tmp):
    guest = tmp / "x86-user-registers-user"
    image = tmp / "x86-user-registers-system"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]
    source = HERE / "x86-user-registers.S"
    subprocess.run([*link, "-o", guest, source], check=True)
    subprocess.run([*link, "-DTEST_SYSTEM", "-Wl,-Ttext=0x101000", "-o", image, source], check=True)
    model = "x86-64-v1,+fsgsbase,+rdtscp,+rdpid"
    run([user, "-cpu", "max", guest], 0)
    run([user, "-cpu", model, guest], 0)
    for feature in ("fsgsbase", "rdtscp", "rdpid"):
        run([user, "-cpu", model + ",-" + feature, guest], 1)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", model, "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-user-registers-checkpoint", b"I")
    print("x86-64 user registers: FSGSBASE, RDPID and RDTSCP passed in both modes and after checkpoint")


def check_x86_pku(user, kernel, cc, binutils, tmp):
    guest = tmp / "x86-pku-user"
    image = tmp / "x86-pku-system"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]
    subprocess.run([*link, "-O2", "-fno-stack-protector", "-o", guest,
                    HERE / "x86-pku-user.c"], check=True)
    subprocess.run([*link, "-Wl,-Ttext=0x101000", "-o", image,
                    HERE / "x86-pku-system.S"], check=True)
    model = "x86-64-v4,+pku,+xsavec,+amx-tile"
    run([user, "-cpu", "max", guest], 0)
    run([user, "-cpu", model, guest], 0)
    run([user, "-cpu", "max,-pku", guest], 1)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", model, "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-pku-checkpoint", b"P")
    print("x86-64 PKU: access checks, signal frames, XSAVE and checkpoint restore passed")


def check_x86_user_msr(kernel, cc, binutils, tmp):
    image = tmp / "x86-user-msr"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-user-msr.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v1,+user-msr", "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-user-msr-checkpoint", b"M")
    print("x86-64 USER_MSR: CPL3, supervisor bitmap checks and checkpoint restore passed")


def check_x86_mpx(user, kernel, cc, binutils, tmp, arch):
    guest = tmp / f"{arch}-mpx-user"
    source = HERE / "x86-mpx.S"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]
    subprocess.run([*link, "-o", guest, source], check=True)
    model = "max,+mpx" if arch == "i386" else "x86-64-v3,+mpx"
    run([user, "-cpu", model, guest], 0)
    run([user, "-cpu", model.removesuffix(",+mpx"), guest], 1)
    if arch == "x86_64":
        image = tmp / "x86-mpx-system"
        subprocess.run([*link, "-DTEST_SYSTEM", "-Wl,-Ttext=0x101000", "-o", image, source], check=True)
        run([user, "-cpu", "max,+mpx", guest], 2, b"MPX requires disabling APX")
        run([user, "-cpu", "max,-apx,+mpx", guest], 0)
        boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", model, "-kernel", image]
        check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-mpx-checkpoint", b"B")
    print(f"{arch} MPX: bounds instructions, branch preservation and XSAVE passed")


def check_x86_uintr(kernel, cc, binutils, tmp):
    image = tmp / "x86-uintr"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-uintr.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v3,+uintr", "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-uintr-checkpoint", b"N")
    print("x86-64 UINTR: posted interrupts, UIF, XSAVES and pending checkpoint restore passed")


def check_x86_ibt(kernel, cc, binutils, tmp):
    image = tmp / "x86-ibt"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-ibt.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v3,+ibt", "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-ibt-checkpoint", b"E")
    print("x86-64 IBT: ENDBR, NOTRACK, legacy bitmap, XSAVES and checkpoint restore passed")


def check_x86_shstk(user, kernel, cc, binutils, tmp):
    guest = tmp / "x86-shstk-user"
    image = tmp / "x86-shstk-system"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none"]
    subprocess.run([*link, "-o", guest, HERE / "x86-shstk-user.S"], check=True)
    subprocess.run([*link, "-Wl,-Ttext=0x101000", "-o", image, HERE / "x86-shstk-system.S"], check=True)
    model = "x86-64-v3,+shstk"
    run([user, "-cpu", model, guest], 0)
    run([user, "-cpu", "x86-64-v3", guest], 1)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", model, "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-shstk-checkpoint", b"S")
    print("x86-64 shadow stacks: CET instructions, page permissions, signals and checkpoint restore passed")


def check_x86_cet_transfers(kernel, cc, tmp):
    image = tmp / "x86-cet-transfers"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-cet-transfers.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v3,+shstk", "-kernel", image]
    run(boot, 0, b"T", stdout=True)
    print("x86-64 CET: far calls, returns, IST and supervisor shadow stack tokens passed")


def check_x86_sysenter(kernel, cc, tmp):
    image = tmp / "x86-sysenter"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-sysenter.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image]
    run(boot, 0, b"Y", stdout=True)
    print("x86-64 SYSENTER/SYSEXIT: privilege changes and compatibility-mode returns passed")


def check_x86_scalar_extensions(kernel, cc, binutils, tmp):
    image = tmp / "x86-scalar-extensions"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-scalar-extensions.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image]
    model = "x86-64-v1,+cmpccxadd,+rdrand,+rdseed,+adx,+sha-ni,+clflushopt,+clwb"
    check_checkpoint_state(kernel, [*boot, "-cpu", model], image, binutils,
                               tmp / "x86-scalar-extensions-checkpoint", b"X")
    run([*boot, "-cpu", "x86-64-v1"], 0, b"D", stdout=True)
    print("x86-64 scalar extensions: CMPccXADD, RDRAND, RDSEED, ADX, SHA and cache operations passed")


def check_x86_apx(kernel, cc, binutils, tmp):
    image = tmp / "x86-apx"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-apx.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v3,+apx", "-kernel", image]
    check_checkpoint_state(kernel, boot, image, binutils, tmp / "x86-apx-checkpoint", b"A")
    print("x86-64 APX: REX2, EVEX, XSAVE, stack permissions and checkpoint restore passed")


# Signature, ISA level and CPUID brand in generation order.
INTEL_MODELS = {
    "Nocona": (0x0f41, 1, "Intel Xeon Processor (Nocona)"),
    "Penryn": (0x10673, 1, "Intel Core 2 Duo P9xxx (Penryn Class Core 2)"),
    "Nehalem": (0x106a3, 2, "Intel Core i7 9xx (Nehalem Class Core i7)"),
    "IvyBridge": (0x306a9, 2, "Intel Xeon E3-12xx v2 (Ivy Bridge)"),
    "Haswell": (0x306c4, 3, "Intel Core Processor (Haswell)"),
    "Skylake-Client": (0x506e3, 3, "Intel Core Processor (Skylake)"),
    "Skylake-Server": (0x50654, 4, "Intel Xeon Processor (Skylake)"),
    "DiamondRapids": (0x400f10, 4, "Intel Xeon Processor (DiamondRapids)"),
}


def check_x86_cpu_models(user, kernel, cc, prefix, tmp, arch):
    source = HERE / "x86-cpu-model.S"
    elf = tmp / f"{arch}-model"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none", "-o", elf]
    # CPUID record word, bit, first preset exposing it in this catalog.
    capabilities = [(1, 0, 0), (1, 9, 1), (1, 19, 1), (1, 20, 2), (1, 23, 2),
                    (1, 25, 3), (1, 28, 3), (1, 29, 3), (5, 27, 3), (6, 0, 3),
                    (1, 12, 4), (1, 22, 4), (2, 3, 4), (2, 5, 4), (2, 8, 4),
                    (2, 19, 5), (2, 23, 5), (6, 2, 5), (2, 16, 6), (2, 24, 6),
                    (3, 11, 7), (3, 8, 7), (4, 23, 7)]
    for user_mode in (True, False):
        subprocess.run([*link, *(["-DTEST_USER"] if user_mode else []), source], check=True)
        def select(model):
            cpu = ["-cpu", model] if model else []
            return [user, *cpu, elf] if user_mode else [
                kernel, "-m", "64M", *ICOUNT_OPTIONS, "-kernel", elf, *cpu]

        def cpuid(model):
            record = run(select(model), 0).stdout
            name = (model or "").split(",")[0] or "Haswell"
            brand = INTEL_MODELS[name][2] if name in INTEL_MODELS else f"AEMU Virtual CPU ({name})"
            if record[32:] != brand.encode("ascii").ljust(48, b"\0"):
                raise SystemExit(f"{arch} {model}: unexpected CPUID brand {record[32:]!r}")
            return record

        # The default and unnamed overrides must run the preset initializer.
        for implicit, named in ((None, "Haswell"), (",-aes", "Haswell,-aes")):
            if cpuid(implicit) != cpuid(named):
                raise SystemExit(f"{arch}: CPUID differs from explicit {named}")

        cpuid("max")
        if arch == "i386":
            cpuid("i686")
        else:
            for level in range(1, 5):
                cpuid(f"x86-64-v{level}")
            words = struct.unpack_from("<8I", cpuid("x86-64-v1,user-msr=on"))
            if words[7] < 7 or not words[4] & (1 << 29):
                raise SystemExit(f"{arch}: user-msr does not expose CPUID leaf 7")
        for generation, (model, (signature, _, _)) in enumerate(INTEL_MODELS.items()):
            command = select(model)
            record = cpuid(model)
            words = struct.unpack_from("<8I", record)
            if (words[0] != signature or
                    any(bool(words[word] & (1 << bit)) != (generation >= first)
                        for word, bit, first in capabilities) or
                    bool(words[4] & (1 << 24)) != (arch == "x86_64" and model == "DiamondRapids")):
                raise SystemExit(f"{arch} {model}: unexpected CPUID {words!r}")
            if user_mode:
                # Exercise each boundary in both directions. VEX.128 integer
                # instructions and 256-bit moves already work on Ivy Bridge.
                for arg, first in (("sse3", 0), ("shuffle", 1), ("multiply", 1),
                                   ("crc32c", 2), ("popcnt", 2), ("compare", 2),
                                   ("aes", 3), ("rdtscp", 3), ("avx", 3), ("f16c", 3),
                                   ("vex128", 3), ("move256", 3), ("fma", 4), ("bmi", 4),
                                   ("bmi2", 4), ("avx2", 4),
                                   ("wide", 4), ("broadcast", 4), ("adx", 5),
                                   ("xinuse", 5), ("avx512", 6), ("vnni", 7), ("half", 7)):
                    if generation in (first - 1, first):
                        absent = -signal.SIGSEGV if arg == "xinuse" else -signal.SIGILL
                        run([*command, arg], 0 if generation == first else absent)
                if model == "Haswell":
                    run([user, "-cpu", "Haswell,+xgetbv1", elf, "xinuse"], 0)
                elif model == "Skylake-Client":
                    run([user, "-cpu", "Skylake-Client,-xgetbv1", elf, "xinuse"], -signal.SIGSEGV)
            elif model in ("Penryn", "IvyBridge", "Skylake-Client", "DiamondRapids"):
                check_checkpoint_state(kernel, command, elf, prefix, tmp / f"{arch}-{model}-state", record)
    print(f"{arch}: CPUID signatures, brand strings, feature boundaries, instruction gates and restore passed")


def check_x86_replay(user, cc, tmp, arch, plugins):
    guest = tmp / f"{arch}-replay"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
                    "-o", guest, HERE / "x86-replay.S"], check=True)
    run([user, guest], 0)
    run([user, "-cpu", "i686" if arch == "i386" else "x86-64-v1", guest], 0)
    run([user, guest, "cross-page"], -signal.SIGSEGV)
    run([user, guest, "false", "cmov"], -signal.SIGSEGV)
    if plugins:
        trace = tmp / f"{arch}-replay.log"
        args = [user, "-plugin", f"{user.parent}/plugins/libtrace.so,{trace}", guest]
        run(args, 0)
        if " retired 6666666666662e0f1f8425ffffffff" not in trace.read_text():
            raise SystemExit(f"{arch}: plugin truncated 15-byte NOP")
        run([*args, "cross-page"], -signal.SIGSEGV)
        if not trace.read_text().splitlines()[-1].endswith(" trap b8"):
            raise SystemExit(f"{arch}: plugin reported unfetched immediate bytes")
    print(f"{arch}: instruction replay, self-modifying code and page boundaries passed")


def check_x86_compat_extensions(user, kernel, cc, tmp, arch):
    source = HERE / "x86-compat-extensions.S"
    image = tmp / "x86-compat-extensions"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-o", image]
    if arch == "i386":
        subprocess.run([*link, "-DTEST_USER", source], check=True)
        run([user, "-cpu", "max", image], 0)
        run([user, "-cpu", "max", image, "overflow"], -signal.SIGSEGV)
        subprocess.run([*link, "-Wl,-Ttext=0x101000", HERE / "x86-far-legacy.S"], check=True)
        run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image], 0, b"L", stdout=True)
        for flags in ([], ["-DTEST_VM86OLD"]):
            subprocess.run([*link, "-Wl,-Ttext=0x11000", *flags, HERE / "i386-vm86.S"], check=True)
            run([user, image], 0)
        print("i386: far transfers, call gates, VM86 interrupts and Linux vm86 passed")
    else:
        subprocess.run([*link, "-Wl,-Ttext=0x101000", source], check=True)
        boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "x86-64-v4,+avx10.2,+xsaveopt", "-kernel", image]
        run(boot, 0, b"V", stdout=True)
    print(f"{arch}: 32-bit AVX-512, AVX10.2, XSAVEOPT and INTO passed")


def check_x86_large_ram(kernel, cc, tmp, arch):
    image = tmp / f"{arch}-high-ram.elf"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x101000,--build-id=none",
                    "-o", image, HERE / "x86-high-ram.S"], check=True)
    for ram in (4, 8, 32):
        size = [] if ram == 4 else ["-m", f"{ram}G"]
        result = run([kernel, *size, "-kernel", image, "-append", str(ram), "-device", "virtio-rng-mmio"], 0)
        if result.stdout != b"K":
            raise SystemExit(f"{arch}: incorrect E820 map or high RAM at {ram} GiB: {result.stdout!r}")
    limit = 63 if arch == "i386" else 1023
    run([kernel, "-m", f"{limit + 1}G", "-kernel", image], 2, f"PC supports up to {limit} GiB".encode())


def check_x86_rmw_faults(build_dir, tmp, arch):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    library = (build_dir / f"libaemu-user-{arch}.so").resolve()
    test = tmp / f"{arch}-rmw-fault"
    subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-Iinclude", "-Itarget/i386",
                    f"-DTARGET_{arch.upper()}", "-DCONFIG_USER_ONLY=1",
                    HERE / "x86-rmw-fault.c", library, f"-Wl,-rpath,{library.parent}", "-o", test],
                   cwd=ROOT, check=True)
    run([test], 0)
    print(f"{arch}: memory faults preserve flags and SIMD replay rechecks XCR0")


def check_x86(user, kernel, cc, prefix, arch, tmp, args):
    check_x86_cpu_models(user, kernel, cc, prefix, tmp, arch)
    check_x86_replay(user, cc, tmp, arch, args.plugins)
    check_x86_checkpoint_ram(kernel, cc, tmp, arch)
    check_x86_large_ram(kernel, cc, tmp, arch)
    check_x86_mpx(user, kernel, cc, prefix, tmp, arch)
    check_x86_compat_extensions(user, kernel, cc, tmp, arch)
    if arch == "x86_64":
        check_x86_v4(user, kernel, cc, prefix, tmp)
        check_x86_amx(user, kernel, cc, prefix, tmp)
        check_x86_user_registers(user, kernel, cc, prefix, tmp)
        check_x86_pku(user, kernel, cc, prefix, tmp)
        check_x86_user_msr(kernel, cc, prefix, tmp)
        check_x86_uintr(kernel, cc, prefix, tmp)
        check_x86_ibt(kernel, cc, prefix, tmp)
        check_x86_shstk(user, kernel, cc, prefix, tmp)
        check_x86_cet_transfers(kernel, cc, tmp)
        check_x86_sysenter(kernel, cc, tmp)
        check_x86_scalar_extensions(kernel, cc, prefix, tmp)
        check_x86_apx(kernel, cc, prefix, tmp)
    if arch == "i386":
        irq_probe = tmp / "i386-irq"
        subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                        "-Wl,-Ttext=0x101000,--build-id=none",
                        "-o", irq_probe, HERE / "i386-irq.S"], check=True)
        result = run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "i686", "-kernel", irq_probe], 0)
        if result.stdout != b"K":
            raise SystemExit(f"pending i386 IRQ bypassed the STI shadow: {result.stdout!r}")
        symbols = subprocess.check_output(["nm", irq_probe])
        handler, = re.findall(rb"^([0-9a-f]+) t timer_irq$", symbols, re.MULTILINE)
        address = int(handler, 16)
        prefix = tmp / "i386-irq-state"
        result = run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", irq_probe, "-monitor", "stdio"],
                     0, data=f"\x01cb {address:#x}\nc\nckpt {prefix}\nc\n".encode())
        if not re.search(rb"\nBreakpoint \d+ at 0x0*%x\b" % address, result.stderr):
            raise SystemExit(f"IRQ handler entry bypassed the breakpoint: {result.stderr!r}")
        if result.stdout != b"K":
            raise SystemExit(f"could not resume after the IRQ breakpoint: {result.stdout!r}")
        directory, = tmp.glob("i386-irq-state_icount_*")
        snapshot = directory / "checkpoint.bin"
        saved = snapshot.read_bytes()
        uart = saved.index(struct.pack("<Q", len(b"ns16550a")) + b"ns16550a")
        pic = saved.index(struct.pack("<Q", len(b"i8259")) + b"i8259")
        uart_length = uart + 8 + len(b"ns16550a") + 4 * 8
        uart_end = uart_length + 8 + struct.unpack_from("<Q", saved, uart_length)[0]
        snapshot.write_bytes(saved[:pic] + saved[uart:uart_end] + saved[pic:uart]
                             + saved[uart_end:])
        run([kernel, "-restore", directory], 0, b"K", stdout=True)
        uart_base = uart + 16 + len(b"ns16550a")
        snapshot.write_bytes(saved[:uart_base] + struct.pack("<Q", 0x2f8)
                             + saved[uart_base + 8:])
        run([kernel, "-restore", directory], 1, b"cannot restore checkpoint")
