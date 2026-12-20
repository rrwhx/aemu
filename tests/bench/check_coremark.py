"""Check the 2K CoreMark validation workload independently of its scoring interval."""
from pathlib import Path
import re
import sys


def coremark_ok(output, iterations):
    count = re.search(rb"^Iterations\s*:\s*(\d+)\s*$", output, re.M)
    crcs = dict(re.findall(rb"^(?:\[0\])?(\w*crc\w*)\s*:\s*(0x[0-9a-f]{4})\s*$", output, re.M))
    expected = {b"seedcrc": b"0x18f2", b"crclist": b"0xe3c1",
                b"crcmatrix": b"0x0747", b"crcstate": b"0x8d84"}
    # Only the final CRC depends on the iteration count.
    if iterations == 1000:
        expected[b"crcfinal"] = b"0x26c2"
    return count is not None and int(count[1]) == iterations and expected.items() <= crcs.items()


if __name__ == "__main__":
    if not coremark_ok(Path(sys.argv[1]).read_bytes(), int(sys.argv[2])):
        sys.exit("CoreMark iteration count or CRC mismatch")
    print(f"CoreMark passed {sys.argv[2]} iterations and CRC checks")
