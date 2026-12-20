from pathlib import Path
import re
import resource
import signal
import struct
import subprocess

from check_checkpoint import check_checkpoint_cpu
from check_monitor import check_monitor
from check_plugins import check_plugin
from frontend_common import HERE, ROOT, build_loop, run


def with_interpreter(data):
    # A one-byte PT_INTERP cannot contain a nonempty, terminated pathname.
    data = bytearray(data)
    is64 = data[4] == 2
    phoff, = struct.unpack_from("<Q" if is64 else "<I", data, 32 if is64 else 28)
    stride, count = struct.unpack_from("<HH", data, 54 if is64 else 42)
    for n in range(count):
        pos = phoff + n * stride
        if struct.unpack_from("<I", data, pos)[0] == 1:
            struct.pack_into("<I", data, pos, 3)
            struct.pack_into("<Q" if is64 else "<I", data, pos + (32 if is64 else 16), 1)
            return data
    raise ValueError("guest has no loadable segment")


def check_dynamic_link(user, cc, arch, tmp, static_guest):
    root = tmp / f"{arch}-sysroot"
    libdir = root / "aemu-lib"
    libdir.mkdir(parents=True)
    (libdir / "dangling").symlink_to("absent")
    interp = libdir / "ld.so"
    guest = tmp / f"{arch}-dynamic"
    ldflag = "-Wl,--dynamic-linker,/aemu-lib/ld.so"
    # Even a freestanding toolchain can check PT_INTERP lookup and initial PC.
    subprocess.run([*cc, "-nostdlib", "-fPIE", "-pie", ldflag, "-x", "c", "-",
                    "-o", guest], input=b"void _start(void) { __builtin_trap(); }", check=True)
    run([user, "-L", root, guest], 1, b"/aemu-lib/ld.so")
    wrong_arch = bytearray(static_guest.read_bytes())
    struct.pack_into("<H", wrong_arch, 18, 0xffff)
    interp.write_bytes(wrong_arch)
    run([user, "-L", root, guest], 1, b"different architecture")
    interp.unlink()
    interp.symlink_to(static_guest)
    run([user, "-L", root, guest, "!"], 37)
    interp.unlink()

    def runtime_file(name):
        return Path(subprocess.check_output([*cc, "-print-file-name=" + name], text=True).strip())

    loader = runtime_file({
        "i386": "ld-linux.so.2", "x86_64": "ld-linux-x86-64.so.2",
        "aarch64": "ld-linux-aarch64.so.1", "loongarch64": "ld-linux-loongarch-lp64d.so.1",
        "riscv64": "ld-linux-riscv64-lp64d.so.1",
    }[arch])
    libc, libdl = runtime_file("libc.so.6"), runtime_file("libdl.so.2")
    if not all(f.is_file() for f in (loader, libc, libdl, runtime_file("Scrt1.o"), runtime_file("crt1.o"))):
        print(f"{arch}: PT_INTERP passed (guest glibc development files unavailable)")
        return
    interp.symlink_to(loader.resolve())
    for library in (libc, libdl):
        (libdir / library.name).symlink_to(library.resolve())
    # The distro loader and libc can target x86-64-v3 even when the
    # application and the freestanding PT_INTERP probe target v1.
    runtime = [user, "-L", root]
    if arch == "x86_64":
        runtime += ["-cpu", "x86-64-v3"]
    runtime_ldflags = [ldflag, f"-Wl,-rpath-link,{loader.parent}", "-Wl,-rpath,/aemu-lib"]
    events = tmp / f"{arch}-events"
    run([*cc, "-O1", "-fPIE", "-pie", "-nostdlib", runtime_file("Scrt1.o"),
         HERE / "linux-events.c", libc, *runtime_ldflags, "-o", events], 0)
    run([*runtime, events], 0)
    run([*runtime, "-icount", "0", events, "icount"], 0)
    source = HERE / "dynamic-link.c"
    for name in ("libaemu-start.so", "libaemu-late.so"):
        subprocess.run([*cc, "-nostdlib", "-shared", "-fPIC", "-DBUILD_DSO",
                        "-Wl,-Bsymbolic", "-o", libdir / name, source], check=True)
    for pie, crt in (("-pie", "Scrt1.o"), ("-no-pie", "crt1.o")):
        subprocess.run([*cc, "-fPIE", pie, "-nostdlib", runtime_file(crt), source,
                        "-L", libdir, "-laemu-start", libdl, libc, *runtime_ldflags,
                        "-o", guest], check=True)
        (libdir / "exe").write_bytes(b"hello")
        run([*runtime, guest, "dynamic"], 0, b"dynamic OK", stdout=True)
    def small_fd_limit():
        resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64))

    subprocess.run([*runtime, guest, "small-fd-limit"],
                   preexec_fn=small_fd_limit, timeout=15, check=True, capture_output=True)
    print(f"{arch}: glibc PIE and ET_EXEC, shared library relocations, TLS and dlopen passed")


