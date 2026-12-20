import re
import signal
import struct
import subprocess

from check_checkpoint import check_checkpoint_state, read_monitor_until
from check_riscv import check_riscv
from check_x86 import check_x86
from frontend_common import ICOUNT_OPTIONS, HERE, run


def check_aarch64_pauth(user, kernel, cc, binutils, tmp):
    elf, image = tmp / "pauth.elf", tmp / "pauth.Image"
    source = HERE / "aarch64-pauth.S"
    link = [*cc, "-nostdlib", "-no-pie", "-static", "-Wl,--build-id=none", "-o", elf]
    subprocess.run([*link, source], check=True)
    run([user, "-cpu", "neoverse-n2,pauth=off", elf], -signal.SIGILL)
    run([user, "-cpu", "neoverse-n2,-pauth,+pauth", elf], 0)
    subprocess.run([*link, "-DTEST_PAC_CONTROL", source], check=True)
    for model in ("max", "max-v8", "max-v9", "neoverse-v1", "cortex-a710", "neoverse-n2"):
        run([user, "-cpu", model, elf], 0)
    for flag in ("-DBAD_AUTH", "-DBAD_BRANCH"):
        subprocess.run([*link, flag, source], check=True)
        for model in ("max", "cortex-a710", "neoverse-n2"):
            run([user, "-cpu", model, elf], -signal.SIGILL)
        run([user, "-cpu", "neoverse-v1", elf], 1 if flag == "-DBAD_AUTH" else -signal.SIGSEGV)
    subprocess.run([*link, "-DSYSTEM", "-Wl,-Ttext=0x40080000", source], check=True)
    subprocess.run([binutils + "objcopy", "-O", "binary", "-j", ".text", elf, image], check=True)
    # QEMU virt -cpu max,pauth-qarma5=on, APGAKey=(23,17), data=29, modifier=37.
    expected = struct.pack("<Q", 0xeff5f08100000000) + b"K"
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "max", "-kernel", image]
    check_checkpoint_state(kernel, boot, elf, binutils, tmp / "arm-vector-pac-checkpoint", expected)
    subprocess.run([*link, "-Wl,-Ttext=0x40080000", HERE / "aarch64-mops.S"], check=True)
    subprocess.run([binutils + "objcopy", "-O", "binary", "-j", ".text", elf, image], check=True)
    if run(boot, 0).stdout != b"K":
        raise SystemExit("AArch64 memory copy, set or mismatch syndrome failed")
    subprocess.run([*link, HERE / "aarch64-gcs.S"], check=True)
    run([user, "-cpu", "max", elf], 0)
    subprocess.run([*link, HERE / "aarch64-mte.S"], check=True)
    run([user, "-cpu", "max", elf], 0)
    run([user, "-cpu", "cortex-a53", elf], -signal.SIGILL)
    for flags, status in (([], 0), (["-DWRONG_TYPE"], -signal.SIGILL)):
        subprocess.run([*link, "-march=armv8.5-a", *flags, HERE / "aarch64-bti.S"], check=True)
        run([user, "-cpu", "max", elf], status)
        run([user, "-cpu", "max-v9,bti=off", elf], 0)
    print("AArch64: PAC, MOPS, GCS calls and signal return, MTE instructions, BTI and streaming vector checkpoint passed")


def check_loongarch_fetch(user, kernel, cc, tmp, plugins):
    image = tmp / "misaligned-fetch"
    link = [*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x200000,--build-id=none",
            "-o", image, HERE / "loongarch64-fetch.S"]
    run([*link, "-DTEST_USER"], 0)
    run([user, image], -signal.SIGBUS)
    run(link, 0)
    boot = [kernel, "-kernel", image, "-m", "64M", "-monitor", "none"]
    run(boot, 0, b"K", stdout=True)
    if plugins:
        trace = tmp / "misaligned-fetch.log"
        run([*boot, "-plugin", f"{kernel.parent}/plugins/libtrace.so,{trace}"], 0, b"K", stdout=True)
        if not re.search(r"^end [0-9a-f]+ ([0-9a-f]+) trap *$\nbegin \1$", trace.read_text(), re.M):
            raise SystemExit("LoongArch: faulting fetch read bytes or missed the handler PC")


