import os
import pty
import select
import shlex
import signal
import subprocess
import tempfile
import termios
import time

from frontend_common import DEFAULT_SYSTEM_RAM, HERE, ROOT, run


BUS_SOURCES = ["hw/core/ioport.c", "hw/core/qdev.c", "hw/core/event-loop.c",
               "hw/core/timer.c"]
MACHINE_SOURCES = ["hw/core/machine.c", "hw/core/address-space.c"]


def check_system_tlb(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    for arch in ("i386", "x86_64", "aarch64"):
        target = "arm" if arch == "aarch64" else "i386"
        test = tmp / ("mmu-" + arch)
        subprocess.run([*cc, "-O2", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                        "-Iinclude", "-Itarget/" + target,
                        "-DTARGET_" + arch.upper(), "-DCONFIG_STAT", "tests/functional/frontend/system-tlb.c",
                        "accel/interp/memory-access.c",
                        *BUS_SOURCES, *MACHINE_SOURCES, "hw/core/dma.c",
                        f"target/{target}/interp/mmu.c",
                        "-o", test], cwd=ROOT, check=True)
        run([test], 0)
    print("i386, x86_64 and AArch64: machine ownership and system TLB checks passed")


def check_virtio_options(kernel, tmp):
    missing = tmp / "missing"
    for option in ("-hda", "-hdb", "-hda=disk", "--hda", "--hdb", "--hda-readonly", "--hdb-readonly",
                   "--virtio-9p-rw", "--virtio-blk", "--virtio-9p", "--virtio-net", "--virtio-rng",
                   "--virtio-rtc", "-drive", "-fsdev", "-netdev"):
        run([kernel, option], 2, b"unrecognized option")
    boot = ["-kernel", missing]
    for bus in ("mmio", "pci"):
        blk, share, net = (f"virtio-{kind}-{bus}" for kind in ("blk", "9p", "net"))
        run([kernel, "-device", f"{blk},readonly=on,file=/unused,,disk",
             "-device", f"{share},mount_tag=src,path=/export,,dir",
             "-device", f"{net},fd=42", *boot], 1, os.fsencode(missing))
        info = run([kernel, "-device", f"{net},help"], 0, b"fd=FD", stdout=True).stdout
        if b"backend=user" in info:
            run([kernel, "-device", f"{net},backend=user", *boot], 1, os.fsencode(missing))
        else:
            run([kernel, "-device", f"{net},backend=user", *boot], 2, b"libslirp")
        for model, args, error in (
                (blk, "readonly=on", b"requires file="),
                (blk, "file=", b"requires a value for 'file'"),
                (blk, "file=x,readonly=yes", b"expects readonly=on or readonly=off"),
                (blk, "file=x,file=y", b"duplicate key 'file'"),
                (blk, "file=x,format=bad", b"expects format="),
                (blk, "file=x,backing=1", b"expects backing="),
                (blk, "file=x,format=raw,backing=on", b"cannot combine"),
                (blk, "file=x,readonly=on,snapshot=on", b"cannot combine"),
                (blk, "file=x,snapshot=off,snapshot=on", b"duplicate key 'snapshot'"),
                (blk, "file=x,", b"expects comma-separated key=value"),
                (blk, "drive=d0", b"unknown key 'drive'"),
                (share, "path=/dir,mount_tag=m,format=qcow2", b"unknown key 'format'"),
                (share, "mount_tag=src", b"requires path="),
                (share, "path=/dir", b"requires mount_tag="),
                (share, "mount_tag=,path=/dir", b"requires a value for 'mount_tag'"),
                (share, "mount_tag=../src,path=/dir", b"invalid VirtIO 9p mount tag"),
                (share, "mount_tag=src,path=/dir,readonly=on,readonly=off", b"duplicate key 'readonly'"),
                (share, "fsdev=f0,mount_tag=m", b"unknown key 'fsdev'"),
                (net, "backend=n0", b"expects either"),
                (net, "netdev=user", b"unknown key 'netdev'"),
                (net, "backend=user,fd=3", b"expects either"),
                (net, "fd=3,hostfwd=tcp::2222-:22", b"requires backend=user"),
                (net, "backend=user,hostfwd=tcp::65536-:22", b"hostfwd port"),
                (net, "backend=user,hostfwd=tcp:bad:22-:22", b"IPv4"),
                (net, "backend=user,hostfwd=sctp::80-:80", b"hostfwd expects"),
                (f"virtio-console-{bus}", "fd=3,path=example", b"either fd"),
                (f"virtio-vsock-{bus}", "fd=3", b"requires port"),
                (f"virtio-vsock-{bus}", "fd=3,port=1,guest-cid=2", b"guest-cid"),
                (net, "fd=-1", b"expects fd="),
                (net, "fd=2147483648", b"expects fd="),
                (net, "fd=2,fd=3", b"duplicate key 'fd'")):
            run([kernel, "-device", f"{model},{args}", *boot], 2, error)
        run([kernel, "-device", net], 2, b"requires")
        run([kernel, "-device", f"{share},path=/dir,mount_tag=src",
             "-device", "virtio-9p-mmio,path=/other,mount_tag=src"], 2, b"duplicate VirtIO")
    run([kernel, "-device", "driver=nvme-pci,serial=drive-01,file=/disk", *boot], 1, os.fsencode(missing))
    run([kernel, "-device", "nvme-pci,file=x,serial=123456789012345678901"], 2, b"serial=")
    run([kernel, "-device", "virtio-rng-mmio,unknown=1"], 2, b"no properties")


def check_shared_helpers(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    for name, sources in (("isa-helpers", ["util/isa-crypto.c"]),
                          ("virtqueue", ["hw/virtio/virtio.c", "hw/core/dma.c", "hw/core/event-loop.c"])):
        test = tmp / name
        subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                        "-include", "include/exec/poison-shared.h", HERE / f"{name}.c",
                        *sources, "-o", test], cwd=ROOT, check=True)
        run([test], 0)
    print("Shared helpers: rotations, masked bit permutations, SM4 and transport-independent queues passed")


