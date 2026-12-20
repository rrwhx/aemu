#!/usr/bin/env python3
"""Test the host CUDA interfaces without CUDA libraries or a GPU."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from fixture import cubin, fatbin, LONG_NAME, SHDR


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--cubin", type=Path, help="also exercise assembled direct.ptx")
    args = parser.parse_args()
    build = args.build_dir.resolve()
    tool = build / "aemu-cuda"
    tests = build / "obj/common/tests"

    def run(*argv, fail=False, env=None):
        p = subprocess.run(argv, capture_output=True, text=True, timeout=15, env=env)
        if p.returncode != int(fail):
            raise SystemExit(f"{argv[0]} returned {p.returncode}: {p.stderr}")
        return p.stderr if fail else p.stdout

    def launch(name, *params, grid=1, block=1, shared=0, stdout=""):
        command = [tool, image, "--run", name, "--grid", str(grid), "--block", str(block)]
        command.extend(["--shared", str(shared)])
        results = []
        for i, value in enumerate(params):
            path = tmp / f"arg{i}"
            if isinstance(value, bytes):
                path.write_bytes(value)
                spec = f"in={path}"
            else:
                spec = f"out={value}:{path}"
                results.append(path)
            command.extend(["--arg", spec])
        assert run(*command) == stdout
        return [p.read_bytes() for p in results]

    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        profile = Path(__file__).resolve().parents[1] / "b200/profile.py"
        old, new = tmp / "old", tmp / "new"
        row = ("gb100 profile entry=0x100 crc=12345678 host_ns=1000 issued=2 split=0 "
               "loads=0 stores=0 read_bytes=0 written_bytes=0 tensor_macs=0 ADD=2\n")
        old.write_text(row)
        new.write_text(row.replace("0x100", "0x200").replace("ns=1000", "ns=1100"))
        cmd = (sys.executable, profile, new, "--baseline", old, "--max-slowdown")
        assert "speedup" in run(*cmd, "15")
        assert "slowdown" in run(*cmd, "5", fail=True)
        new.write_text(row.replace("ADD=2", "MOV=2"))
        assert "workload differs" in run(*cmd, "20", fail=True)
        data, entries = cubin()
        image, fat = tmp / "probe.cubin", tmp / "probe.fatbin"
        image.write_bytes(data)
        fat.write_bytes(fatbin(data))
        listing = run(tool, fat, "--coverage")
        assert LONG_NAME in listing and "launch_info params=8" in listing
        assert "static-decode=376/376" in listing
        assert f"[{entries['globals']}] globals params=16" in listing
        assert struct.unpack("<6I", launch(LONG_NAME, 24, grid="3,2,1", block="8,2,4")[0]) == (
            8, 2, 4, 3, 2, 1)
        # Globals change on each launch. Replays must restore the initial
        # state and verify the final bytes without the original module.
        snapshot, result = tmp / "globals.grid", tmp / "globals.out"
        record = [tool, image, "--run", "globals", "--capture", snapshot,
                  "--arg", "u32=7", "--arg", f"out=12:{result}"]
        run(*record)
        assert struct.unpack("<3I", result.read_bytes()) == (49, 0, 7)
        original = snapshot.read_bytes()
        assert not (snapshot.stat().st_mode & 0o077)
        assert "rejected" in run(*record, fail=True)
        assert snapshot.read_bytes() == original
        image.unlink()
        assert "Replay matched" in run(tool, "--replay", snapshot, "--repeat", "3")
        image.write_bytes(data)
        # The v1 shape flags follow the magic, limits, entry and dimensions.
        flags = bytearray(original)
        flags[76] = 2
        for invalid in (original[:20], original[:-1], original + b"x", flags):
            snapshot.write_bytes(invalid)
            assert "invalid or incomplete" in run(tool, "--replay", snapshot, fail=True)
        changed = bytearray(original)
        offset = original.rindex(result.read_bytes())
        changed[offset] ^= 1
        snapshot.write_bytes(changed)
        assert "output mismatch" in run(tool, "--replay", snapshot, fail=True)

        # An output symlink can start out dangling and resolve to the newly
        # written snapshot after dispatch. It must never truncate the file.
        target, alias = tmp / "alias.grid", tmp / "link"
        alias.symlink_to(target)
        assert "aliases capture" in run(tool, image, "--run", "dimensions",
                                        "--arg", f"out=24:{alias}", "--capture", target, fail=True)
        assert "Replay matched" in run(tool, "--replay", target)

        # The last CTA lives beyond the first two captured output pages.
        snapshot = tmp / "multi.grid"
        run(tool, image, "--run", "launch_info", "--grid", "257", "--capture", snapshot,
            "--arg", f"out={257*32}:{result}")
        assert "checked_bytes=8224" in run(tool, "--replay", snapshot)
        # The first five stores can reuse a small mapping. Its last
        # word must not extend into the allocation's alignment padding.
        missing = tmp / "missing.grid"
        assert "CUDA_ERROR_ILLEGAL_ADDRESS" in run(tool, image, "--run", "dimensions",
                                                 "--arg", f"out=20:{tmp}/short",
                                                 "--capture", missing, fail=True)
        assert not missing.exists()
        assert "CUDA_ERROR_INVALID_VALUE" in run(tool, image, "--run", "dimensions", "--block",
                                                "129", "--arg", f"out=24:{tmp}/bad", fail=True)
        for major in (12, 13):
            print(run(tests / f"cuda-runtime{major}", fat), end="")
        graph = tmp / "graph.grid"
        # Valid ELF layout with the section table before the payload.
        off, = struct.unpack_from("<Q", data, 40)
        count, = struct.unpack_from("<H", data, 60)
        length = SHDR.size * count
        assert off + length == len(data)
        front = bytearray(data[:64] + data[off:] + data[64:off])
        struct.pack_into("<Q", front, 40, 64)
        for i in range(1, count):
            header = 64 + i * SHDR.size
            struct.pack_into("<Q", front, header + 24, SHDR.unpack_from(front, header)[4] + length)
        reordered = tmp / "front.cubin"
        reordered.write_bytes(front)
        print(run(tests / "cuda-api", image, fat, graph, reordered), end="")
        assert "Replay matched" in run(tool, "--replay", graph)
        corrupt = tmp / "broken"
        for raw in [data[:60], data[:-1], fat.read_bytes()[:-1], b"not a module"]:
            corrupt.write_bytes(raw)
            assert "CUDA_ERROR_INVALID_IMAGE" in run(tool, corrupt, fail=True)
        # The toolkit is optional. A valid PTX fallback should reach the
        # assembler, while malformed blocks must fail before invoking it.
        def ptx_fatbin(payload, size):
            header = bytearray(64)
            struct.pack_into("<HHIQI", header, 0, 1, 0x101, len(header), len(payload), len(payload))
            struct.pack_into("<I", header, 28, 100)
            struct.pack_into("<I", header, 40, 0x2000)
            struct.pack_into("<Q", header, 56, size)
            return struct.pack("<IHHQ", 0xba55ed50, 1, 16, len(header) + len(payload)) + header + payload

        env = dict(os.environ, AEMU_CUDA_PTXAS=str(tmp / "missing-ptxas"))
        # Four literals, a four-byte match and five final literals.
        corrupt.write_bytes(ptx_fatbin(b"\x40//ab\x04\x00\x50text\n", 13))
        assert "CUDA_ERROR_FILE_NOT_FOUND" in run(tool, corrupt, fail=True, env=env)
        for block in (b"\x00\0\0", b"\xf0\xff", b"\x10a\x02\x00", b"\x1fa\x01\x00\xff"):
            corrupt.write_bytes(ptx_fatbin(block, 16))
            assert "CUDA_ERROR_INVALID_IMAGE" in run(tool, corrupt, fail=True, env=env)
        # Neither an unknown relocation nor an out-of-range symbol may
        # quietly turn into a zero GPU pointer.
        table, = struct.unpack_from("<Q", data, 40)

        def section(name):
            count, names = struct.unpack_from("<HH", data, 60)
            strings = SHDR.unpack_from(data, table + names*SHDR.size)[4]
            for i in range(count):
                sh = SHDR.unpack_from(data, table + i*SHDR.size)
                if data.startswith(name + b"\0", strings + sh[0]):
                    return sh[4]
            raise AssertionError(name)

        rel = section(b".rela.nv.constant4")
        for offset, value in ((rel+8, 0xffff), (rel+12, 0xffff), (rel+16, 1),
                              (section(b".rel.nv.global.init"), 9),
                              (section(b".nv.global.init")+8, 17),
                              (section(b".rela.nv.constant3")+16, -9)):
            raw = bytearray(data)
            struct.pack_into("<i", raw, offset, value)
            corrupt.write_bytes(raw)
            assert "CUDA_ERROR_NOT_SUPPORTED" in run(tool, corrupt, fail=True)
        corrupt.write_bytes(data.replace(b"vprintf\0", b"unknown\0"))
        assert "CUDA_ERROR_NOT_SUPPORTED" in run(tool, corrupt, fail=True)

        # A decode gap and a module rejected by the loader are distinct.
        report = [sys.executable, Path(__file__).with_name("coverage.py"), "--build-dir", build]
        assert "missing=0" in run(*report, tmp)
        assert "CUDA_ERROR_NOT_SUPPORTED" in run(*report, image, corrupt, fail=True)
        raw = bytearray(data)
        struct.pack_into("<QQ", raw, section(b".text.globals"), 0, 0)
        corrupt.write_bytes(raw)
        fault = tmp / "fault.grid"
        assert "CUDA_ERROR_ILLEGAL_INSTRUCTION" in run(
            tool, corrupt, "--run", "globals", "--capture", fault,
            "--arg", "u32=7", "--arg", f"out=12:{result}", fail=True)
        assert "reproduced error=3" in run(tool, "--replay", fault)
        partial = subprocess.run([*report, image, corrupt], capture_output=True, text=True, timeout=15)
        assert partial.returncode == 1 and "partial=1" in partial.stdout and "missing=1" in partial.stdout
        assert "globals params=" in partial.stdout

        raw = bytearray(data)
        raw[49] = 90
        corrupt.write_bytes(raw)
        assert "CUDA_ERROR_NO_BINARY_FOR_GPU" in run(tool, corrupt, fail=True)

        for image in ([image, args.cubin] if args.cubin else [image]):
            records, = launch("fixed_cluster", 8 * 16, grid="4,2,1")
            for i, record in enumerate(struct.iter_unpack("<4I", records)):
                y, x = divmod(i, 4)
                assert record == (1, 2 * y + x % 2, 4, x // 2)
            for shared in (0, 1025, 8192):
                records, = launch("launch_info", 16 * 32, grid=16, shared=shared)
                for sm, limit, dynamic, total, used, reserved, grid in struct.iter_unpack("<6IQ", records):
                    assert grid == 1
                    assert sm < limit == 8 and reserved == 1024
                    assert dynamic == shared and total == (shared + 127) // 128 * 128
                    assert used == total + reserved

            message = "".join(f"id={i} 123456789 %\n" for i in range(4))
            counts, = launch("print_value", b"id=%u %llx %%\n\0", 16, block=4, stdout=message)
            assert struct.unpack("<4i", counts) == (2, 2, 2, 2)
            for fmt in (b"unknown %n\0", b"%d %lld %u\0", b"unterminated"):
                assert launch("print_value", fmt, 4) == [struct.pack("<i", -2)]

            # Packed source values are different when interpreted as bytes,
            # IEEE half and bfloat16 pairs. Include products with negative bytes.
            src = struct.pack("<4I", 0x3f803f80, 0x40804080, 0x3f803f80, 0)
            words = struct.unpack("<8I", launch("packed", src, 32)[0])
            assert words[0] == 0x3f803f80 + 2 * (63*64 + 128*128)
            assert words[1] == words[0]
            for offset, kind in ((2, "e"), (5, "bf16")):
                def convert(bits):
                    return struct.unpack("<e", struct.pack("<H", bits))[0] if kind == "e" else \
                        struct.unpack("<f", struct.pack("<I", bits << 16))[0]
                x, y = convert(0x3f80), convert(0x4080)
                for i, ref in enumerate([x+y, x*y, x*y+x]):
                    assert words[offset+i] == (words[offset+i] & 0xffff)*0x10001
                    assert convert(words[offset+i] & 0xffff) == ref
            different = struct.pack("<4I", 0x80808080, 0x01010101, 0, 0)
            assert struct.unpack("<2i", launch("packed", different, 32)[0][:8]) == (-512, 512)

            state, old = launch("atomics", 32, 32)
            assert struct.unpack("<fIQQQ", state) == (1.5, 0, 0x100000004, 19, 0)
            assert old == bytes(32)
            # An initialized target exercises the successful 64-bit CAS.
            initial = struct.pack("<fIQQQ", 2.0, 0, 1, 7, 4)
            old, = launch("atomics", initial, 32)
            assert old == initial

            def left(row, k):
                return (row*7 + k*3) % 29 - 14

            def right(k, col):
                return (col*9 - k*5) % 31 - 15

            matrix = bytearray(1024)
            for lane in range(32):
                for i in range(16):
                    row = lane//4 + (i//4 % 2)*8
                    k = (lane%4)*4 + i%4 + (i//8)*16
                    matrix[lane*16+i] = left(row, k) & 255
                for i in range(8):
                    k = (lane%4)*4 + i%4 + (i//4)*16
                    matrix[512+lane*16+i] = right(k, lane//4) & 255
            actual = struct.unpack("<128i", launch("mma_i8", bytes(matrix), 512, block=32)[0])
            for index, value in enumerate(actual):
                lane, i = divmod(index, 4)
                row, col = lane//4 + (i//2)*8, (lane%4)*2 + i%2
                assert value == sum(left(row, k)*right(k, col) for k in range(32))
    print("CUDA CLI, fatbins, relocations, vprintf, packed math, IMMA and atomic checks passed")


if __name__ == "__main__":
    main()
