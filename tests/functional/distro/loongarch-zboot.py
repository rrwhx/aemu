#!/usr/bin/env python3
"""Wrap an unmodified LoongArch64 Linux EFI kernel in a single PT_LOAD.

Input can be the PE image itself or a Linux EFI zboot image using gzip,
xz or zstd (requires the zstd command). This skips EFI execution. AEMU
passes its own direct-boot arguments to the kernel entry point and RAM
starts at physical address zero. Secure Boot signatures are not checked.
Use a trusted distribution package and optionally --sha256.

See Linux Documentation/arch/loongarch/booting.rst, arch/loongarch/kernel/head.S
and drivers/firmware/efi/libstub/zboot-header.S. The Debian sid loong64 test
used linux-binary-7.3.8+deb14-loong64 version 7.3.8-1. SHA-256 of its
usr/lib/modules/7.3.8+deb14-loong64/vmlinuz was
5f2946fe6c35d824904d0fd4b883c656f1df8b42287195dae0b1dde60a5d8224.
"""
import argparse
import gzip
import hashlib
import lzma
from pathlib import Path
import struct
import subprocess
import zlib

LOAD_ALIGN = 4096


def check_pe(image):
    if len(image) < 64 or image[:2] != b"MZ":
        raise ValueError("expected an EFI image")
    magic, pe = struct.unpack_from("<II", image, 56)
    if magic != 0x818223CD or not 64 <= pe <= len(image) - 26:
        raise ValueError("invalid Linux EFI header")
    signature, machine = struct.unpack_from("<4sH", image, pe)
    if (signature != b"PE\0\0" or machine != 0x6264 or
            image[pe + 24:pe + 26] != b"\x0b\x02"):
        raise ValueError("expected LoongArch64 PE32+")


def kernel(image):
    check_pe(image)
    if image[4:8] != b"zimg":
        return image
    offset, size = struct.unpack_from("<II", image, 8)
    if offset < 64 or not size or offset + size > len(image):
        raise ValueError("invalid zboot payload range")
    compression = image[24:40].split(b"\0", 1)[0]
    compressed = image[offset:offset + size]
    if compression == b"zstd":
        payload = subprocess.run(["zstd", "-dc"], input=compressed,
                                 stdout=subprocess.PIPE, check=True).stdout
    elif compression == b"gzip":
        payload = gzip.decompress(compressed)
    elif compression == b"xz":
        payload = lzma.decompress(compressed)
    else:
        raise ValueError(f"unsupported zboot compression {compression!r}")
    check_pe(payload)
    return payload


def wrap(payload):
    entry, memory_size, load = struct.unpack_from("<QQQ", payload, 8)
    if (memory_size < len(payload) or load + memory_size > 1 << 64 or
            not load <= entry < load + len(payload) or entry % 4 or load % LOAD_ALIGN):
        raise ValueError("invalid LoongArch kernel layout")
    # ELF64 little-endian ET_EXEC, EM_LOONGARCH, soft float ABI version 1.
    header = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01",
                         2, 258, 1, entry, 64, 0, 0x41, 64, 56, 1, 0, 0, 0)
    segment = struct.pack("<IIQQQQQQ", 1, 7, LOAD_ALIGN, load, load, len(payload),
                          memory_size, LOAD_ALIGN)
    return (header + segment).ljust(LOAD_ALIGN, b"\0") + payload


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="Linux vmlinuz or vmlinux.efi")
    parser.add_argument("elf", type=Path, help="AEMU -kernel file")
    parser.add_argument("--sha256", help="require this SHA-256 of the input image")
    parser.add_argument("--verify", action="store_true",
                        help="compare an existing ELF to the source image")
    args = parser.parse_args()
    try:
        image = args.image.read_bytes()
        digest = hashlib.sha256(image).hexdigest()
        if args.sha256 is not None and digest != args.sha256.lower():
            raise ValueError("input SHA-256 mismatch")
        output = wrap(kernel(image))
        if args.verify:
            if args.elf.read_bytes() != output:
                raise ValueError("ELF does not match input")
        else:
            with args.elf.open("xb") as f:
                f.write(output)
        print(f"{digest}  {args.image}")
        print(f"{hashlib.sha256(output).hexdigest()}  {args.elf}")
    except (OSError, ValueError, EOFError, zlib.error, lzma.LZMAError,
            subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
