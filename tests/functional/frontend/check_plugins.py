import signal

from frontend_common import ICOUNT_OPTIONS, HERE, guest_toolchain, run


def check_plugin(user, kernel, cc, arch, tmp, guest, elf, image):
    plugin = user.parent / "plugins/libtrace.so"
    trace = tmp / f"{arch}.trace"
    run([user, "-plugin", plugin, "-p", plugin, guest], 2, b"only one plugin")
    run([user, "-plugin", tmp / "missing.so", guest], 1, b"missing.so")
    for mode, cmd, prefix in (("user", [user], b""),
                              ("system", [kernel, *ICOUNT_OPTIONS, "-m", "64M"], b"\x01c")):
        args = [*cmd, "-plugin", f"{plugin},{trace}", "-monitor", "stdio"]
        if arch == "aarch64":
            args += ["-cpu", "max"]
        args += [elf] if mode == "user" else ["-kernel", image]
        run(args, 0, data=prefix + b"si 32\nquit\n")
        header, *lines = trace.read_text().splitlines()
        if header != f"{arch} {mode} {32 if arch == 'i386' else 64}":
            raise SystemExit(f"{arch} {mode}: wrong plugin metadata {header}")
        seen, events, widths = {}, [], set()
        pc = None
        for line in lines:
            fields = line.split()
            if fields[0] == "begin":
                if events or pc not in (None, fields[1]):
                    raise SystemExit(f"{arch} {mode}: discontinuous plugin PC at {line}")
                pc = fields[1]
            events.append(line)
            if fields[0] == "end":
                if len(fields) != 5 or fields[1] != pc or fields[3] != "retired":
                    raise SystemExit(f"{arch} {mode}: bad instruction event {line}")
                widths.add(len(bytes.fromhex(fields[4])))
                if seen.setdefault(pc, events) != events:
                    raise SystemExit(f"{arch} {mode}: replay differs at {pc}: {seen[pc]} vs {events}")
                pc, events = fields[2], []
        # Every event carries the architectural register, including after
        # a partial x86 write or a sign/zero-extending word operation.
        width = 4 if arch == "i386" else 8
        regs = [line.split() for line in lines if line.startswith("reg ")]
        if any(r[3:5] != [str(width), "0"] or int(r[5], 16) >= 1 << (8 * width) for r in regs):
            raise SystemExit(f"{arch} {mode}: expected full register values")
        if arch in ("i386", "x86_64"):
            acc = "eax" if arch == "i386" else "rax"
            if f"reg W {acc} {width} 0 122a" not in lines:
                raise SystemExit(f"{arch} {mode}: missing merged high byte")
        else:
            src, dst = {"aarch64": ("x3", "x4"), "loongarch64": ("r7/a3", "r8/a4"),
                        "riscv64": ("x13/a3", "x14/a4")}[arch]
            value = "fffffffe" if arch == "aarch64" else "fffffffffffffffe"
            if (f"reg R {src} 8 0 ffffffffffffffff" not in lines or
                    f"reg W {dst} 8 0 {value}" not in lines):
                raise SystemExit(f"{arch} {mode}: incorrect word result extension")
            if arch == "aarch64":
                nzcv = [r[1] for r in regs if r[2] == "x7"]
                if not nzcv or set(nzcv) != {"W"}:
                    raise SystemExit(f"{mode}: MRS must only write its destination")
        expected = {"i386": {2, 5}, "x86_64": {10}, "riscv64": {2, 4}}.get(arch, {4})
        if (events or len(lines) < 48 or not expected <= widths or
                not all(any(line.startswith(f"reg {op} ") for line in lines) for op in "RW")):
            raise SystemExit(f"{arch} {mode}: missing events in {lines[:35]}")
        # Each iteration stores 42, loads it, then atomically adds 42.
        memory = [line.split()[1:] for line in lines if line.startswith("mem ")]
        expected = [("W", "2a000000"), ("R", "2a000000"), ("R", "2a000000"), ("W", "54000000")]
        if (len(memory) < 8 or len({addr for _, addr, _ in memory}) != 1 or
                any((op, data) != expected[i % 4] for i, (op, _, data) in enumerate(memory))):
            raise SystemExit(f"{arch} {mode}: unexpected data access sequence {memory[:8]}")
        atomic = [line for line in lines if line.startswith("atomic ")]
        if atomic != [f"atomic rmw {memory[0][1]} 4 success"] * (len(memory) // 4):
            raise SystemExit(f"{arch} {mode}: incorrect atomic events {atomic}")
    run([user, "-plugin", f"{plugin},{trace}", guest, "?"], -signal.SIGILL)
    fault = trace.read_text().splitlines()[-1].split()
    illegal = {"aarch64": "00000000", "i386": "0f0b", "x86_64": "0f0b"}.get(arch, "ffffffff")
    if len(fault) != 5 or fault[1] != fault[2] or fault[3:] != ["trap", illegal]:
        raise SystemExit(f"{arch}: plugin lost faulting instruction {fault}")
    run([user, "-plugin", f"{plugin},{trace}", guest, "~"], 0)
    lines = trace.read_text().splitlines()
    traps = [i for i, line in enumerate(lines) if " trap " in line]
    if not traps or any(lines[i + 1] != "begin " + lines[i].split()[2] for i in traps):
        raise SystemExit(f"{arch}: trap resume PC differs from the next plugin event")
    run([user, "-p", f"{plugin},{trace}", guest, "!"], 37)
    if " exit " not in trace.read_text().splitlines()[-1]:
        raise SystemExit(f"{arch}: plugin missed exit")
    hot = plugin.with_name("libhot_pc.so")
    cpu_args = ["-cpu", "max"] if arch == "aarch64" else []
    run([user, *cpu_args, "-plugin", f"{hot},log_file={trace}", "-monitor", "stdio", elf], 0,
        data=b"si 32\nquit\n")
    counts = [int(line.split(":")[1].split(",")[0]) for line in trace.read_text().splitlines()]
    if sum(counts) != 32 or max(counts) < 3:
        raise SystemExit(f"{arch}: hot PC plugin counted {counts}")
    if arch == "loongarch64":
        check_loongarch_profiling_plugins(user, kernel, cc, plugin, tmp, guest, image)
    check_atomic_events(user, cc, arch, tmp, plugin, trace)
    print(f"{arch}: user and system plugin instruction, replay, register and memory events passed")


def check_loongarch_profiling_plugins(user, kernel, cc, plugin, tmp, guest, image):
    plugins = plugin.parent
    bblk = tmp / "loongarch.bblk"
    bbv = tmp / "loongarch.bbv"
    run([user, "-plugin", f"{plugins}/libbblk.so,bblk={bblk}", guest, "!"], 37)
    blocks = bblk.read_text().splitlines()
    if not blocks or any(not line.startswith("id:") for line in blocks):
        raise SystemExit(f"LoongArch bblk plugin wrote unexpected blocks: {blocks[:4]}")

    run([user, "-plugin", f"{plugins}/libbbv.so,bblk={bblk},bbv={bbv},interval=1",
         guest, "!"], 37)
    if not any(line.startswith("T") for line in bbv.read_text().splitlines()):
        raise SystemExit("LoongArch bbv plugin wrote no profiles")

    naive = tmp / "loongarch-naive.bbv"
    run([user, "-plugin", f"{plugins}/libbbv_naive.so,bbv={naive},interval=1",
         guest, "!"], 37)
    if not any(line.startswith("T") for line in naive.read_text().splitlines()):
        raise SystemExit("LoongArch bbv_naive plugin wrote no profiles")

    for name, prefix in (("libhot_func.so", "hot_func"), ("libhot_func_two_level.so", "hot2")):
        log = tmp / f"loongarch-{prefix}.log"
        run([user, "-plugin", f"{plugins}/{name},elf_file={guest},log_file={log}",
             guest, "!"], 37)
        text = log.read_text()
        if prefix == "hot_func":
            lines = text.splitlines()
            if not lines or not lines[0].startswith("total_cnt:") or len(lines) < 2 or \
                    all("[unknown]" in line for line in lines[1:]):
                raise SystemExit(f"LoongArch hot_func plugin wrote {text!r}")
        elif not text.strip() or ";" not in text:
            raise SystemExit(f"LoongArch hot_func_two_level plugin wrote {text!r}")

    simpoints = tmp / "loongarch.simpoints"
    weights = tmp / "loongarch.weights"
    simpoints.write_text("0 1\n")
    weights.write_text("1.0 1\n")
    execute_only = tmp / "loongarch-simpoint.elf"
    run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x200000,--build-id=none",
         "-o", execute_only, HERE / "loongarch-simpoint.S"], 0)
    # The straight-line setup uses pseudo-instructions. Count the emitted
    # words so a checkpoint taken after the marker also fails this test.
    prefix, _ = guest_toolchain("loongarch64")
    symbols = run([prefix + "nm", execute_only], 0).stdout.splitlines()
    marker, = (int(line.split()[0], 16) for line in symbols if line.endswith(b" marker"))
    before_marker = (marker - 0x200000) // 4
    for name, program, expected in (("entry", image, 0), ("execute-only", execute_only, before_marker)):
        checkpoints = tmp / f"loongarch-simpoint-{name}"
        checkpoints.mkdir()
        run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-monitor", "none", "-kernel", program,
             "-plugin", f"{plugins}/libsimpoint.so,simpoints={simpoints},weights={weights},"
                        f"path={checkpoints},ibar0x40={int(expected != 0)}"], 0)
        saved = list(checkpoints.glob("*_icount_*/checkpoint.bin"))
        if len(saved) != 1 or not saved[0].parent.name.endswith(f"_icount_{expected}"):
            raise SystemExit(f"LoongArch SimPoint {name}: wrong checkpoint boundary {saved}")