def check_virtio_blk(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "virtio-blk"
    disk = tmp / "virtio-blk.raw"
    second = tmp / "virtio-blk-second.raw"
    disk.write_bytes(bytes((i ^ 0x5a) & 255 for i in range(4096)))
    second.write_bytes(bytes((i ^ 0xa5) & 255 for i in range(8192)))
    plic = tmp / "riscv-plic.o"
    flags = [*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude"]
    subprocess.run([*flags, "-c", "hw/intc/riscv-plic.c", "-o", plic], cwd=ROOT, check=True)
    subprocess.run([*flags,
                    "-include", "include/exec/poison-shared.h", HERE / "virtio-blk.c",
                    "hw/core/device.c", "hw/block/virtio-blk.c", "hw/virtio/virtio.c", "hw/virtio/virtio-mmio.c", plic,
                    *BUS_SOURCES, *MACHINE_SOURCES, "hw/core/dma.c", "migration/stream.c",
                    "util/fifo8.c", "block/raw.c",
                    "block/block.c", "block/qcow2.c", "-lz", "-o", test], cwd=ROOT, check=True)
    run([test, disk, second, tmp / "absent.raw"], 0)
    print("VirtIO block: independent queues, simultaneous PLIC IRQs and attach failure cleanup passed")


def check_machine_devices(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    controllers = (
        ("apic", ["hw/intc/apic.c", "hw/intc/ioapic.c", "hw/intc/i8259.c",
                  *MACHINE_SOURCES, "hw/core/clock.c", "migration/stream.c", "util/fifo8.c"],
         "x86 APIC: INTx masking, level EOI, MSI priority, self IPI and timers"),
        ("aplic", ["hw/intc/riscv-aplic.c"],
         "RISC-V APLIC: delegation, edge and level delivery, MSI routing and lock"),
        ("loongarch-pch", ["hw/intc/loongarch-pch.c", *MACHINE_SOURCES],
         "LoongArch PCH: wired IRQs, MSI, IOCSR routing, masking and reset"),
        ("gicv2m", ["hw/intc/arm-gicv2.c", "migration/stream.c", "util/fifo8.c"],
         "Arm GICv2m: vector range, INTx, queued MSI edges, priorities, EOI and reset"),
    )
    for name, sources, checks in controllers:
        test = tmp / name
        subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                        "-include", "include/exec/poison-shared.h", HERE / f"{name}.c",
                        *sources, *BUS_SOURCES, "-o", test], cwd=ROOT, check=True)
        run([test], 0)
        print(f"{checks} passed")

    test = tmp / "timer"
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-include", "include/exec/poison-shared.h", HERE / "timer.c",
                    "hw/core/timer.c", "-o", test], cwd=ROOT, check=True)
    run([test], 0)
    print("Timers: sorted deadlines, callbacks, idle deadlines and multiple machines passed")

    test = tmp / "pit"
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-include", "include/exec/poison-shared.h", HERE / "pit.c",
                    "hw/timer/i8254.c", "hw/core/timer.c", "migration/stream.c",
                    "util/fifo8.c", "-o", test], cwd=ROOT, check=True)
    run([test], 0)
    print("8254 PIT: waveforms, transitions, timer scheduling and restore passed")

    test = tmp / "pl011"
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    HERE / "pl011.c", "hw/char/pl011.c", "migration/stream.c", "util/fifo8.c",
                    *BUS_SOURCES, "-o", test], cwd=ROOT, check=True)
    run([test], 0)
    print("Arm PL011: field widths, register-base accesses and sub-word writes passed")

    test = tmp / "machine-devices"
    subprocess.run([*cc, "-O2", "-Wall", "-Werror", "-Iinclude", "-Itarget/i386", "-DTARGET_I386",
                    HERE / "machine-devices.c", "target/i386/target.c", "target/i386/debug.c",
                    "accel/interp/cpu-life.c", "accel/interp/cpu-model.c",
                    "accel/interp/exec-loop.c", "accel/interp/exec-events.c", "accel/interp/registers.c", "accel/interp/inspect.c",
                    "hw/char/serial.c", "hw/char/console.c", "hw/core/clock.c", *MACHINE_SOURCES,
                    "hw/rtc/rtc.c", "hw/rtc/mc146818.c",
                    *BUS_SOURCES, "migration/checkpoint.c", "migration/stream.c", "util/fifo8.c",
                    "-o", test], cwd=ROOT, check=True)
    run([test, tmp / "dual-uart"], 0)
    print("Machine devices: RAM, UART, timer and RTC state, teardown and reordered restore passed")