def check_linux_user(user, kernel, cc, prefix, arch, tmp, args):
    machine = "i686" if arch == "i386" else arch
    model = {"x86_64": "x86-64-v1", "aarch64": "cortex-a53", "loongarch64": "la464",
             "riscv64": "rva23u64", "i386": "i686"}.get(arch)
    elf = tmp / arch
    symlink = tmp / f"{arch}-readlink"
    symlink.symlink_to("aemu-link-target")
    probe_options = [f'-DTEST_SYMLINK="{symlink}"']
    if arch in ("i386", "x86_64"):
        # The sixth int 0x80 argument uses (E)BP, including in the compat probe.
        probe_options.append("-fomit-frame-pointer")
    if arch == "riscv64":
        # This probe runs on every preset, including rv64gc. Some cross
        # compilers default to newer profiles and emit Zcb even at -O1.
        probe_options.append("-march=rv64gc")
    rename_from = tmp / f"{arch}-rename-from"
    rename_to = tmp / f"{arch}-rename-to"
    rename_from.write_bytes(b"rename probe")
    probe_options += [f'-DTEST_RENAME_FROM="{rename_from}"',
                      f'-DTEST_RENAME_TO="{rename_to}"',
                      f'-DTEST_DIRECTORY="{tmp}"']
    subprocess.run([*cc, *probe_options, "-O1", "-ffreestanding", "-fno-pie", "-fno-stack-protector",
                    "-nostdlib", "-static", "-no-pie", "-Wl,-e,_start",
                    "-o", elf, HERE / "linux-abi.c"], check=True)
    check_dynamic_link(user, cc, arch, tmp, elf)
    loop, image = build_loop(cc, prefix, arch, tmp)
    check_checkpoint_cpu(kernel, arch, image, tmp)
    check_monitor(user, kernel, arch, tmp, elf, loop, image, args.stat)
    if args.plugins:
        check_plugin(user, kernel, cc, arch, tmp, elf, loop, image)
    log = tmp / f"{arch}-registers.log"
    fpu = {"aarch64": b"v00=", "i386": b"xmm00=", "x86_64": b"xmm00="}.get(arch, b"f00 ")
    proc = run([user, "-D", log, "-d", "exec,cpu,fpu", elf, "!"], 37)
    trace = log.read_bytes()
    # A general register value ending in "f00 " is not an FPU record.
    lines = trace.splitlines()
    counts = [sum(line.startswith(tag) for line in lines) for tag in (b"pc:", b"pc=0x", fpu)]
    if (any(line.startswith((fpu, b"pc=0x")) for line in proc.stderr.splitlines()) or
            not counts[0] or len(set(counts)) != 1):
        raise SystemExit(f"{arch}: CPU/FPU dump destination or record count mismatch {counts}")
    alias = {"i386": b"eax", "x86_64": b"rax", "riscv64": b"x10/a0",
             "loongarch64": b"r4/a0", "aarch64": b"sp"}[arch]
    if alias not in trace:
        raise SystemExit(f"{arch}: register alias missing from CPU dump")
    if arch == "riscv64":
        probe = tmp / "riscv-fpu"
        run([*cc, "-nostdlib", "-static", "-no-pie", "-o", probe, HERE / "riscv-fpu.S"], 0)
        run([user, "-D", log, "-d", "cpu,fpu", probe], 0)
        if not re.search(rb"^f00 .*0x3ff8000000000000.*d = 1\.50+", log.read_bytes(), re.M):
            raise SystemExit("RISC-V FPU dump lost the double-precision value")
    run([user, "-monitor", "stdio", elf], 0, fpu, data=b"info fpr\nquit\n")
    vector_flags = {
        "aarch64": "-march=armv8.2-a+sve",
        "riscv64": "-march=rv64gcv",
        "loongarch64": "-mlasx",
    }
    if arch in vector_flags:
        vector_signal = tmp / f"{arch}-signal-vector"
        subprocess.run([*cc, vector_flags[arch], "-O1", "-ffreestanding",
                        "-fno-pie", "-fno-stack-protector", "-nostdlib", "-static", "-no-pie",
                        "-o", vector_signal, HERE / "signal-vector.c"], check=True)
        vector_model = "la664" if arch == "loongarch64" else "max"
        run([user, "-cpu", vector_model, vector_signal], 0)
        if arch == "riscv64":
            vector_fault = tmp / "riscv64-vector-fault"
            subprocess.run([*cc, vector_flags[arch], "-O1", "-ffreestanding", "-fno-pie",
                            "-fno-stack-protector", "-nostdlib", "-static", "-no-pie",
                            "-o", vector_fault, ROOT / "tests/tcg/riscv64/vector-fault.c"], check=True)
            run([user, "-cpu", "max", vector_fault], 0)
            for vlen in (256, 512, 1024):
                cpu = [user, "-cpu", f"max,vlen={vlen},+zicclsm"]
                run([*cpu, vector_signal], 0)
                run([*cpu, vector_fault], 0)
            for vlen in (64, 384, 2048):
                run([user, "-cpu", f"max,vlen={vlen}", vector_signal], 2, b"vlen must be")
        if arch == "loongarch64":
            subprocess.run([*cc, "-mlsx", "-DSIGNAL_LSX", "-O1", "-ffreestanding",
                            "-fno-pie", "-fno-stack-protector", "-nostdlib", "-static", "-no-pie",
                            "-o", vector_signal, HERE / "signal-vector.c"], check=True)
            run([user, "-cpu", "la664,-lasx", vector_signal], 0)
    user_options = ["-cpu", model] if model else []
    monitor = run([user, "-monitor", "stdio", *user_options, elf], 0,
                  data=b"info registers\ninfo status\nsi\ninfo status\nquit\n")
    if re.findall(rb"paused pc=0x[0-9a-f]+ instructions=(\d+)", monitor.stderr) != [b"0", b"1"]:
        raise SystemExit(f"{arch}: incorrect monitor step result: {monitor.stderr!r}")
    run([user, "-monitor", "stdio", *user_options, "--", elf, "!"], 37, data=b"c\n")
    if arch == "x86_64":
        run([user, elf, "&"], 37)
    with subprocess.Popen([user, *user_options, elf, "--help", "-cpu", "help"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        out, err = proc.communicate(timeout=15)
        if (proc.returncode or len(out) != 69 or int.from_bytes(out[:4], "little") != proc.pid
                or out[4:] != machine.encode().ljust(65, b"\0")):
            raise SystemExit(f"{arch} Linux ABI: exit={proc.returncode}, stdout={out!r}, stderr={err!r}")
        if args.stat:
            stats = re.search(rb"^aemu-stat: instructions=([1-9]\d*) "
                              rb"host_seconds=(\d+\.\d+) instructions_per_second=([1-9]\d*)$",
                              err, re.MULTILINE)
            if not stats or float(stats[2]) <= 0:
                raise SystemExit(f"{arch}: missing execution statistics: {err!r}")
            decode = re.search(rb"^aemu-decode: hits=(\d+) fills=(\d+) fallback=(\d+)$",
                               err, re.MULTILINE)
            if not decode or not int(decode[2]):
                raise SystemExit(f"{arch}: missing decode cache fills: {err!r}")
            split = re.search(rb"^cross-page fetches=\d+ loads=(\d+) stores=(\d+)$", err, re.M)
            if not split or not all(map(int, split.groups())):
                raise SystemExit(f"{arch}: split scalar accesses were not counted")
            if arch in ("riscv64", "loongarch64") and split.groups() != (b"1", b"1"):
                raise SystemExit(f"{arch}: a single split access was counted more than once")
            retired = re.search(rb"COUNTER_INST:\s*(\d+)", err)
            if not retired or retired[1] != stats[1]:
                raise SystemExit(f"{arch}: inconsistent retired instruction counts: {err!r}")
            if not re.search(rb"^syscalls=[1-9]\d*$", err, re.M):
                raise SystemExit(f"{arch}: missing syscall count: {err!r}")
            for access, count in zip((b"LOAD", b"STORE"), split.groups()):
                counters = re.findall(rb"COUNTER_INST_CROSS_PAGE_" + access +
                                      rb":\s*(\d+)", err)
                if sum(map(int, counters)) != int(count):
                    raise SystemExit(f"{arch}: incorrect cross-page statistics: {err!r}")
        elif b"aemu-stat:" in err or b"ic_hit_count:" in err or b"COUNTER_INST:" in err:
            raise SystemExit(f"{arch}: unexpected statistics with STAT=0: {err!r}")
    if (rename_from.exists() or not rename_to.is_file()
            or rename_to.read_bytes() != b"rename probe"):
        raise SystemExit(f"{arch}: renameat2 did not move the guest file")
    rename_to.rename(rename_from)
    # The same instruction sequence reaches clock_gettime in every run.
    samples = []
    for shift in (0, 3, 10):
        stamp = run([user, "-icount", str(shift), *user_options, elf, "^"], 0).stdout
        sec, ns = struct.unpack("<2i" if arch == "i386" else "<2q", stamp)
        samples.append(sec * 10**9 + ns)
        if arch == "riscv64":
            values = run([user, "-icount", str(shift), *user_options, elf, ":"], 0).stdout
            if struct.unpack("<QQ", values) != (2 << shift, 2):
                raise SystemExit("RISC-V cycle and instret must advance independently")
    if not samples[0] or samples != [samples[0] << shift for shift in (0, 3, 10)]:
        raise SystemExit(f"{arch}: inconsistent instruction clock {samples}")
    run([user, "-icount", "0", *user_options, elf], 0)
    backing = tmp / "mmap-data"
    backing.write_bytes(bytes(4096) + b"f" * 4096)
    for option, expected in (("%x", 0), ("%nx", -signal.SIGSEGV)):
        with backing.open("rb") as source:
            proc = subprocess.run([user, *user_options, elf, option], stdin=source,
                                  capture_output=True, timeout=15)
        if proc.returncode != expected:
            raise SystemExit(f"{arch}: memory mapping {option} exited {proc.returncode}: "
                             f"{proc.stderr!r}")
    mask = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGILL})
    try:
        for options, data in (([], None), (["-monitor", "stdio"], b"c\n")):
            result = run([user, *options, *user_options, elf, "?"], -signal.SIGILL, data=data)
            if args.stat and result.stderr.count(b"aemu-stat:") != 1:
                raise SystemExit(f"{arch}: guest signal skipped execution statistics")
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, mask)
    data = elf.read_bytes()
    run([kernel, "-k", elf, "-append", "x" * 4096], 2,
        b"kernel command line too long")
    if arch == "riscv64":
        run([kernel, "-bios", tmp / "missing", "-kernel", elf], 1, b"RISC-V Linux Image")
        # Set a high physical bit while leaving the low address inside RAM.
        high = bytearray(data)
        phoff, = struct.unpack_from("<Q", high, 32)
        stride, count = struct.unpack_from("<HH", high, 54)
        for i in range(count):
            pos = phoff + i * stride
            if struct.unpack_from("<I", high, pos)[0] == 1:
                struct.pack_into("<Q", high, pos + 24, 0x1000080200000)
                break
        high_elf = tmp / "high-paddr"
        high_elf.write_bytes(high)
        run([kernel, "-k", high_elf], 1, b"0x1000080200000")
    bad = tmp / "bad"
    bad.write_bytes(with_interpreter(data))
    run([user, bad], 1, b"invalid PT_INTERP path")
    if arch != "aarch64":  # The AArch64 board loads a raw Linux Image.
        run([kernel, "-k", bad], 1, b"dynamic ELF interpreter unsupported")
    bad.write_bytes(data[:18] + b"\xff\xff" + data[20:])
    run([user, bad], 1, b"different architecture")
    bad.write_bytes(data[:16])
    run([user, bad], 1, b"invalid ELF")
    print(f"{arch}: CLI, ELF and Linux ABI passed")
