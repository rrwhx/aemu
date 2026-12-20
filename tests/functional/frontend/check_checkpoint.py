import ctypes
import os
import re
import select
import shlex
import struct
import subprocess
import time

from frontend_common import ICOUNT_OPTIONS, HERE, ROOT, guest_toolchain, run


def check_checkpoint_cpu(kernel, arch, image, tmp):
    # A different preset at the same ISA level is still a different CPU.
    saved, equivalent, changed, other = {
        "i386": ("IvyBridge,-aes", "IvyBridge,aes=off", "IvyBridge", "Nehalem"),
        # Mix bits from CPUID.1, CPUID.7.1 and CPUID.D.1. The mismatch
        # differs only in XGETBV1, despite sharing a model and ISA.
        "x86_64": ("Haswell,-aes,+avx-vnni-int8,+xgetbv1",
                   "Haswell,xgetbv1=on,avx-vnni-int8=on,aes=off",
                   "Haswell,-aes,+avx-vnni-int8", "Skylake-Client"),
        "aarch64": ("max-v9,-pauth,-bti,sve-max-vq=4,sme-max-vq=2",
                    "max-v9,bti=off,pauth=off,sme-max-vq=2,sve-max-vq=4",
                    "max-v9,-pauth,-bti,sme-max-vq=2", "max"),
        "loongarch64": ("la664,-lsx", "la664,lsx=off", "la664", "la464"),
        "riscv64": ("rva23u64,vlen=512", "rva23u64,vlen=512", "rva23u64,vlen=128", "rv64gc"),
    }[arch]
    prefix = tmp / f"{arch}-cpu-options"
    info = b"\x01cinfo cpu\n"
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", saved, "-kernel", image]
    first = run(boot, 0, b"checkpoint saved",
                data=info + f"ckpt {prefix}\nquit\n".encode()).stderr
    directory, = tmp.glob(prefix.name + "_icount_*")
    restore = [kernel, "-restore", directory]

    def identity(output):
        return re.findall(rb"model=\S+|CPUID\.1:EAX=\S+|(?:Features:|ISA level:)[^\r\n]*", output)

    if b"model=" + saved.split(",")[0].encode() + b" " not in first:
        raise SystemExit(f"{arch}: missing saved CPU model")
    for opts in ([], ["-cpu", equivalent]):
        after = run([*restore, *opts], 0, data=info + b"quit\n").stderr
        if identity(after) != identity(first):
            raise SystemExit(f"{arch}: changed CPU after restore: {identity(after)!r}")
    for mismatch in (changed, other):
        run([*restore, "-cpu", mismatch], 1, b"checkpoint CPU does not match")
    # A mismatch in a single extension must be found before reading RAM.
    # The file contains the complete configuration but no complete RAM section.
    partial = tmp / f"{arch}-config-only"
    partial.mkdir()
    with (directory / "checkpoint.bin").open("rb") as src:
        (partial / "checkpoint.bin").write_bytes(src.read(4096))
    run([kernel, "-restore", partial, "-cpu", changed], 1, b"checkpoint CPU does not match")
    run([kernel, "-restore", partial, "-cpu", equivalent], 1, b"cannot restore checkpoint")
    if arch == "aarch64":
        for mismatch in ("max-v9,-bti,sve-max-vq=4,sme-max-vq=2",
                         "max-v9,-pauth,sve-max-vq=4,sme-max-vq=2",
                         "max-v9,-pauth,-bti,sve-max-vq=4",
                         "max,-pauth,-bti,sve-max-vq=4,sme-max-vq=2"):
            run([*restore, "-cpu", mismatch], 1, b"checkpoint CPU does not match")
    if arch == "riscv64":
        # Switching from host time would expose Zkt/Zvkt to this CPU.
        boot = [kernel, "-m", "64M", "-cpu", saved, "-kernel", image]
        host = tmp / "host-clock"
        run(boot, 0, b"checkpoint saved", data=info + f"ckpt {host}\nquit\n".encode())
        directory, = tmp.glob(host.name + "_icount_*")
        run([kernel, "-restore", directory, "-icount", "0"], 1, b"checkpoint CPU")
    print(f"{arch}: checkpoint preserves CPU identity and rejects mismatched options")


