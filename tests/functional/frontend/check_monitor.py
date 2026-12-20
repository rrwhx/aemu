"""Compare CPU help with both live frontends and exercise bounded diagnostics."""
import re
import signal
import socket
import time

from check_cpu import CPUHelp, check_guest_cpu
from frontend_common import ICOUNT_OPTIONS, run


def check_device_models(kernel, inspect, tmp):
    """Cross-check advertised names, properties and each realized attachment."""
    devices = run([kernel, "-device", "help"], 0, b"Accelerator devices", stdout=True).stdout
    test_devices = {"mi300x-mmio": "mi300x-pci", "wormhole-mmio": "wormhole-pci",
                    "b200-mmio": "gb100-pci", "b200-pci": "gb100-pci"}
    groups = {
        "Storage": {"virtio-blk-mmio", "virtio-blk-pci", "nvme-pci"},
        "Network": {"virtio-net-mmio", "virtio-net-pci"},
        "Filesystem": {"virtio-9p-mmio", "virtio-9p-pci"},
        "Miscellaneous": {f"virtio-{kind}-{bus}" for bus in ("mmio", "pci")
                          for kind in ("rng", "rtc", "vsock", "console")},
        "Accelerator": {"ethos-u65-mmio", "mi300x-pci", "wormhole-pci", "gb100-pci"},
        "Test": set(test_devices),
    }
    listed = {}
    group = None
    for row in devices.decode().splitlines():
        if row.endswith(" devices:"):
            group = row.split()[0]
        elif row.startswith("  "):
            name, description = row.split(None, 1)
            if name in listed or name not in groups.get(group, set()):
                raise SystemExit(f"{kernel}: unexpected {group} device {name}")
            listed[name] = description
    if set(listed) != set().union(*groups.values()):
        raise SystemExit(f"{kernel}: incomplete device list {sorted(listed)}")
    for name, description in listed.items():
        info = run([kernel, "-device", name + ",help"], 0, name.encode(), stdout=True).stdout
        bus = name.rsplit("-", 1)[1].upper().encode()
        if b"(" + bus + b")" not in info or description.encode() not in info:
            raise SystemExit(f"{name}: inconsistent model help")
        if name in test_devices:
            if f"use -device {test_devices[name]}.".encode() not in info:
                raise SystemExit(f"{name}: missing driver model in test device help")
        elif b"AEMU command registers" in info:
            raise SystemExit(f"{name}: incorrectly advertised as a test device")

    disk = tmp / "monitor.raw"
    disk.write_bytes(bytes(4096))
    net, peer = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    stream, host = socket.socketpair()
    with net, peer, stream, host:
        file_opts = f",file={str(disk).replace(',', ',,')},readonly=on"
        options = {
            "virtio-blk": file_opts,
            "nvme": file_opts,
            "virtio-9p": f",path={str(tmp).replace(',', ',,')},mount_tag=monitor",
            "virtio-net": f",fd={net.fileno()}",
            "virtio-console": f",fd={stream.fileno()}",
            "virtio-vsock": f",fd={stream.fileno()},port=1024,guest-cid=7",
        }
        for name in listed:
            kind, bus = name.rsplit("-", 1)
            props = options.get(kind, "")
            commands = b"info qtree -b\ninfo pci\ninfo mtree -f\ninfo irq\ninfo block\ninfo network\n"
            output = inspect(None, ["-device", name + props], commands,
                             pass_fds=(net.fileno(), stream.fileno()))
            if kind in ("virtio-blk", "nvme") and b"format=auto readonly=on snapshot=off" not in output:
                raise SystemExit(f"{kernel}: missing {name} disk options")
            if kind == "virtio-net" and f"fd={net.fileno()}".encode() not in output:
                raise SystemExit(f"{kernel}: missing {name} network options")
            model = name.encode()
            if bus == "pci":
                entry = rb"00:01\.0 [0-9a-f]{4}:[0-9a-f]{4} " + re.escape(model) + rb"\b"
                if len(re.findall(entry, output)) != 2 or b"BAR0 base=" not in output:
                    raise SystemExit(f"{kernel}: missing PCI function or BAR for {name}")
            elif not all(tag in output for tag in (b"dev: " + model, b"mmio " + model,
                                                   model + b" ->", b"No pci bus attached")):
                raise SystemExit(f"{kernel}: wrong topology, MMIO range or IRQ for {name}")
    print(f"{kernel.name}: instantiated all {len(listed)} advertised device models")


