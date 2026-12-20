#!/usr/bin/env python3
"""Extract a matching kernel and initrd from a trusted Linux disk without mounting it."""
import argparse
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

from disk import boot_command, copy_disk, dump_file, find_boot, linux_image


def extract(args, work):
    def run(*cmd):
        return subprocess.check_output(cmd, cwd=work, text=True)

    copy_disk(args.image, run)
    number, _, offset, release, image, ramdisk = find_boot(
        work, run, args.kernel_version, args.root_partition, args.boot_partition)
    print(f"Linux {release}, root partition {number}, kernel {image}")
    source = dump_file(work, run, offset, image, "vmlinuz")
    with source.open("rb") as fp:
        header = fp.read(1024)
    if header.startswith(b"\x7fELF"):
        machines = {"x86_64": 62, "i386": 3, "loongarch64": 258}
        if (args.arch not in machines or len(header) < 64 or
                header[4] != (1 if args.arch == "i386" else 2) or
                int.from_bytes(header[18:20], "little") != machines[args.arch]):
            raise ValueError(f"unexpected ELF for {args.arch}")
        target = source.rename(work / "vmlinux")
    elif args.arch in ("i386", "x86_64"):
        if (len(header) < 1024 or header[0x202:0x206] != b"HdrS" or
                bool(header[0x236] & 1) != (args.arch == "x86_64")):
            raise ValueError(f"expected an {args.arch} bzImage")
        target = source.rename(work / "bzImage")
    elif args.arch == "loongarch64":
        target = work / "vmlinux"
        subprocess.run([sys.executable, Path(__file__).with_name("loongarch-zboot.py"),
                        source, target], check=True)
    else:
        target = linux_image(args.arch, work)

    initrd = dump_file(work, run, offset, ramdisk, "initrd.img") if ramdisk else None
    kernel = shutil.move(target, args.output / target.name)
    initrd = shutil.move(initrd, args.output / initrd.name) if initrd else None
    cmd = boot_command(args.arch, args.image, number, kernel, initrd, args.bios)
    print(shlex.join(cmd))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("x86_64", "i386", "aarch64", "loongarch64", "riscv64"),
                        default="x86_64")
    parser.add_argument("--bios", default="/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin")
    parser.add_argument("--kernel-version")
    parser.add_argument("--root-partition", type=int)
    parser.add_argument("--boot-partition", type=int)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("image", type=Path)
    args = parser.parse_args()
    try:
        args.output.mkdir(parents=True, exist_ok=True)
        if any(args.output.iterdir()):
            parser.error("output directory must be empty")
        with tempfile.TemporaryDirectory(dir=args.output.resolve()) as temp:
            os.environ["TMPDIR"] = temp
            extract(args, Path(temp))
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