def write_loongarch_image(path, entry, segments):
    ident = b"\x7fELF\x02\x01\x01" + bytes(9)
    image = bytearray(struct.pack("<16sHHIQQQIHHHHHH", ident, 2, 258, 1, entry,
                                  64, 0, 0, 64, 56, len(segments), 0, 0, 0))
    for index, (addr, data) in enumerate(segments, 1):
        image.extend(struct.pack("<IIQQQQQQ", 1, 7, index * 0x1000, addr, addr,
                                 len(data), len(data), 0x1000))
    for index, (_, data) in enumerate(segments, 1):
        image.extend(bytes(index * 0x1000 - len(image)))
        image.extend(data)
    path.write_bytes(image)


def read_monitor_until(child, marker):
    output = bytearray()
    deadline = time.monotonic() + 5
    while marker not in output:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([child.stderr], [], [], remaining)[0]:
            raise SystemExit(f"monitor timed out waiting for {marker!r}: {output!r}")
        data = os.read(child.stderr.fileno(), 4096)
        if not data:
            raise SystemExit(f"monitor exited before {marker!r}: {output!r}")
        output.extend(data)
    return output


def check_loongarch_checkpoint(kernel, tmp):
    # Install a 4 KiB STLB entry and arm a timer to wake the CPU between LL and SC.
    entry = 0x200000
    code = struct.pack("<20I", 0x02c0300e, 0x0400782e, 0x1418000e, 0x0400402e,
                       0x1400800e, 0x0400442e,
                       0x1400800e, 0x03804dce, 0x0400482e, 0x06483000,
                       0x03a0000e, 0x0400102e, 0x03be840e, 0x0401042e,
                       0x1400420c, 0x2200018d, 0x06488000,
                       0x02c0a804, 0x23000184, 0x50000000)
    sentinel = struct.pack("<Q", 0x1122334455667788)
    for size, addr in (("64M", 0x1c000000), ("5G", 0x180001000)):
        image = tmp / f"checkpoint-{size}.elf"
        write_loongarch_image(image, entry, [(entry, code), (addr, sentinel)])
        prefix = tmp / f"checkpoint-{size}"
        commands = f"\x01cinfo tlb\nckpt {prefix}\nckpt {prefix}\nquit\n".encode()
        saved = run([kernel, *ICOUNT_OPTIONS, "-m", size, "-monitor", "stdio", "-kernel", image],
                    0, b"TLB(64-bit arch) idx=0:", data=commands)
        if saved.stderr.count(b"checkpoint saved at instruction 17") != 2:
            raise SystemExit(f"checkpoint replacement failed: {saved.stderr!r}")
        directory = tmp / f"checkpoint-{size}_icount_17"
        command = [kernel, "-monitor", "stdio", "-restore", directory]
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, bufsize=0) as child:
            try:
                child.stdin.write(b"\x01cinfo tlb\nsi 2\n")
                output = read_monitor_until(child, b"pc=0x20004c")
                _, tail = child.communicate(f"xp /1xg 0x210000\nxp /1xg {addr:#x}\nquit\n".encode(),
                                            timeout=5)
            finally:
                if child.poll() is None:
                    child.kill()
        if b"STLBPS.PS=0xc" not in output or b"TLB(" in output:
            raise SystemExit(f"checkpoint did not resume with an empty TLB: {output!r}")
        if child.returncode or b"0x0000000000210000  0x000000000000002a" not in tail:
            raise SystemExit(f"checkpoint lost the LL/SC reservation: {tail!r}")
        if f"0x{addr:016x}  0x1122334455667788".encode() not in tail:
            raise SystemExit(f"checkpoint lost mapped memory at {addr:#x}: {tail!r}")
        run([kernel, "-m", "128M", "-restore", directory], 1, b"does not match -m")
        run([kernel, "-kernel", directory], 1)
    print("LoongArch: checkpoint save, replacement, RAM sizing, LL/SC and cold TLB resume passed")