def check_monitor(user, kernel, arch, tmp, guest, loop, image, stat):
    model, toggle = {
        "aarch64": ("max", "sve"), "riscv64": ("max", "zbc"), "loongarch64": ("la664", "lsx"),
        "x86_64": ("Haswell", "aes"), "i386": ("Haswell", "aes"),
    }[arch]
    log = tmp / "diagnostics.log"
    for emu in (user, kernel):
        system = emu == kernel
        prefix = b"\x01c" if system else b""
        args = ["-m", "64M", "-kernel", image] if system else [loop]
        command = [emu, "-monitor", "stdio"]

        def inspect(cpu, options=(), commands=b"info cpu\n", pass_fds=()):
            select = ["-cpu", cpu] if cpu else []
            proc = run([*command, *select, *options, *args], 0,
                       data=prefix + commands + b"quit\n", pass_fds=pass_fds)
            if b"Usage:" in proc.stderr or b"Unknown command" in proc.stderr:
                raise SystemExit(f"{emu}: Monitor rejected {commands!r}")
            return proc.stderr

        def live_features(cpu):
            output = inspect(cpu)
            features = set(re.search(rb"^Features:(.*)$", output, re.M)[1].split())
            if not system:
                level = {"riscv64": b"priv=0", "loongarch64": b"PLV3", "aarch64": b"EL0"}.get(arch, b"CPL3")
                if level not in output:
                    raise SystemExit(f"{emu} {cpu}: incorrect Linux-user privilege level")
                select = ["-cpu", cpu] if cpu else []
                check_guest_cpu(arch, [user, *select, guest], output, features)
            return output, features

        help_info = CPUHelp(run([emu, "-cpu", "help"], 0).stdout)
        expected = help_info.features
        for preset in [None, *help_info.entries]:
            output, features = live_features(preset)
            name = preset or help_info.default
            if b"model=" + name + b" " not in output or features != expected[name]:
                raise SystemExit(f"{emu} {preset}: help and live CPU differ {features ^ expected[name]}")
        if arch == "riscv64":
            for options, present, absent in (
                ("+zcmp,+zcd", (b"zcd",), (b"zcmp", b"zcmt")),
                ("+zcd,+zcmp", (b"zcmp",), (b"zcd",)),
                ("+zhinx,-zfinx", (), (b"zhinx", b"zhinxmin", b"zdinx")),
                ("-zfinx,+zhinx", (b"zhinx", b"zhinxmin", b"zfinx"), (b"f", b"d", b"v")),
                ("+zvfbfwma,-zfbfmin", (), (b"zvfbfwma", b"zvfbfa")),
                ("-zfbfmin,+zvfbfwma", (b"zfbfmin", b"zvfbfmin", b"zvfbfwma"), ()),
            ):
                _, features = live_features("max," + options)
                if set(present) - features or set(absent) & features:
                    raise SystemExit(f"{emu}: inconsistent extension dependencies for {options}")
        full = "max" if b"max" in expected else model
        for feature in help_info.toggles:
            # APX and MPX are mutually exclusive. Use a pre-APX CPU for MPX.
            base = "Haswell" if feature == b"mpx" else full
            for switch in ("on", "off"):
                cpu = f"{base},{feature.decode()}={switch}"
                _, features = live_features(cpu)
                if (feature in features) != (switch == "on"):
                    raise SystemExit(f"{emu}: ineffective override {cpu}")
                if not system and feature == toggle.encode():
                    run([user, "-cpu", cpu, guest, "@insn"], 0 if switch == "on" else -signal.SIGILL)
        if arch == "x86_64":
            live_features("x86-64-v1,user-msr=on")

        commands = b"help info\ninfo help\nsi 32\ninfo cpus\ninfo stats\ninfo history\n"
        commands += b"info registers pc\ninfo vector\ninfo csr\ninfo registers invalid-name\n"
        vector = {"aarch64": "v0", "riscv64": "v0", "loongarch64": "vr0"}.get(arch, "xmm0")
        value = "f123456789abcdef0011223344556677"
        commands += f"set ${vector} = 0x{value}\ninfo registers ${vector}\n".encode()
        status_reg = {"aarch64": "PSTATE", "riscv64": "frm", "loongarch64": "FCSR"}.get(arch, "RFLAGS")
        commands += f"set ${status_reg}=0x1\n".encode()
        masks = "history"
        if system:
            def epoch(base):
                rtc = inspect(model, ["-icount", "3,sleep=off", "-rtc", f"base={base}"],
                              b"info status\ninfo timers\n")
                retired = int(re.search(rb"instructions=(\d+)", rtc)[1])
                return int(re.search(rb"rtc_ns=(\d+)", rtc)[1]) - 8 * retired

            if epoch("2024-02-29T00:00:00") != 1709164800000000000:
                raise SystemExit(f"{arch}: incorrect fixed UTC epoch")
            if not time.time_ns() <= epoch("utc") <= time.time_ns():
                raise SystemExit(f"{arch}: RTC ignored host UTC override")
            masks += ",timer,page,mmu,boot"
            commands += b"info boot\ninfo mtree -f\ninfo qtree -b\ninfo qtree\ninfo irq\ninfo timers\n"
        output = inspect(model, [*ICOUNT_OPTIONS, "-d", masks, "-D", log], commands)
        if value.encode() not in output or b"is read-only" not in output:
            raise SystemExit(f"{emu}: Monitor wide write or control write protection failed")
        if b"Unknown register 'invalid-name'" not in output or b"No active vector" in output:
            raise SystemExit(f"{emu}: named register or vector access failed")
        # Ignore the exit report emitted after the monitor command sequence.
        report = output.partition(b"Recent PCs")[0]
        if stat:
            counters = [b"code-page hits=", b"cross-page fetches=", b"interrupts=",
                        b"exceptions=", b"syscalls="]
            counters += [b"soft-tlb hits=", b"tlb flushes=", b"mmio reads="] if system else [b"data-page hits="]
            if not all(key in report for key in counters) or not re.search(rb"memory loads=[1-9]", report):
                raise SystemExit(f"{emu}: missing execution counters")
            total = re.search(rb"instructions=(\d+) run=", report)
            banks = re.findall(rb"COUNTER_INST:\s*(\d+)", report)
            if not total or not banks or sum(map(int, banks)) != int(total[1]):
                raise SystemExit(f"{emu}: privilege counters disagree with the instruction total")
        elif b"COUNTER_INST:" in output or b"syscalls=" in output:
            raise SystemExit(f"{emu}: unexpected detailed counters with STAT=0")
        if (not re.search(rb"decode hits=[1-9]", output) or
                len(re.findall(rb"^  #\d+ pc=0x", output, re.M)) != 16):
            raise SystemExit(f"{emu}: missing decode hits or PC history")
        if system:
            if (b"boot machine=" not in output or b"boot append=" not in output or
                    b"boot ready pc=0x" not in log.read_bytes()):
                raise SystemExit(f"{emu}: missing startup diagnostics")
            check_device_models(emu, inspect, tmp)
            if b"No pci bus attached" not in inspect(model, commands=b"info pci\n"):
                raise SystemExit(f"{emu}: PCI host attached without PCI devices")
            # Two 512 MiB BARs plus their companion BARs exceed every
            # board's low window, including the i386 compatibility layout.
            pci = inspect(model, ["-device", "virtio-rng-mmio", "-device", "mi300x-mmio",
                                  "-device", "virtio-rng-pci", "-device", "wormhole-pci",
                                  "-device", "wormhole-pci"],
                          b"info pci\ninfo qtree -b\ninfo mtree -f\ninfo irq\n")
            for name in (b"virtio-rng-mmio", b"mi300x-mmio"):
                for marker in (b"dev: " + name, b"mmio " + name, name + b" ->"):
                    if marker not in pci:
                        raise SystemExit(f"{emu}: missing MMIO device {marker!r}")
            for device in (b"00:01.0 1af4:1044 virtio-rng-pci",
                           b"00:02.0 1e52:401e wormhole-pci",
                           b"00:03.0 1e52:401e wormhole-pci"):
                if pci.count(device) != 2 or b"BAR4 base=" not in pci or b"INTA ->" not in pci:
                    raise SystemExit(f"{emu}: incomplete PCI topology for {device!r}")
            high = re.findall(rb"BAR[04] base=(0x[0-9a-f]+) size=(0x[0-9a-f]+) 64-bit prefetch", pci)
            spans = sorted((int(base, 16), int(size, 16)) for base, size in high)
            if (b"0000000800000000-0000000fffffffff  mmio pcie-host" not in pci or
                    len(spans) != 4 or
                    any(base < (32 << 30) or base + size > (64 << 30) for base, size in spans) or
                    any(a + size > b for (a, size), (b, _) in zip(spans, spans[1:]))):
                raise SystemExit(f"{emu}: missing or overlapping high PCI BARs: {spans}")
            for item in (b"[console]", b"irq -> ", b"assertions=", b"clock=icount",
                         b"deadline=", b"address-space: memory"):
                if item not in output:
                    raise SystemExit(f"{emu}: missing device or timer state {item!r}")
            for space in output.split(b"address-space: ")[1:]:
                windows = re.findall(rb"^  ([0-9a-f]{16})-([0-9a-f]{16})  ", space, re.M)
                if any(a[1] >= b[0] for a, b in zip(windows, windows[1:])):
                    raise SystemExit(f"{emu}: overlapping or unordered address ranges")
            if arch == "loongarch64" and b"CSR_TVAL" not in output:
                raise SystemExit("LoongArch: timer register missing from info csr")
            for item in (b"entry_addr:", b"timer clock=icount", b"mmu", b"address-space: memory"):
                if item not in log.read_bytes():
                    raise SystemExit(f"{emu}: missing {item!r} in -D log")
        if arch == "riscv64":
            timed = CPUHelp(run([emu, *ICOUNT_OPTIONS, "-cpu", "help"], 0).stdout).features
            if not {b"zkt", b"zvkt"} <= timed[b"rva23u64"] or b"zvkt" in timed[b"rv64gc"]:
                raise SystemExit(f"{emu}: inaccurate instruction-counted timing extensions")
            run([emu, "-cpu", "rv64gc,zvbc=on", *args], 2, b"unavailable with the selected base ISA")

    for mask in ("int", "unimp", "guest_errors", "all"):
        result = run([user, "-d", mask, "-D", log, guest, "?"], -signal.SIGILL)
        if stat and not re.search(rb"^interrupts=0 exceptions=1$", result.stderr, re.M):
            raise SystemExit(f"{user}: one illegal instruction should count as one exception")
        if b"pc=0x" not in log.read_bytes() or b"signal=" in result.stderr:
            raise SystemExit(f"{user}: {mask} missing fault PC or wrong log destination")
    run([user, "-strace", "-D", log, guest, "!"], 37)
    if not log.stat().st_size:
        raise SystemExit(f"{user}: empty -strace output")
    print(f"{arch}: CPU presets, guest capabilities, overrides, Monitor and diagnostics passed")
