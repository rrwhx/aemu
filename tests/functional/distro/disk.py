"""Inspect a private sparse copy of a trusted raw or QCOW2 Linux disk."""

import gzip
import json
from pathlib import Path
import re
import shutil


def copy_disk(image, run):
    image = image.resolve(strict=True)
    info = json.loads(run("qemu-img", "info", "--output=json", image))
    fmt = info["format"]
    if fmt not in ("raw", "qcow2") or "backing-filename" in info:
        raise ValueError("expected a standalone raw or QCOW2 input")
    run("qemu-img", "convert", "-f", fmt, "-O", "raw", image, "base.raw")


def partition_offsets(run):
    table = json.loads(run("sfdisk", "--json", "base.raw"))["partitiontable"]
    return {int(Path(p["node"]).name.removeprefix("base.raw")): p["start"] * table["sectorsize"]
            for p in table["partitions"]}


def private_raw(image, run, *partitions):
    """Create base.raw in the runner's directory and return byte offsets in order."""
    copy_disk(image, run)
    offsets = {0: 0}  # A bare filesystem has no partition table.
    if any(partitions):
        offsets.update(partition_offsets(run))
    try:
        return [offsets[number] for number in partitions]
    except KeyError as exc:
        raise ValueError(f"missing partition {exc.args[0]}") from exc


def ext_label(fp, offset):
    fp.seek(offset + 1024)
    sb = fp.read(1024)
    if sb[56:58] != b"\x53\xef":
        return None
    return sb[120:136].split(b"\0", 1)[0]


def find_boot(work, run, version=None, root_number=None, boot_number=None):
    """Return the root partition, byte offsets and matching kernel/initrd paths."""
    with (work / "base.raw").open("rb") as fp:
        parts = {0: 0} if ext_label(fp, 0) is not None else partition_offsets(run)
        labels = {n: ext_label(fp, off) for n, off in parts.items()}

    def names(n, path):
        listing = run("debugfs", "-R", "ls -p " + path, f"base.raw?offset={parts[n]}")
        return {line.split("/")[5] for line in listing.splitlines() if line.count("/") >= 6}

    entries = {n: names(n, "/") for n in parts if labels[n] is not None}
    roots = [n for n, files in entries.items() if {"etc", "usr"} <= files]
    if root_number is None:
        if len(roots) != 1:
            raise ValueError(f"choose --root-partition from {roots}")
        root_number = roots[0]
    if root_number not in entries:
        raise ValueError("root partition must be an ext filesystem")
    if boot_number is None:
        boots = [n for n in entries if labels[n] == b"BOOT"]
        if len(boots) > 1:
            raise ValueError(f"choose --boot-partition from {boots}")
        boot_number = boots[0] if boots else root_number
    if boot_number not in entries:
        raise ValueError("boot partition must be an ext filesystem")
    base = "/boot/" if root_number == boot_number else "/"
    files = names(boot_number, base) if base != "/" else entries[boot_number]
    kernels = {}
    for name in sorted(files):
        match = re.fullmatch(r"(?:vmlinuz|vmlinux|Image)-([0-9][\w.+-]*)", name)
        if match:
            kernels[match[1]] = name
    if version is None and len(kernels) == 1:
        version = next(iter(kernels))
    if version not in kernels:
        raise ValueError(f"choose --kernel-version from {sorted(kernels)} on partition {boot_number}")
    initrd = next((base + name for name in (f"initrd.img-{version}", f"initramfs-{version}.img")
                   if name in files), None)
    return root_number, parts[root_number], parts[boot_number], version, base + kernels[version], initrd


def dump_file(work, run, offset, source, name):
    run("debugfs", "-R", f"dump {source} {name}", f"base.raw?offset={offset}")
    # debugfs can return success for a nonexistent path.
    path = work / name
    if not path.is_file() or not path.stat().st_size:
        raise ValueError(f"could not extract {source}")
    return path


def linux_image(arch, work):
    """Prepare an uncompressed Arm or RISC-V Linux Image."""
    source = work / "vmlinuz"
    target = work / "Image"
    with source.open("rb") as f:
        compressed = f.read(2) == b"\x1f\x8b"
    if compressed:
        with gzip.open(source, "rb") as src, target.open("wb") as dst:
            shutil.copyfileobj(src, dst)
    else:
        source.rename(target)
    offset, magic = (56, b"ARM\x64") if arch == "aarch64" else (48, b"RISCV")
    with target.open("rb") as f:
        f.seek(offset)
        if f.read(len(magic)) != magic:
            raise ValueError(f"expected a Linux {arch} Image")
    return target


def boot_command(arch, image, number, kernel, initrd, bios, *, build_dir="./build",
                 rng=True, rootwait=True):
    """Direct boot on a disposable VirtIO disk with instruction-based time."""
    cmd = [f"{build_dir}/aemu-system-{arch}", "-icount", "shift=2,sleep=off"]
    if arch == "riscv64":
        cmd += ["-bios", bios]
    if arch == "x86_64":
        cmd += ["-cpu", "x86-64-v3"]
    cmd += ["-kernel", str(kernel)]
    if initrd:
        cmd += ["-initrd", str(initrd)]
    console = "ttyAMA0" if arch == "aarch64" else "ttyS0"
    bus = "mmio" if arch == "loongarch64" else "pci"
    disk = str(image.resolve()).replace(",", ",,")
    cmd += ["-device", f"virtio-blk-{bus},file={disk},snapshot=on"]
    if rng:
        cmd += ["-device", f"virtio-rng-{bus}"]
    wait = " rootwait" if rootwait else ""
    return cmd + ["-append", f"console={console} root=/dev/vda{number or ''}{wait} rw"]