def check_loongarch_checkpoint_uart(kernel, tmp):
    _, cc = guest_toolchain("loongarch64")
    image = tmp / "checkpoint-uart.elf"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x200000,--build-id=none",
                    "-o", image, HERE / "loongarch-checkpoint-uart.S"], check=True)
    prefix = tmp / "checkpoint-uart"
    commands = f"\x01cckpt {prefix}\nquit\n".encode()
    run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-cpu", "la664", "-w",
         "-monitor", "stdio", "-kernel", image],
        0, b"checkpoint saved at instruction", data=commands)
    directory, = tmp.glob("checkpoint-uart_icount_*")
    run([kernel, f"--restore={directory}"], 0, b"OK", stdout=True)
    run([kernel, "-restore", directory, *ICOUNT_OPTIONS, "-m", "64M"], 0, b"OK", stdout=True)

    snapshot = directory / "checkpoint.bin"
    saved = snapshot.read_bytes()
    # The saved clock starts with shift=3,sleep=off. Each explicit option
    # changes only its own setting. The order of -restore and -icount is free.
    for options, shift, sleep in (([], 3, "off"), (["-icount", "0"], 0, "off"),
                                  (["-icount", "sleep=on"], 3, "on"),
                                  (["-icount", "shift=8,sleep=on"], 8, "on")):
        run([kernel, *options, "-restore", directory, "-monitor", "stdio"], 0,
            f"icount shift={shift} sleep={sleep}".encode(), data=b"\x01cinfo timers\nquit\n")
    # Host-paced headers have no shift to inherit. Switching to an explicit
    # rate keeps the saved epoch and gives the normal sleep default.
    snapshot.write_bytes(saved[:24] + bytes(24) + saved[48:])
    run([kernel, "-restore", directory, "-icount", "sleep=off"], 1, b"requires a shift")
    run([kernel, "-restore", directory, "-icount", "1", "-monitor", "stdio"], 0,
        b"icount shift=1 sleep=on", data=b"\x01cinfo timers\nquit\n")
    for offset, value in ((24, 2), (32, 11), (40, 2)):
        snapshot.write_bytes(saved[:offset] + struct.pack("<Q", value) + saved[offset + 8:])
        run([kernel, "-restore", directory], 1, b"cannot read checkpoint")
    snapshot.write_bytes(saved[:-1])
    run([kernel, "-restore", directory], 1, b"cannot restore checkpoint")
    snapshot.write_bytes(saved)
    print("LoongArch: UART registers, receive FIFO, IRQs and performance CSRs restored")