def check_loongarch_vector_access(user, kernel, cc, tmp, stat):
    elf = tmp / "lsx-count"
    run([*cc, "-mlsx", "-nostdlib", "-static", "-no-pie", "-o", elf,
         HERE / "loongarch64-lsx-count.S"], 0)
    result = run([user, "-cpu", "la464", elf], 0)
    run([user, "-cpu", "la464,-lsx", elf], -signal.SIGILL)
    if stat and not re.search(rb"COUNTER_INST_LSX:\s*10\b", result.stderr):
        raise SystemExit(f"expected 10 LSX instructions: {result.stderr!r}")

    image = tmp / "vector-access"
    run([*cc, "-mlasx", "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x200000,--build-id=none",
         "-o", image, HERE / "loongarch64-vector.S"], 0)
    for model in ("la464", "la664"):
        result = run([kernel, "-cpu", model, "-kernel", image, *ICOUNT_OPTIONS, "-m", "64M", "-monitor", "none"], 0)
        if result.stdout != b"K":
            raise SystemExit(f"{model}: unexpected vector access exception: {result.stdout!r}")
        for name in (b"LSX", b"LASX"):
            if stat and not re.search(rb"kern, COUNTER_INST_" + name + rb":\s*1\b", result.stderr):
                raise SystemExit(f"{model}: faulting vector instruction counted: {result.stderr!r}")


def check_aarch64_retirement(kernel, cc, binutils, tmp):
    # Compare the count at the faulting instruction and at the first vector
    # instruction. SVC, unlike a fault, completes before taking the exception.
    elf, image = tmp / "retire", tmp / "retire.Image"
    for insn, retired in (("udf #0", 0), ("ldxr x2, [x1]", 0), ("ldr x2, [x1]", 0), ("svc #0", 1)):
        run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x40080000,--build-id=none",
             f"-DPROBE={insn}", "-o", elf, HERE / "aarch64-retire.S"], 0)
        run([binutils + "objcopy", "-O", "binary", "-j", ".text", elf, image], 0)
        symbols = run([binutils + "nm", elf], 0).stdout.decode()
        pcs = [int(re.search(rf"^([0-9a-f]+) t {name}$", symbols, re.M)[1], 16)
               for name in ("probe", "handler")]
        with subprocess.Popen([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image, "-monitor", "stdio"],
                              stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, bufsize=0) as child:
            try:
                output = bytearray()
                for index, pc in enumerate(pcs):
                    command = "info status\n" if index else "\x01c"
                    child.stdin.write(f"{command}b {pc:#x}\nc\n".encode())
                    output.extend(read_monitor_until(child, f"\nBreakpoint {index} at {pc:#x}\n".encode()))
                output.extend(child.communicate(b"info status\nquit\n", timeout=5)[1])
            finally:
                if child.poll() is None:
                    child.kill()
        counts = [int(n) for n in re.findall(rb"paused pc=0x[0-9a-f]+ instructions=(\d+)", output)]
        if child.returncode or len(counts) != 2 or counts[1] - counts[0] != retired:
            raise SystemExit(f"AArch64 retirement for {insn}: {output!r}")


