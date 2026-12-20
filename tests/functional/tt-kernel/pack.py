#!/usr/bin/env python3
"""Extract TT-Metalium 0.84.0 Wormhole firmware and example device kernels."""

import argparse
from pathlib import Path
import struct

# dev_mem_map.h: firmware entry, L1 staging area for private initialized data.
CORES = (
    ("brisc", 0x3B20, 0x8A80),
    ("ncrisc", 0x5960, 0x9A80),
    ("trisc0", 0x6160, 0xAA80),
    ("trisc1", 0x6760, 0xB280),
    ("trisc2", 0x6D60, 0xBA80),
)


def load(path):
    """Return the file-backed parts of the text and local-data PT_LOADs."""
    image = path.read_bytes()
    if image[:7] != b"\x7fELF\x01\x01\x01" or struct.unpack_from("<H", image, 18)[0] != 243:
        raise ValueError(f"expected a little-endian RISC-V ELF32 in {path}")
    entry, phoff = struct.unpack_from("<II", image, 24)
    size, count = struct.unpack_from("<HH", image, 42)
    segments = []
    for index in range(count):
        kind, offset, _, address, length, memsz, flags, _ = struct.unpack_from(
            "<8I", image, phoff + index * size
        )
        if kind != 1:
            continue
        if length > memsz or offset + length > len(image) or (length | address) % 4:
            raise ValueError(f"invalid load segment in {path}")
        segments.append((address, image[offset : offset + length], flags))
    if (len(segments) != 2 or segments[0][0] != entry or not segments[0][1]
            or segments[0][2] != 5 or segments[1][2] != 6):
        raise ValueError(f"unexpected TT-Metalium segment layout in {path}")
    return entry, segments[0][1], segments[1][0], segments[1][1]


def kernel(cache, example, name, core):
    compute = core.startswith("trisc")
    header = "chlkc_math.cpp" if compute else "kernel_includes.hpp"
    category = "compute" if compute else "dataflow"
    suffix = f'/{example}/kernels/{category}/{name}.cpp"'
    matches = [p.parent for p in (cache / "kernels" / name).glob(f"*/{header}")
               if suffix in p.read_text()]
    if len(matches) != 1:
        raise ValueError(f"expected one {example}/{name} in {cache}, found {len(matches)}; "
                         "generate both examples in a fresh build directory")
    # Only NCRISC copies the kernel to instruction RAM instead of executing in place.
    filename = core + (".elf" if core == "ncrisc" else ".elf.xip.elf")
    path = matches[0] / core / filename
    entry, text, addr, data = load(path)
    if addr != entry + len(text) or len(text) + len(data) > 0x4000:
        raise ValueError(f"unexpected contiguous kernel layout in {path}")
    return text + data


def words(data):
    for i in range(0, len(data), 32):
        print("".join(f"0x{word:08x}," for (word,) in struct.iter_unpack("<I", data[i:i+32])))


def program(cache, example, brisc, ncrisc, trisc):
    print(f"static const struct kernel {example}[] = {{")
    for (core, _, _), name in zip(CORES, (brisc, ncrisc, trisc, trisc, trisc)):
        data = kernel(cache, example, name, core)
        print(f"{{ {len(data)}, (const uint32_t[]) {{")
        words(data)
        print("} },")
    print("};")


def pack(cache):
    if not (cache / "firmware").is_dir():
        builds = list(cache.glob("tt-metal-cache*/firmware"))
        if len(builds) != 1:
            raise ValueError(f"select one TT-Metalium cache build under {cache}")
        cache = builds[0].parent
    # A single JAL x0 to the BRISC reset vector, as installed by the host HAL.
    print("static const uint32_t firmware[] = { [0] = 0x3210306f,")
    for core, entry, scratch in CORES:
        path = cache / "firmware" / core / f"{core}.elf"
        pc, text, addr, data = load(path)
        if pc != entry or addr != 0xFFB00000 or len(data) > 0x800:
            raise ValueError(f"unsupported firmware address map in {path}")
        print(f"[{entry} / 4] =")
        words(text)
        if data:
            print(f"[{scratch} / 4] =")
            words(data)
    print("};")
    program(cache, "eltwise_binary", "read_tiles", "write_tile", "tiles_add")
    program(cache, "matmul_single_core", "writer_single_core_mm", "reader_single_core_mm", "mm")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cache", type=Path)
    args = parser.parse_args()
    try:
        pack(args.cache)
    except (OSError, struct.error, ValueError) as error:
        parser.error(str(error))
