"""Construct a small linked SM100 test module without a CUDA installation."""
from pathlib import Path
import struct
import argparse

HERE = Path(__file__).resolve().parent
SHDR = struct.Struct("<IIQQQQIIQQ")
LONG_NAME = "dimensions_" + "x" * 1300


def extract(path):
    """Update only the instruction words from ptxas 12.8.93 output."""
    image = path.read_bytes()
    table, = struct.unpack_from("<Q", image, 40)
    count, index = struct.unpack_from("<HH", image, 60)
    sections = [SHDR.unpack_from(image, table + i * SHDR.size) for i in range(count)]
    names = sections[index][4]
    lines = []
    for sh in sections:
        name = image[names + sh[0]:].split(b"\0", 1)[0].decode()
        if name.startswith(".text."):
            lines.append(name[6:])
            for i in range(sh[4], sh[4]+sh[5], 16):
                lines.append(image[i:i+16].hex())
    (HERE / "direct.hex").write_text("\n".join(lines) + "\n")


def cubin():
    data = bytearray(64)
    names = bytearray(1)
    sections = [bytes(SHDR.size)]

    def add(name, payload, kind=1, flags=0, link=0, info=0, entsize=0):
        data.extend(bytes(-len(data) % 16))
        index = len(sections)
        sections.append(SHDR.pack(len(names), kind, flags, 0, len(data), len(payload),
                                  link, info, 16, entsize))
        names.extend(name.encode() + b"\0")
        if kind != 8:
            data.extend(payload)
        return index

    init = add(".nv.global.init", struct.pack("<QQ", 42, 4), flags=3)
    bss = add(".nv.global", bytes(4), 8, 3)
    strings = add(".strtab", b"\0counter\0zero\0vprintf\0ptr\0base\0", 3)
    symbols = bytes(24) + struct.pack("<IBBHQQ", 1, 17, 0, init, 0, 8)
    symbols += struct.pack("<IBBHQQ", 9, 17, 0, bss, 0, 4)
    symbols += struct.pack("<IBBHQQ", 14, 18, 0, 0, 0, 0)
    symbols += struct.pack("<IBBHQQ", 22, 17, 0, init, 8, 8)
    const = add(".nv.constant3", bytes(8), flags=2)
    symbols += struct.pack("<IBBHQQ", 26, 17, 0, const, 0, 8)
    sym = add(".symtab", symbols, 2, link=strings, entsize=24)
    pointers = add(".nv.constant4", bytes(24), flags=2)
    # Match the bank offsets in direct.hex. Include both kinds of addend:
    # ptr = &counter + 4 (implicit) and base = &ptr - 8 (explicit).
    rel = b"".join(struct.pack("<QIIq", i*8, 2, symbol, 0) for i, symbol in enumerate((3, 1, 2)))
    add(".rela.nv.constant4", rel, 4, link=sym, info=pointers, entsize=24)
    add(".rel.nv.global.init", struct.pack("<QII", 8, 2, 1), 9, link=sym, info=init, entsize=16)
    add(".rela.nv.constant3", struct.pack("<QIIq", 0, 2, 4, -8), 4, link=sym, info=const, entsize=24)
    add(".nv.info", struct.pack("<BBHII", 4, 0x11, 8, 1, 16), 0x70000000)
    code = {}
    for line in (HERE / "direct.hex").read_text().splitlines():
        if len(line) == 32:
            buf.extend(bytes.fromhex(line))
        else:
            buf = code[line] = bytearray()
    code[LONG_NAME] = code["dimensions"]
    # ptxas emits the same text for both cluster declarations.
    code["dynamic_cluster"] = code["fixed_cluster"]
    entries = {}
    for name, words in code.items():
        entries[name] = add(".text." + name, words, flags=6, info=int(name == "print_value"))
        widths = {"dimensions": (8,), LONG_NAME: (8,), "launch_info": (8,),
                  "fixed_cluster": (8,), "dynamic_cluster": (8,),
                  "globals": (4, 8)}.get(name, (8, 8))
        size = len(widths)*8
        info = struct.pack("<BBHIHH", 4, 10, 8, 0, 0x380, size)
        for i in reversed(range(len(widths))):
            info += struct.pack("<BBHIHHI", 4, 0x17, 12, 0, i, i*8, widths[i] << 18)
        info += struct.pack("<BBHIII", 4, 5, 12, 128, 1, 1)
        if name == "fixed_cluster":
            info += struct.pack("<BBHIII", 4, 0x3d, 12, 2, 2, 1)
        elif name == "dynamic_cluster":
            info += struct.pack("<BBHI", 4, 0x3f, 4, 4)  # .maxclusterrank 4
            info += struct.pack("<BBH", 1, 0x3e, 0)    # .explicitcluster
        add(".nv.info." + name, info, 0x70000000)
        add(".nv.constant0." + name, bytes(0x380 + size), flags=2)
    shstr = add(".shstrtab", bytes(names) + b".shstrtab\0", 3)
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\x02\x01\x01A", 2, 190, 1, 0,
                     0, len(data), 0x600640a, 64, 0, 0, SHDR.size, len(sections), shstr)
    return bytes(data) + b"".join(sections), entries


def fatbin(image):
    records = bytearray()
    for arch in (90, 100):
        payload = bytearray(image)
        payload[49] = arch
        header = bytearray(64)
        struct.pack_into("<HHIQ", header, 0, 2, 0x101, 64, len(payload))
        struct.pack_into("<I", header, 28, arch)
        records.extend(header + payload)
    return struct.pack("<IHHQ", 0xba55ed50, 1, 16, len(records)) + records


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--extract", type=Path, help="refresh direct.hex from assembled direct.ptx")
    action.add_argument("--output", type=Path, help="write the test module")
    args = parser.parse_args()
    if args.extract:
        extract(args.extract)
    else:
        args.output.write_bytes(cubin()[0])