def check_aarch64_cpu_models(kernel, cc, binutils, tmp):
    elf = tmp / "aarch64-cpu-model.elf"
    image = tmp / "aarch64-cpu-model.Image"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x40080000,--build-id=none",
                    "-o", elf, HERE / "aarch64-cpu-model.S"], check=True)
    subprocess.run([binutils + "objcopy", "-O", "binary", "-j", ".text", elf, image], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image]
    # MIDR, CTR, CLIDR and CCSIDR (L2, L1D, L1I).
    models = {
        "cortex-a53": (0x410fd034, 0x84448004, 0x0a200023, 0x707fe07a, 0x700fe01a, 0x203fe002),
        "cortex-a55": (0x412fd050, 0x84448004, 0x82000023, 0x703fe07a, 0x700fe01a, 0x200fe01a),
        "cortex-a57": (0x411fd070, 0x8444c004, 0x0a200023, 0x70ffe07a, 0x700fe01a, 0x201fe012),
        "cortex-a72": (0x410fd083, 0x8444c004, 0x0a200023, 0x707fe07a, 0x700fe01a, 0x201fe012),
        "cortex-a76": (0x414fd0b1, 0x8444c004, 0x82000023, 0x707fe03a, 0x701fe01a, 0x201fe01a),
        "neoverse-n1": (0x414fd0c1, 0x8444c004, 0x82000023, 0x70ffe03a, 0x701fe01a, 0x201fe01a),
        "neoverse-v1": (0x411fd402, 0xb444c004, 0x82000023, 0x7ff0000003a, 0xff0000001a, 0xff0000001a),
        "cortex-a710": (0x412fd471, 0x49444c004, 0x1482000023, 0x3ff0000003a, 0xff0000001a, 0xff0000001a),
        "neoverse-n2": (0x410fd493, 0x4b444c004, 0x1482000023, 0x3ff0000003a, 0xff0000001a, 0xff0000001a),
        "max": (0x000f0510, 0x84448004, 0x0a200023, 0x707fe07a, 0x700fe01a, 0x203fe002),
    }
    models["max-v8"] = models["max-v9"] = models["max"]
    # SVE feature register and maximum VL in bytes.
    vectors = {
        "neoverse-v1": (0x100000100000, 32),
        "cortex-a710": (0x110100110021, 16),
        "neoverse-n2": (0x110100110021, 16),
        "max-v8": (0x110100000200000, 256),
        "max-v9": (0x110110102210033, 256),
        "max": (0x110110102210033, 256),
    }
    dtb = tmp / "aarch64-model.dtb"
    records = {}
    for model, (midr, ctr, clidr, l2, l1d, l1i) in models.items():
        output = run([*boot, "-cpu", model], 0).stdout
        records[model] = output
        regs = struct.unpack_from("<25Q", output)
        isar0, pfr0, isar1 = 0x11120, 0x11, 0
        zfr, vl = vectors.get(model, (0, 0))
        extensions = (0,) * 9
        if model in ("cortex-a55", "cortex-a76", "neoverse-n1", *vectors):
            isar0 |= (1 << 44) | (1 << 28) | (2 << 20)
            pfr0 |= 0x11 << 16
            isar1 = (1 << 20) | 1  # LRCPC, DC CVAP
            extensions = (5, 12, 12, 9, 21, 34, 0x4200, 16, 0x20000000)
        if vl:
            pfr0 |= (1 << 48) | (1 << 32)
            isar0 |= (0x111 << 32) | (1 << 48)
            isar0 = (isar0 & ~(15 << 12)) | (2 << 12)
            if model != "cortex-a710":
                isar0 |= 1 << 60
            isar0 |= (1 if model == "neoverse-v1" else 2) << 52
            if model.startswith("max"):
                isar1 = 0x11201101211052  # QARMA5, FPACCOMBINE and EBF16.
            elif model == "neoverse-v1":
                isar1 = 0x11000010211302
            else:
                isar1 = 0x10101110211502 | ((model == "neoverse-n2") << 48)
        expected = (midr, ctr, isar0, clidr, 2, l2, l1d, l1i, pfr0, isar1,
                    *extensions, zfr, 15 if vl else 0, vl,
                    75 if vl else 0, 256 if vl else 0, 0x21 if vl else 0)
        if regs != expected:
            differences = [(i, hex(got), hex(want)) for i, (got, want) in enumerate(zip(regs, expected)) if got != want]
            raise SystemExit(f"{model}: CPU register or instruction mismatch {differences}")
        dtb.write_bytes(output[8 * len(regs):])
        compatible = subprocess.check_output(["fdtget", dtb, "/cpus/cpu@0", "compatible"]).strip()
        expected_compatible = b"arm,armv8" if model.startswith("max") else f"arm,{model}".encode()
        if compatible != expected_compatible:
            raise SystemExit(f"{model}: unexpected CPU node {compatible!r}")
    if run(boot, 0).stdout != records["neoverse-n2"]:
        raise SystemExit("the AArch64 system default differs from neoverse-n2")
    for model, length in (("max-v8,sve-max-vq=3", 48), ("max-v9,sve-max-vq=4", 64),
                          ("neoverse-v1,sve-max-vq=1", 16)):
        output = run([*boot, "-cpu", model], 0).stdout
        if struct.unpack_from("<25Q", output)[21] != length:
            raise SystemExit(f"{model}: ZCR_EL1 exceeded the selected vector length")
        records[model] = output
    for model in ("max-v8", "max-v9"):
        limited = run([*boot, "-cpu", model + ",sve-max-vq=1"], 0).stdout
        regs = struct.unpack_from("<25Q", limited)
        if regs[19] & (15 << 56) or regs[21] != 16:
            raise SystemExit(f"{model}: a 128-bit-only CPU exposes F64MM")
    for model in ("neoverse-v1", "cortex-a710", "neoverse-n2"):
        disabled = struct.unpack_from("<25Q", run([*boot, "-cpu", model + ",-sve"], 0).stdout)
        if disabled[8] & (15 << 32) or any(disabled[19:22]):
            raise SystemExit(f"{model}: disabled SVE is still visible")
        if run([*boot, "-cpu", model + ",-sve,+sve"], 0).stdout != records[model]:
            raise SystemExit(f"{model}: re-enabling SVE changed its configuration")

    symbols = subprocess.check_output([binutils + "nm", elf])
    for saved_model in ("cortex-a72", "cortex-a76", "neoverse-n2", "max-v9,sve-max-vq=4"):
        label = b"read_vector" if saved_model.split(",")[0] in vectors else b"read_cpu"
        at_read, = re.findall(rb"^([0-9a-f]+) t " + label + rb"$", symbols, re.MULTILINE)
        address = int(at_read, 16)
        prefix = tmp / f"aarch64-{saved_model}-checkpoint"
        with subprocess.Popen([*boot, "-cpu", saved_model, "-monitor", "stdio"],
                              stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, bufsize=0) as child:
            try:
                child.stdin.write(f"\x01cb {address:#x}\nc\n".encode())
                read_monitor_until(child, f"\nBreakpoint 0 at {address:#x}\n".encode())
                _, log = child.communicate(f"ckpt {prefix}\nquit\n".encode(), timeout=5)
            finally:
                if child.poll() is None:
                    child.kill()
        if child.returncode or b"checkpoint saved" not in log:
            raise SystemExit(f"{saved_model}: AArch64 CPU checkpoint failed: {log!r}")
        checkpoint, = tmp.glob(f"{prefix.name}_icount_*")
        if run([kernel, "-restore", checkpoint], 0).stdout != records[saved_model]:
            raise SystemExit(f"{saved_model}: AArch64 checkpoint lost CPU model or cache selector")
    print("AArch64: CPU IDs, DTB, default model, max instructions and checkpoint passed")