def check_reference_modes(library, tmp):
    class DiffConfig(ctypes.Structure):
        _fields_ = [
            ("ram_size", ctypes.c_uint64), ("prog_type", ctypes.c_int),
            ("elf_path", ctypes.c_char_p), ("ckpt_dir", ctypes.c_char_p),
            ("cpu_option", ctypes.c_char_p), ("has_debugcon", ctypes.c_uint8),
            ("debugcon_base_addr", ctypes.c_uint64),
        ]

    ref = ctypes.CDLL(str(library))
    reg = ctypes.c_uint64
    ref.difftest_init_mode.argtypes = [ctypes.c_size_t, ctypes.c_int]
    ref.difftest_config_init_mode.argtypes = [ctypes.POINTER(DiffConfig), ctypes.c_int]
    ref.difftest_try_config_init_mode.argtypes = [ctypes.POINTER(DiffConfig), ctypes.c_int]
    ref.difftest_try_config_init_mode.restype = ctypes.c_bool
    ref.difftest_memcpy.argtypes = [reg, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_bool]
    ref.difftest_pccpy.argtypes = [ctypes.POINTER(reg), ctypes.c_bool]
    ref.difftest_gprcpy.argtypes = [ctypes.POINTER(reg), ctypes.c_bool]
    ref.difftest_gprcpy_idx.argtypes = [ctypes.c_int, ctypes.POINTER(reg), ctypes.c_bool]
    ref.difftest_csrcpy_idx.argtypes = [ctypes.c_int, ctypes.POINTER(reg), reg, ctypes.c_bool]
    ref.difftest_exec.argtypes = [reg]

    # addi.d $r4,$r0,42 / addi.d $r5,$r4,1 / rdtime.d $r8,$r9
    code = struct.pack("<III", 0x02c0a804, 0x02c00485, 0x00006928)
    # addi.d $r4,$r0,17 / csrwr $r4,TCFG / 16 nops
    code += struct.pack("<II", 0x02c04404, 0x04010424) + struct.pack("<I", 0x03400000) * 16
    sentinel = reg(123456789)
    entry = 0x1000
    image = tmp / "reference.elf"
    write_loongarch_image(image, entry, [(entry, code)])
    config = DiffConfig(ram_size=1, elf_path=os.fsencode(image))

    def read_gpr(index):
        value = reg()
        ref.difftest_gprcpy_idx(index, ctypes.byref(value), True)
        return value.value

    for mode, from_elf in ((0, False), (1, False), (0, True), (1, True), (0, False)):
        if from_elf:
            ref.difftest_config_init_mode(ctypes.byref(config), mode)
        else:
            ref.difftest_init_mode(2 * 1024 * 1024, mode)
            pc = reg(entry)
            ref.difftest_memcpy(pc.value, code, len(code), False)
            ref.difftest_pccpy(ctypes.byref(pc), False)
        regs = (reg * 32)()
        ref.difftest_gprcpy(regs, True)
        regs[0] = regs[4] = sentinel.value
        ref.difftest_gprcpy(regs, False)
        ref.difftest_gprcpy(regs, True)
        if regs[0] != 0:
            raise SystemExit("reference bulk register import modified r0")
        for index in (8, 9):
            ref.difftest_gprcpy_idx(index, ctypes.byref(sentinel), False)
        ref.difftest_exec(0)
        if read_gpr(4) != sentinel.value:
            raise SystemExit("reference executed an instruction with a zero budget")
        ref.difftest_exec(2)
        if (read_gpr(4), read_gpr(5), read_gpr(8)) != (42, 43, sentinel.value):
            raise SystemExit("reference executed the wrong number of instructions")
        ref.difftest_exec(1)
        expected = (2, 0) if mode else (sentinel.value, sentinel.value)
        if (read_gpr(8), read_gpr(9)) != expected:
            raise SystemExit(f"reference selected the wrong timer behavior for mode {mode}")
        pending = reg()
        ref.difftest_exec(17)
        ref.difftest_csrcpy_idx(5, ctypes.byref(pending), (1 << 64) - 1, True)
        if pending.value & (1 << 11):
            raise SystemExit("reference raised the timer interrupt before its deadline")
        ref.difftest_exec(1)
        ref.difftest_csrcpy_idx(5, ctypes.byref(pending), (1 << 64) - 1, True)
        if bool(pending.value & (1 << 11)) != bool(mode):
            raise SystemExit(f"reference handled timer expiry incorrectly for mode {mode}")
    refill_entries = {0x8c: 0x12045, 0x8d: 0x67010}

    def check_refill_entries():
        for index, expected in refill_entries.items():
            value = reg()
            ref.difftest_csrcpy_idx(index, ctypes.byref(value), (1 << 64) - 1, True)
            if value.value != expected:
                raise SystemExit(f"checkpoint restored CSR {index:#x} as {value.value:#x}")

    native_dir = tmp / "native-checkpoint"
    native_dir.mkdir()
    uart_directory, = tmp.glob("checkpoint-uart_icount_*")
    snapshot_data = (uart_directory / "checkpoint.bin").read_bytes()
    snapshot = native_dir / "checkpoint.bin"
    snapshot.write_bytes(snapshot_data)
    native = DiffConfig(prog_type=1, ckpt_dir=os.fsencode(native_dir))
    for mode in (0, 1):
        if not ref.difftest_try_config_init_mode(ctypes.byref(native), mode):
            raise SystemExit(f"valid native checkpoint was rejected in mode {mode}")
        check_refill_entries()
    for model in (b"la464", b"la664,-lsx"):
        native.cpu_option = model
        if ref.difftest_try_config_init_mode(ctypes.byref(native), 1):
            raise SystemExit(f"reference accepted mismatched CPU {model!r}")
        check_refill_entries()
    native.cpu_option = None
    wrong_arch = snapshot_data[:8] + struct.pack("<Q", 243) + snapshot_data[16:]
    old_version = b"AEMUCP15" + snapshot_data[8:]
    for damaged in (snapshot_data[:40], snapshot_data[:-1], snapshot_data + b"x", wrong_arch, old_version):
        snapshot.write_bytes(damaged)
        if ref.difftest_try_config_init_mode(ctypes.byref(native), 1):
            raise SystemExit("incompatible or damaged checkpoint was accepted")
        check_refill_entries()
    ref.difftest_destroy()
    ref.difftest_destroy()
    print("LoongArch reference: execution modes and checkpoint restore checks passed")

    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "loongarch-tlb"
    subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-Itarget/loongarch", "-DTARGET_LOONGARCH64", "-DCONFIG_DIFF",
                    HERE / "loongarch-tlb.c",
                    library, f"-Wl,-rpath,{library.parent}", "-o", test],
                   cwd=ROOT, check=True)
    run([test], 0)
    print("LoongArch: checked page-table reads and per-CPU TLB replacement passed")