def check_local_share(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "local-share"
    export = tmp / "share"
    export.mkdir()
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-include", "include/exec/poison-shared.h", HERE / "local-share.c",
                    "fs/local-share.c", "-o", test], cwd=ROOT, check=True)
    run([test, export], 0)
    print("VirtIO 9p: directory identity and truncate checks passed")


def check_virtio_9p(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "virtio-9p"
    export = tmp / "virtio-9p-export"
    export.mkdir()
    (export / "file").write_text("existing\n")
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-include", "include/exec/poison-shared.h", HERE / "virtio-9p.c",
                    "hw/virtio/virtio-9p.c", "fs/local-share.c",
                    "hw/virtio/virtio.c", "hw/core/dma.c", "hw/core/event-loop.c",
                    "-o", test], cwd=ROOT, check=True)
    run([test, export], 0)
    print("VirtIO 9p: initialization, framing and read-only open flags passed")


def check_virtio_rtc(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "virtio-rtc"
    subprocess.run([*cc, "-std=gnu11", "-O2", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-include", "include/exec/poison-shared.h", HERE / "virtio-rtc.c",
                    "hw/virtio/virtio-rtc.c", "hw/virtio/virtio.c",
                    "hw/core/dma.c", "hw/core/event-loop.c", "-o", test],
                   cwd=ROOT, check=True)
    run([test], 0)
    print("VirtIO RTC: request validation and framing passed")


def check_monitor_mux(harness, *, quit_from_serial=False):
    master, slave = pty.openpty()
    original = termios.tcgetattr(slave)
    output = b""

    def expect(marker):
        nonlocal output
        deadline = time.monotonic() + 5
        while marker not in output:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([master], [], [], remaining)[0]:
                raise SystemExit(f"monitor mux did not reach {marker!r}: {output!r}")
            output += os.read(master, 4096)

    try:
        with subprocess.Popen([harness, "-kernel", str(DEFAULT_SYSTEM_RAM),
                               "-append", "serial"], stdin=slave, stdout=slave,
                              stderr=slave, start_new_session=True) as child:
            try:
                expect(b"waiting for serial")
                if termios.tcgetattr(slave)[3] & (termios.ISIG | termios.ECHO):
                    raise SystemExit("host terminal still intercepts Ctrl+C or echoes serial input")
                if quit_from_serial:
                    os.write(master, b"\x01x")
                else:
                    # A host socket disconnect must leave the VM and its console usable.
                    child.send_signal(signal.SIGPIPE)
                    os.write(master, b"\x01\x01\x03\x01")
                    time.sleep(0.02)
                    os.write(master, b"c")
                    expect(b"monitor entered")
                    os.write(master, b"\x01c")
                if child.wait(timeout=5) or termios.tcgetattr(slave) != original:
                    raise SystemExit(f"monitor mux lost guest input or terminal settings: {output!r}")
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(master)
        os.close(slave)


def check_clock_and_console(tmp):
    for arch in ("i386", "x86_64", "aarch64"):
        harness = tmp / "clock"
        target = "arm" if arch == "aarch64" else "i386"
        subprocess.run([*shlex.split(os.environ.get("HOST_CC", "cc")), "-I.", "-Iinclude", f"-Itarget/{target}",
                        "-DTARGET_" + arch.upper(), f"target/{target}/target.c", f"target/{target}/debug.c",
                        "tests/functional/frontend/halt-clock.c",
                        "accel/interp/frontend.c", "accel/interp/cpu-life.c",
                        "accel/interp/cpu-model.c", "accel/interp/exec-loop.c",
                        "accel/interp/exec-events.c", "accel/interp/registers.c", "accel/interp/inspect.c",
                        "hw/char/console.c", "hw/core/clock.c", "hw/rtc/rtc.c",
                        *MACHINE_SOURCES, *BUS_SOURCES, "util/emu-main.c", "util/emu-options.c",
                        "util/device-options.c", "hw/core/device.c",
                        "migration/checkpoint.c", "migration/stream.c", "util/fifo8.c",
                        "util/host-atomic.c", "net/slirp.c",
                        "-o", harness], cwd=ROOT, check=True)
        run([harness, "-cpu", "help"], 0, b"Default CPU: max", stdout=True)
        run([harness, "-monitor", "none", "-kernel", str(DEFAULT_SYSTEM_RAM),
             "-append", "disk-close-error"], 1, b"late disk error")
        for size, expected in ((None, DEFAULT_SYSTEM_RAM), ("256M", 256 << 20), ("1G", 1 << 30), ("64", 64 << 20),
                               ("size=128", 128 << 20), ("size=1g", 1 << 30)):
            memory = [] if size is None else ["-m", size]
            run([harness, "-icount", "0,sleep=off", "-monitor", "none", "-kernel", str(expected), *memory], 0)
        for clock in ([], ["-icount", "0"], ["-icount", "0,sleep=off"]):
            command = [harness, *clock, "-monitor", "none", "-kernel", str(DEFAULT_SYSTEM_RAM), "-append"]
            # Make input readable before the child reaches its first idle poll.
            with tempfile.TemporaryFile() as queued:
                queued.write(b"x")
                queued.seek(0)
                result = subprocess.run([*command, "both-ready"], stdin=queued, capture_output=True, timeout=5)
                if result.returncode:
                    raise SystemExit(f"{arch}: simultaneous timer and UART wake failed: {result.stderr!r}")
            for order, marker in (("serial", b"waiting for serial\n"),
                                  ("timer-first", b"timer handled\n")):
                with subprocess.Popen([*command, order], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=subprocess.PIPE) as child:
                    try:
                        if not select.select([child.stdout], [], [], 5)[0] or child.stdout.readline() != marker:
                            raise SystemExit(f"{arch}: {order} wake did not reach {marker!r}")
                        _, err = child.communicate(b"x", timeout=5)
                        if child.returncode:
                            raise SystemExit(f"{arch}: {order} wake failed: {err!r}")
                    finally:
                        if child.poll() is None:
                            child.kill()
        check_monitor_mux(harness)
        check_monitor_mux(harness, quit_from_serial=True)
    print("i386, x86_64 and AArch64: console polling, timer/UART wake ordering and monitor mux passed")
