#!/usr/bin/env python3
"""Boot a private ext4 Debian or Ubuntu image and verify the data after shutdown."""

import argparse
from pathlib import Path
import shlex
import shutil
import socket
import subprocess
import tempfile

from disk import private_raw

HERE = Path(__file__).resolve().parent
X86 = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200"
GUESTS = {
    "x86_64": ("amd64", X86),
    "i386": ("i386", X86),
    "loongarch64": ("loong64", "console=ttyS0 earlycon=uart8250,mmio,0x1fe001e0,115200 swiotlb=64"),
    "aarch64": ("arm64", "console=ttyAMA0 earlycon"),
    "riscv64": ("riscv64", "console=ttyS0,115200 earlycon=sbi swiotlb=64"),
}


def arguments():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("arch", choices=GUESTS)
    p.add_argument("--build-dir", type=Path, default=Path("build"))
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--initrd", type=Path)
    p.add_argument("--bios", type=Path)
    p.add_argument("--image", type=Path, required=True,
                   help="trusted standalone raw or QCOW2, used read-only")
    p.add_argument("--partition", type=int, default=1, help="root partition, 0 for bare ext4")
    p.add_argument("--transport", choices=("virtio-blk-pci", "virtio-blk-mmio", "nvme-pci"),
                   default="virtio-blk-pci")
    p.add_argument("--format", choices=("raw", "qcow2", "compressed", "zstd", "overlay"),
                   default="qcow2")
    p.add_argument("--memory", default="1536M")
    p.add_argument("--append", default="", help="extra Linux arguments")
    p.add_argument("--offline-link", action="store_true",
                   help="provide an isolated NIC with a static systemd-networkd address")
    p.add_argument("--deterministic", action="store_true")
    p.add_argument("--timeout", type=int, default=1200)
    p.add_argument("--output", type=Path, help="new directory for logs and the test disk")
    args = p.parse_args()
    if args.partition < 0 or args.timeout < 1:
        p.error("invalid partition or timeout")
    if not args.output:
        dest = args.build_dir / "distro"
        dest.mkdir(parents=True, exist_ok=True)
        args.output = Path(tempfile.mkdtemp(prefix=args.arch + "-", dir=dest))
    else:
        args.output.mkdir(parents=True)
    print("Output", args.output, flush=True)
    return args


def prepare(args, run):
    offset, = private_raw(args.image, run, args.partition)
    fs = f"base.raw?offset={offset}"
    commands = ["dump /usr/bin/dash original"]
    files = {"aemu-distro": "/aemu-distro",
             "aemu-distro.service": "/etc/systemd/system/aemu-distro.service"}
    if args.offline_link:
        files["05-aemu.network"] = "/etc/systemd/network/05-aemu.network"
    for name, dst in files.items():
        shutil.copyfile(HERE / name, args.output / name)
        commands.extend([f"write {name} {dst}", f"sif {dst} uid 0", f"sif {dst} gid 0",
                         f"sif {dst} mode 0100644", f"dump {dst} installed-{name}"])
    link = "/etc/systemd/system/multi-user.target.wants/aemu-distro.service"
    commands.extend([f"symlink {link} ../aemu-distro.service", f"stat {link}"])
    result = run("debugfs", "-w", "-f", "-", fs, input="\n".join(commands) + "\n")
    if "Type: symlink" not in result or any(
        (args.output / ("installed-" + f)).read_bytes() != (HERE / f).read_bytes() for f in files
    ):
        raise RuntimeError("could not install distro check")
    if (args.output / "original").stat().st_size < 65536:
        raise ValueError("expected a regular /usr/bin/dash of at least 64 KiB")
    if args.format == "raw":
        return offset, "file=base.raw,format=raw"
    if args.format == "overlay":
        run("qemu-img", "create", "-f", "qcow2", "-F", "raw", "-b", "base.raw", "disk.qcow2")
        return offset, "file=disk.qcow2,format=qcow2,backing=on"
    flags = {"compressed": ["-c"], "zstd": ["-c", "-o", "compression_type=zstd"]}.get(args.format, [])
    run("qemu-img", "convert", "-f", "raw", "-O", "qcow2", *flags, "base.raw", "disk.qcow2")
    (args.output / "base.raw").unlink()
    return offset, "file=disk.qcow2,format=qcow2"


def boot(args, disk):
    arch, console = GUESTS[args.arch]
    cmd = [str((args.build_dir / ("aemu-system-" + args.arch)).resolve()),
           "-monitor", "none", "-m", args.memory, "-kernel", str(args.kernel.resolve())]
    if args.initrd:
        cmd.extend(["-initrd", str(args.initrd.resolve())])
    if args.bios:
        cmd.extend(["-bios", str(args.bios.resolve())])
    if args.deterministic:
        cmd.extend(("-icount", "shift=3,sleep=off"))
    bus = args.transport.rsplit("-", 1)[1]
    cmd.extend(["-device", f"{args.transport},{disk}", "-device", f"virtio-rng-{bus}"])
    nvme = args.transport == "nvme-pci"
    root = "nvme0n1" if nvme else "vda"
    if args.partition:
        root += ("p" if nvme else "") + str(args.partition)
    cmd.extend(["-append", (f"{console} root=/dev/{root} rootfstype=ext4 rootwait rw "
                "cloud-init=disabled systemd.unit=multi-user.target systemd.show_status=1 "
                "systemd.log_target=console " + args.append).strip()])
    log = args.output / "boot.log"
    tx, rx = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    with tx, rx, log.open("wb") as out:
        fds = ()
        if args.offline_link:
            fds = (tx.fileno(),)
            cmd.extend(["-device", f"virtio-net-{bus},fd={tx.fileno()}"])
        (args.output / "command").write_text(shlex.join(cmd) + "\n")
        subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                       cwd=args.output, timeout=args.timeout, check=True, pass_fds=fds)
    data = log.read_bytes().replace(b"\r", b"")
    for token in ("AEMU_SYSTEMD_MULTI_USER_OK", "AEMU_DYNAMIC_OK", "AEMU_DEB_ARCH=" + arch,
                  "AEMU_DISTRO_IO_OK", "AEMU_INIT_OK", "reboot: Power down"):
        if token.encode() not in data:
            raise RuntimeError(f"{token!r} missing from {log}")


def main():
    args = arguments()

    def run(*cmd, **kwargs):
        return subprocess.check_output(cmd, cwd=args.output, text=True, **kwargs)

    offset, disk = prepare(args, run)
    boot(args, disk)
    result = "base.raw"
    if args.format != "raw":
        result = "result.raw"
        audit = run("qemu-img", "check", "-f", "qcow2", "disk.qcow2")
        (args.output / "qemu-img.log").write_text(audit)
        run("qemu-img", "convert", "-f", "qcow2", "-O", "raw", "disk.qcow2", result)
    fs = f"{result}?offset={offset}"
    (args.output / "fsck.log").write_text(run("e2fsck", "-fn", fs))
    run("debugfs", "-R", "dump /aemu-output actual", fs)
    if (args.output / "actual").read_bytes() != (args.output / "original").read_bytes()[:65536]:
        raise RuntimeError("disk contents differ after poweroff")
    if result != "base.raw":
        (args.output / result).unlink()
    print(args.arch, args.transport, args.format, "systemd, direct I/O and offline checks passed")


if __name__ == "__main__":
    main()
