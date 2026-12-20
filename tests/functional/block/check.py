#!/usr/bin/env python3
"""Compare the native block drivers with qemu-img on independent test files."""

import hashlib
import os
from pathlib import Path
import random
import shlex
import shutil
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[3]
CLUSTER = 65536


def run(*args):
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL, timeout=90)


def image(*args):
    run("qemu-img", *args)


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).digest()


def compare(source, expected):
    image("check", "-f", "qcow2", source)
    image("compare", "-f", "qcow2", "-F", "raw", source, expected)


def roundtrip(disk, fmt="qcow2", mode="write"):
    before = digest(disk)
    shutil.copyfile("source.raw", "expected")
    run("./driver", "readonly", disk, "expected")
    run("./driver", "snapshot", disk, "expected")
    assert digest(disk) == before
    shutil.copyfile("source.raw", "expected")
    run("./driver", mode, disk, "expected")
    run("./driver", "readonly", disk, "expected")
    if fmt == "qcow2":
        compare(disk, "expected")
    else:
        assert digest(disk) == digest("expected")


def errors():
    disk = Path("broken")
    image("convert", "-f", "raw", "-O", "qcow2", "source.raw", disk)
    good = disk.read_bytes()
    l1 = struct.unpack_from(">Q", good, 40)[0]
    refs = struct.unpack_from(">Q", good, 48)[0]
    refblock = struct.unpack_from(">Q", good, refs)[0]
    l2 = struct.unpack_from(">Q", good, l1)[0] & ((1 << 63) - 1)
    data = struct.unpack_from(">Q", good, l2)[0]
    assert l2 and data
    for pos, word, value in (
        (4, "I", 1), (20, "I", 31), (24, "Q", 1 << 62), (32, "I", 1),
        (36, "I", 0), (40, "Q", refs), (48, "Q", l1), (56, "I", 0),
        (72, "Q", 1), (72, "Q", 2), (72, "Q", 4), (72, "Q", 8),
        (72, "Q", 1 << 63), (88, "Q", 1), (96, "I", 7), (100, "I", 8),
        (refs, "Q", l1), (refblock, "H", 0), (refblock, "H", 2),
        (l1, "Q", l2 + 1), (l1, "Q", 1 << 55), (l2, "Q", refs),
        (l2, "Q", 1 << 62), (l2 + 8, "Q", data),
    ):
        broken = bytearray(good)
        struct.pack_into(">" + word, broken, pos, value)
        disk.write_bytes(broken)
        run("./driver", "bad", disk)
        assert disk.read_bytes() == broken
    disk.write_bytes(good[:-CLUSTER])
    run("./driver", "bad", disk)
    run("./driver", "bad-qcow2", "source.raw")
    # Fail allocation, dirty-header sync, data sync and clean-header sync.
    for failure in range(4):
        image("create", "-f", "qcow2", disk, "12M")
        failed = subprocess.run(["./driver", f"fail-{failure}", disk], check=True,
                                stderr=subprocess.PIPE, timeout=30)
        assert b"writeback failed" in failed.stderr


def compressed(method, enabled=True):
    disk = Path("compressed")
    options = [] if method == "zlib" else ["-o", "compression_type=zstd"]
    image("convert", "-c", "-f", "raw", "-O", "qcow2", *options, "source.raw", disk)
    good = disk.read_bytes()
    if not enabled:
        run("./driver", "unsupported", disk)
        assert disk.read_bytes() == good
        return

    if method == "zstd":
        assert good[104] == 1 and struct.unpack_from(">Q", good, 72)[0] == 8
        # The feature bit, header length and algorithm must agree.
        for pos, fmt, value in ((72, "Q", 0), (100, "I", 104), (104, "B", 0), (104, "B", 2)):
            broken = bytearray(good)
            struct.pack_into(">" + fmt, broken, pos, value)
            disk.write_bytes(broken)
            run("./driver", "bad", disk)
            assert disk.read_bytes() == broken

    # A damaged payload fails on read, after the metadata passed validation.
    l1 = struct.unpack_from(">Q", good, 40)[0]
    l2 = struct.unpack_from(">Q", good, l1)[0] & ((1 << 63) - 1)
    data = struct.unpack_from(">Q", good, l2)[0]
    assert data & (1 << 62)
    broken = bytearray(good)
    broken[data & ((1 << 54) - 1)] = 0xff
    disk.write_bytes(broken)
    run("./driver", "corrupt-stream", disk)

    disk.write_bytes(good)
    image("snapshot", "-c", "saved", disk)
    roundtrip(disk)
    image("snapshot", "-a", "saved", disk)
    compare(disk, "source.raw")


