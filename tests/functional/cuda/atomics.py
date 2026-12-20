"""Validate NVIDIA's simpleAtomicIntrinsics output on the host and in Linux."""
from pathlib import Path
import re
import sys


def check_atomics(text):
    if "Atomic vs. non-atomic operations" not in text:
        if "simpleAtomicIntrinsics completed, returned OK" not in text:
            raise SystemExit("No atomic test results")
        return 1

    # CUDA 13 prints an unconditional success message even on wrong answers.
    # The three intentionally racy rows have no required numerical result.
    seen = set()
    mode = None
    for line in text.splitlines():
        section = re.match(r"\[(add|max|CAS)\]", line)
        if section:
            mode = section[1]
        row = re.match(r"(atomic(?:Add|Max|CAS)|cuda::(?:std::)?atomic_ref::).*\{([^}]*)\}", line)
        if not row:
            continue
        api = "intrinsic" if row[1].startswith("atomic") else row[1]
        key = mode, api
        expected = list(range(999990, 1000000)) if mode == "max" else [100000] * 10
        if not mode or key in seen or row[2].split() != list(map(str, expected)):
            raise SystemExit(f"Invalid atomic result for {mode} {api}: {row[2].strip()}")
        seen.add(key)
    if len(seen) != 9:
        raise SystemExit(f"Expected nine atomic results, found {len(seen)}")
    return 12


if __name__ == "__main__":
    print(check_atomics(Path(sys.argv[1]).read_text(errors="replace")))
