#!/usr/bin/env python3
"""Extract direct-boot inputs from a trusted Ubuntu 24.04 cloud image.

Minimal amd64 and arm64 use the distribution kernel and a small NVMe
initramfs built from matching modules. For VirtIO block omit -initrd.
Server riscv64 uses the distribution's own kernel and initrd.
"""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from disk import copy_disk, dump_file, find_boot, linux_image

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1]))
from guest_toolchain import guest_toolchain

# Ubuntu 6.8 generic driver paths in dependency order.
DRIVERS = ("nvme/common/nvme-auth", "nvme/host/nvme-core", "nvme/host/nvme",
           "char/hw_random/virtio-rng")


def kernel(args, work):
    source = work / "vmlinuz"
    if args.arch != "x86_64":
        return linux_image(args.arch, work)
    target = work / "vmlinux"
    script = (args.linux_source / "scripts/extract-vmlinux").read_text()
    # Older Linux scripts hard-code an absolute temporary directory.
    script = script.replace("/tmp/vmlinux-", "./vmlinux-")
    with target.open("wb") as out:
        subprocess.run(["sh", "-c", script, "extract-vmlinux", source.name],
                       cwd=work, stdout=out, check=True)
    with target.open("rb") as f:
        header = f.read(64)
    if header[:6] != b"\x7fELF\x02\x01" or header[18:20] != b"\x3e\x00":
        raise ValueError("expected an x86-64 ELF kernel")
    return target


def nvme_initrd(args, work, dump, root, version):
    entries = ["dir /dev 0755 0 0", "nod /dev/console 0600 0 0 c 5 1",
               "dir /new 0755 0 0", "file /init init 0755 0 0"]
    modules = []
    for driver in DRIVERS:
        name = Path(driver).name + ".ko"
        src = f"/usr/lib/modules/{version}/kernel/drivers/{driver}.ko.zst"
        dump(root, src, name + ".zst")
        subprocess.run(["zstd", "-dq", name + ".zst", "-o", name], cwd=work, check=True)
        entries.append(f"file /{name} {name} 0644 0 0")
        modules.append(f'"/{name}"')

    _, cc = guest_toolchain(args.arch)
    if args.arch == "x86_64":
        cc.append("-m64")
    subprocess.run([*cc, "-Os", "-nostdlib", "-static", "-no-pie", "-fno-pie",
                    "-fno-stack-protector", "-DMODULES=" + ",".join(modules),
                    "-I", args.linux_source / "tools/include/nolibc",
                    "-I", args.linux_build / "usr/include", HERE / "nvme-init.c", "-o", "init"],
                   cwd=work, check=True)
    (work / "initramfs.list").write_text("\n".join(entries) + "\n")
    archive = work / "nvme.cpio"
    with archive.open("wb") as out:
        subprocess.run([args.linux_build / "usr/gen_init_cpio", "-t", "0", "initramfs.list"],
                       cwd=work, stdout=out, check=True)
    return archive


def extract(args, work):
    def run(*cmd):
        return subprocess.check_output(cmd, cwd=work, text=True)

    def dump(offset, source, name):
        return dump_file(work, run, offset, source, name)

    copy_disk(args.image, run)
    _, root, boot, version, source, ramdisk = find_boot(work, run, args.kernel_version)
    print(args.arch, version)
    dump(boot, source, "vmlinuz")
    image = kernel(args, work)
    if args.arch == "riscv64":
        if not ramdisk:
            raise ValueError("matching initrd missing")
        initrd = dump(boot, ramdisk, "initrd.img")
    else:
        initrd = nvme_initrd(args, work, dump, root, version)
    for path in (image, initrd):
        print(path.rename(args.output / path.name))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", required=True, choices=("x86_64", "aarch64", "riscv64"))
    parser.add_argument("--kernel-version")
    parser.add_argument("--image", required=True, type=Path, help="standalone raw or QCOW2")
    parser.add_argument("--output", required=True, type=Path, help="new or empty directory")
    parser.add_argument("--linux-source", type=Path, help="Linux sources with nolibc")
    parser.add_argument("--linux-build", type=Path,
                        help="target build tree with usr/include and usr/gen_init_cpio")
    args = parser.parse_args()
    if args.arch != "riscv64":
        if not args.linux_source or not args.linux_build:
            parser.error("Ubuntu Minimal needs --linux-source and --linux-build")
        args.linux_source = args.linux_source.resolve()
        args.linux_build = args.linux_build.resolve()
    try:
        args.output.mkdir(parents=True, exist_ok=True)
        if any(args.output.iterdir()):
            parser.error("output directory must be empty")
        with tempfile.TemporaryDirectory(dir=args.output.resolve()) as work:
            os.environ["TMPDIR"] = work
            extract(args, Path(work))
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