def zstd_images(enabled):
    # Some qemu-img builds lack the optional zstd codec.
    probe = subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-o",
                            "compression_type=zstd", "probe", "1M"], capture_output=True)
    if probe.returncode:
        print("Skipping zstd images. qemu-img lacks compression_type=zstd support.")
        return
    compressed("zstd", enabled)
    if not enabled:
        print("QCOW2 zstd images rejected without libzstd")
        return

    # A compression type alone must not imply extended L2 entries. Both
    # features must survive marking an image dirty and flushing it clean.
    for option in ("cluster_size=4096", "extended_l2=on"):
        image("convert", "-c", "-f", "raw", "-O", "qcow2", "-o",
              "compression_type=zstd," + option, "source.raw", "disk")
        roundtrip("disk")
    print("QCOW2 zstd clusters, extended L2, snapshots and damaged streams passed")


def chains():
    base = Path("base.raw")
    base.write_bytes(Path("source.raw").read_bytes()[:4 << 20])
    image("create", "-f", "qcow2", "-F", "raw", "-b", base, "parent", "12M")
    image("create", "-f", "qcow2", "-F", "qcow2", "-b", "parent", "child")
    original = Path("source.raw").read_bytes()
    Path("source.raw").write_bytes(base.read_bytes().ljust(len(original), b"\0"))
    parents = digest(base), digest("parent")
    run("./driver", "no-backing", "child")
    roundtrip("child")
    assert parents == (digest(base), digest("parent"))
    Path("source.raw").write_bytes(original)

    # Never traverse image-controlled directories or symlinks. Detect cycles
    # even when two different relative names refer to the same inode.
    folder = Path("untrusted")
    folder.mkdir()
    (folder / "link").symlink_to(base.resolve())
    os.link(base, folder / "file:disk")
    os.mkfifo(folder / "pipe")
    blocked = folder / "disk"
    for name in (base.resolve(), "../base.raw", "link", "file:disk", "pipe", "loop"):
        image("create", "-u", "-f", "qcow2", "-F", "raw", "-b", name, blocked, "12M")
        if name == "loop":
            os.link(blocked, folder / name)
        run("./driver", "bad", blocked)


def main():
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    flags = shlex.split(os.environ.get("ZSTD_FLAGS", ""))
    libs = shlex.split(os.environ.get("ZSTD_LIBS", ""))
    with tempfile.TemporaryDirectory() as temp:
        os.chdir(temp)
        run(*cc, *flags, "-O2", "-std=gnu11", "-Wall", "-Werror", "-I", ROOT, "-I", ROOT / "include",
            "-include", ROOT / "include/exec/poison-shared.h",
            ROOT / "tests/functional/block/block.c",
            ROOT / "block/block.c", ROOT / "block/raw.c", ROOT / "block/qcow2.c",
            ROOT / "hw/virtio/virtio.c", ROOT / "hw/block/virtio-blk.c", ROOT / "hw/core/dma.c",
            ROOT / "hw/core/event-loop.c",
            "-Wl,--wrap=fdatasync,--wrap=close", "-lz", *libs, "-o", "driver")

        source = Path("source.raw")
        source.write_bytes(b"A" * (4 * CLUSTER))
        with source.open("r+b") as f:
            rng = random.Random(0x4651)
            for i in (12, 37, 108):
                f.seek(i * CLUSTER + 512)
                f.write(bytes(rng.getrandbits(8) for _ in range(2048)))
            f.truncate(12 << 20)

        shutil.copyfile(source, "disk")
        roundtrip("disk", "raw")
        run("./driver", "close-sync", "disk")
        for mode in ("error-sync", "error-retry", "error-close"):
            failed = subprocess.run(["./driver", mode, "disk"], check=True,
                                    stderr=subprocess.PIPE, timeout=30)
            assert b"block image disk: writeback failed" in failed.stderr
        run("./driver", "magic", "disk")
        assert Path("disk").read_bytes()[:4] == b"QFI\xfb"
        for opt in ("compat=0.10", "compat=1.1", "extended_l2=on", "lazy_refcounts=on",
                    "preallocation=metadata", "cluster_size=512", "cluster_size=2097152",
                    *(f"refcount_bits={1 << i}" for i in range(7))):
            image("convert", "-f", "raw", "-O", "qcow2", "-o", opt, source, "disk")
            roundtrip("disk")
            run("./driver", "close-sync", "disk")
        compressed("zlib")
        zstd_images(bool(libs))
        chains()
        errors()
        for mode in ("writethrough", "writeback", "reuse"):
            image("create", "-f", "qcow2", "disk", "12M")
            run("./driver", mode, "disk")
            image("check", "-f", "qcow2", "disk")

        # A sparse L1 mapping above 1 TiB must survive close and reopen.
        image("create", "-f", "qcow2", "large", "2T")
        run("./driver", "high", "large")
        image("check", "-f", "qcow2", "large")
        source.write_bytes(b"")
        with source.open("r+b") as f:
            f.truncate(12 << 20)
        image("create", "-f", "qcow2", "-o", "cluster_size=512", "disk", "12M")
        roundtrip("disk", mode="grow")
    print("Raw, QCOW2 v2/v3, refcounts, compression, backing, snapshots, "
          "flushes, high offsets and invalid images passed")


if __name__ == "__main__":
    main()