def check_target(user, kernel, cc, prefix, arch, tmp, args):
    if arch == "loongarch64":
        check_loongarch_fetch(user, kernel, cc, tmp, args.plugins)
        check_loongarch_vector_access(user, kernel, cc, tmp, args.stat)
    elif arch in ("i386", "x86_64"):
        check_x86(user, kernel, cc, prefix, arch, tmp, args)
    elif arch == "riscv64":
        check_riscv(user, kernel, cc, prefix, tmp)
    elif arch == "aarch64":
        neon = tmp / "aarch64-neon"
        run([*cc, "-nostdlib", "-static", "-no-pie", "-o", neon, HERE / "aarch64-neon.S"], 0)
        run([user, neon], 0)
        check_aarch64_retirement(kernel, cc, prefix, tmp)
        check_aarch64_cpu_models(kernel, cc, prefix, tmp)
        check_aarch64_pauth(user, kernel, cc, prefix, tmp)
        timer = tmp / "aarch64-timer"
        image = tmp / "aarch64-timer.Image"
        subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
                        "-o", timer, HERE / "aarch64-timer.S"], check=True)
        subprocess.run([prefix + "objcopy", "-O", "binary", "-j", ".text", timer, image],
                       check=True)
        for clock in ((), ICOUNT_OPTIONS):
            result = run([kernel, *clock, "-m", "64M", "-kernel", image], 0)
            if result.stdout != b"K":
                raise SystemExit(f"AArch64 timer or GIC PPI regression: {result.stdout!r}")
