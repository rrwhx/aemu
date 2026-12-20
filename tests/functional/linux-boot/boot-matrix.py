#!/usr/bin/env python3
"""Boot external Linux images with the board defaults and exercise the login shell."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import os
from pathlib import Path
import re
import select
import shlex
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "bench"))
from check_coremark import coremark_ok

ITERATIONS = 1000
MODELS = {"i386": "i686", "x86_64": "x86-64-v1", "aarch64": "cortex-a53",
          "loongarch64": "la464", "riscv64": "max"}
INSPECT = (b"\x01cinfo status\ninfo registers\ninfo cpu\ninfo csr\ninfo mtree\ninfo qtree\n"
           b"info irq\ninfo timers\ninfo stats\ninfo history\n")
PROMPT = rb"(?:^|\n)[^\r\n]*[#$] $"


def wait_for(child, pattern, deadline, log):
    output = bytearray()
    while time.monotonic() < deadline:
        if select.select([child.stdout], [], [], 0.2)[0]:
            data = os.read(child.stdout.fileno(), 65536)
            if not data:
                raise RuntimeError("guest exited before expected output")
            log.write(data)
            output.extend(data)
            if b"Kernel panic" in output[-65568:]:
                raise RuntimeError("kernel panic")
            if re.search(pattern, output[-4096:]):
                return bytes(output).replace(b"\r", b"")
    raise RuntimeError(f"timeout waiting for {pattern!r}")


def exercise(child, log, options):
    deadline = time.monotonic() + options.timeout
    boot = wait_for(child, PROMPT, deadline, log)
    child.stdin.write(INSPECT + b"c\n")
    monitor = wait_for(child, rb"Recent PCs .*\n(?:  #[^\n]+\n)+\(aemu\) ", deadline, log)
    script = [
        "echo INTERACTIVE_$((20+22))",
        "cat /mnt/share/probe",
        "head -c 13 /dev/vda",
        "echo DISK_RO_$(cat /sys/block/vda/ro)",
        "for r in /sys/class/rtc/rtc*; do cat $r/name $r/date $r/time; done",
        "sleep 1",
        "for r in /sys/class/rtc/rtc*; do cat $r/name $r/date $r/time; done",
        f"/root/coremark 0x3415 0x3415 0x66 {ITERATIONS} 7 1 2000",
        "echo DONE_$((6*7))",
    ]
    child.stdin.write(("\n".join(script) + "\n").encode())
    shell = wait_for(child, rb"\nDONE_42\r?\n", deadline, log)
    child.stdin.write(b"exit\n")
    rest, _ = child.communicate(timeout=max(1, deadline - time.monotonic()))
    log.write(rest)
    if child.returncode or b"init: exit code: 0" not in rest or b"reboot: Power down" not in rest:
        raise RuntimeError(f"incomplete shutdown (status {child.returncode})")
    return boot, monitor, shell


def check(data, clock, start, transport):
    boot, monitor, shell = data
    for item in (b"Linux version ", b"earlycon:", b"Kernel command line:"):
        if item not in boot:
            raise RuntimeError(f"missing boot message {item!r}")
    # MMIO devices expose individual IRQ lines. PCI functions appear in qtree.
    suffix = b"-mmio ->" if transport == "mmio" else b"-pci"
    devices = [model + suffix for model in (b"virtio-rtc", b"virtio-blk", b"virtio-9p")]
    for item in (b"[console]", *devices,
                 b"clock=icount" if clock == "icount" else b"clock=virtual", b"decode hits="):
        if item not in monitor:
            raise RuntimeError(f"missing Monitor result {item!r}")
    for item in (b"INTERACTIVE_42", b"AEMU_SHARE_OK", b"AEMU_DISK_OK", b"DISK_RO_1"):
        if item not in shell.splitlines():
            raise RuntimeError(f"missing guest result {item!r}")
    records = re.findall(rb"^virtio_rtc \S+\n([\d-]+\n[\d:]+)$", shell, re.M)
    stamps = [datetime.strptime(v.decode(), "%Y-%m-%d\n%H:%M:%S").replace(
              tzinfo=timezone.utc).timestamp() for v in records]
    lo, hi = (1735689600, 1735776000) if clock == "icount" else (start - 1, time.time() + 1)
    if len(stamps) != 2 or not lo <= stamps[0] < stamps[1] <= hi:
        raise RuntimeError(f"bad VirtIO RTC readings {stamps}")
    if not coremark_ok(shell, ITERATIONS):
        raise RuntimeError("CoreMark iteration count or CRC mismatch")


def boot_case(case, options, share, disk):
    directory, arch, cpu, clock = case
    image = "Image" if arch in ("aarch64", "riscv64") else "vmlinux"
    if options.x86_bzimage and arch in ("i386", "x86_64"):
        image = "bzImage"
    initrd = directory / "initrd.cpio"
    # A v3 BusyBox cannot execute on the v1 baseline. Keep the kernel under test.
    if directory.name == "boot-min-x86_64" and cpu == "x86-64-v1" and options.baseline_initrd:
        initrd = options.baseline_initrd
    transport = options.transport
    boot = [options.build_dir / f"aemu-system-{arch}", "-kernel", directory / image,
            "-initrd", initrd]
    if arch == "riscv64":
        boot.extend(["-bios", options.bios])
    if cpu != "default":
        boot.extend(["-cpu", cpu])
    if clock == "icount":
        boot.extend(("-icount", "shift=3,sleep=off"))
    cmd = [*boot, "-d", "history", "-device", f"virtio-rtc-{transport}",
           "-device", f"virtio-9p-{transport},path={share},mount_tag=share",
           "-device", f"virtio-blk-{transport},file={disk},readonly=on"]
    name = f"{directory.name}-{cpu}-{clock}"
    if transport == "pci":
        name += "-pci"
    if image == "bzImage":
        name += "-bzImage"
    start = time.time()
    try:
        with (options.output / f"{name}.log").open("wb", buffering=0) as log:
            log.write((shlex.join(map(str, cmd)) + "\n").encode())
            with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, bufsize=0) as child:
                try:
                    result = exercise(child, log, options)
                finally:
                    if child.poll() is None:
                        try:
                            tail, _ = child.communicate(INSPECT + b"quit\n", timeout=3)
                        except (subprocess.TimeoutExpired, ValueError):
                            child.kill()
                            tail, _ = child.communicate()
                        log.write(tail)
            check(result, clock, start, transport)
            if arch in ("i386", "x86_64") and re.search(rb"\xff[^\n]*ttyS0", result[0]):
                raise RuntimeError("unexpected legacy COM1 IRQ probe")
        if options.checkpoint:
            # Checkpoints support the board UART and timers, but no VirtIO devices.
            serial = Path(__file__).with_name("serial-smoke.py")
            transcript = options.output / f"{name}-checkpoint.log"
            subprocess.run([sys.executable, serial, transcript, str(options.timeout),
                            "--busybox-checkpoint", *boot, "-m", "256M"], check=True)
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"FAIL {name} {error}", flush=True)
        return False
    print(f"PASS {name} ({time.time() - start:.1f}s, initrd={initrd})", flush=True)
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--images", type=Path, default=Path("."))
    parser.add_argument("--output", type=Path, help="log directory (default: BUILD_DIR/tests/boot-matrix)")
    parser.add_argument("--arch", choices=MODELS, action="append")
    parser.add_argument("--profile", choices=["min", "regular"], action="append")
    parser.add_argument("--cpu", choices=["default", "model"], action="append")
    parser.add_argument("--clock", choices=["host", "icount"], action="append")
    parser.add_argument("--checkpoint", action="store_true",
                        help="also save and restore a BusyBox shell without optional devices")
    parser.add_argument("--transport", choices=["mmio", "pci"], default="mmio")
    parser.add_argument("--x86-bzimage", action="store_true",
                        help="boot an x86 bzImage instead of the ELF vmlinux")
    parser.add_argument("--bios", default="/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin")
    parser.add_argument("--baseline-initrd", type=Path, help="use with boot-min-x86_64 on x86-64-v1")
    parser.add_argument("--timeout", type=int, default=300)
    parser.add_argument("--jobs", type=int, default=2)
    args = parser.parse_args()
    if args.output is None:
        args.output = args.build_dir / "tests" / "boot-matrix"
    cases = []
    for arch in args.arch or MODELS:
        for profile in args.profile or ["min", "regular"]:
            directory = args.images / (("boot-min-" if profile == "min" else "boot-") + arch)
            if not directory.is_dir():
                if args.arch:
                    parser.error(f"missing {directory}")
                print(f"SKIP {directory} (no external images)")
                continue
            for cpu in args.cpu or ["default", "model"]:
                for clock in args.clock or ["host", "icount"]:
                    cases.append((directory, arch, MODELS[arch] if cpu == "model" else cpu, clock))
    if not cases:
        parser.error("no boot fixtures found")
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as work:
        share, disk = Path(work) / "share", Path(work) / "disk.raw"
        share.mkdir()
        (share / "probe").write_text("AEMU_SHARE_OK\n")
        disk.write_bytes(b"AEMU_DISK_OK\n".ljust(1 << 20, b"\0"))
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(lambda c: boot_case(c, args, share, disk), cases))
    print(f"{sum(results)}/{len(cases)} passed. Logs in {args.output}")
    raise SystemExit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