def check_atomic_events(user, cc, arch, tmp, plugin, trace):
    elf = tmp / f"{arch}-plugin-atomic"
    run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none",
         "-o", elf, HERE / "plugin-atomic.S"], 0)
    cpu = ["-cpu", "x86-64-v2"] if arch == "x86_64" else []
    run([user, *cpu, "-plugin", f"{plugin},{trace}", elf], 0)
    lines = trace.read_text().splitlines()
    events = [line.split()[1:] for line in lines if line.startswith("atomic ")]
    memory = [line.split()[1:] for line in lines if line.startswith("mem ")]
    addr = memory[0][1]
    if arch in ("i386", "x86_64"):
        width = "16" if arch == "x86_64" else "4"
        expected = [["cas", addr, width, status] for status in ("success", "failed")]
        data = "2a000000" + ("000000001100000000000000" if width == "16" else "")
        if memory[:4] != [["R", addr, "00" * int(width)], ["W", addr, data],
                          ["R", addr, data], ["W", addr, data]]:
            raise SystemExit(f"{arch}: incorrect CMPXCHG writeback events {memory}")
    else:
        expected = [["lr", addr, "4", "success"], ["sc", addr, "4", "success"],
                    ["sc", addr, "4", "failed"]]
        if [event for event in memory if event[0] == "W"] != [["W", addr, "2a000000"]]:
            raise SystemExit(f"{arch}: failed conditional store was reported as a write")
    if events != expected:
        raise SystemExit(f"{arch}: wrong atomic outcomes {events}")
    getpid, leave = {"i386": ("20", "1"), "x86_64": ("39", "60")}.get(arch, ("172", "93"))
    calls = [line.split() for line in lines if line.startswith("syscall")]
    if ([event[:2] for event in calls] != [["syscall", getpid], ["syscall_ret", getpid],
                                            ["syscall", leave]] or int(calls[1][2]) <= 0):
        raise SystemExit(f"{arch}: incorrect syscall callback order {calls}")
    if arch == "riscv64":
        run([*cc, "-nostdlib", "-static", "-no-pie", "-Wl,-Ttext=0x200000,--build-id=none",
             "-o", elf, HERE / "riscv-plugin-fetch.S"], 0)
        run([user, "-plugin", f"{plugin},{trace}", elf], -signal.SIGSEGV)
        if trace.read_text().splitlines()[-1] != "end 200ffe 200ffe trap 1305":
            raise SystemExit("RISC-V lost the first parcel on a cross-page fetch fault")