def check_x86_checkpoint_ram(kernel, cc, tmp, arch):
    image = tmp / f"{arch}-checkpoint-ram.elf"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                    "-Wl,-Ttext=0x101000,--build-id=none", "-o", image,
                    HERE / "x86-checkpoint-ram.S"], check=True)
    prefix = tmp / f"{arch}-checkpoint-ram"
    examine = b"\x01cxp /1xg 0xe0000\n"
    zero = b"0x00000000000e0000  0x0000000000000000"
    run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", image],
        0, zero, data=examine + f"ckpt {prefix}\nquit\n".encode())
    directory, = tmp.glob(f"{prefix.name}_icount_*")
    restored = run([kernel, "-restore", directory], 0, zero,
                   data=b"\x01cxp \x01h\x01\x01/1xg 0xe0000\n\x01xunreachable-command\n")
    if b"Ctrl+A x  exit AEMU" not in restored.stderr or b"Unknown command" in restored.stderr:
        raise SystemExit(f"{arch}: monitor shortcut handling failed: {restored.stderr!r}")


def check_checkpoint_state(kernel, boot, image, binutils, prefix, marker):
    if run(boot, 0).stdout != marker:
        raise SystemExit(f"{image.name}: system state check failed")
    symbols = subprocess.check_output([binutils + "nm", image])
    address, = re.findall(rb"^([0-9a-f]+) t check_state$", symbols, re.MULTILINE)
    address = int(address, 16)
    # Queue the initial escape before launch. Only send the save command
    # once execution is stopped, so the UART cannot consume it as input.
    reader, writer = os.pipe()
    with os.fdopen(reader, "rb") as source, os.fdopen(writer, "wb", buffering=0) as commands:
        commands.write(f"\x01cb {address:#x}\nc\n".encode())
        with subprocess.Popen([*boot, "-monitor", "stdio"], stdin=source,
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as child:
            try:
                read_monitor_until(child, f"\nBreakpoint 0 at {address:#x}\n".encode())
                commands.write(f"ckpt {prefix}\nquit\n".encode())
                _, log = child.communicate(timeout=5)
            finally:
                if child.poll() is None:
                    child.kill()
    if child.returncode or b"checkpoint saved" not in log:
        raise SystemExit(f"{image.name}: checkpoint failed: {log!r}")
    checkpoint, = prefix.parent.glob(f"{prefix.name}_icount_*")
    with (checkpoint / "checkpoint.bin").open("rb") as stream:
        if stream.read(8) != b"AEMUCP42":
            raise SystemExit(f"{image.name}: unexpected checkpoint format")
    if run([kernel, "-restore", checkpoint], 0).stdout != marker:
        raise SystemExit(f"{image.name}: checkpoint lost CPU state")
