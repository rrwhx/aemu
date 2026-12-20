#!/usr/bin/env python3
"""Format or check non-derived AEMU C sources with .clang-format."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
EXTENSIONS = (".c", ".h", ".cc")
# Third-party or generated test files outside docs/qemu-derived-files.md.
THIRD_PARTY_FILES = {
    "hw/accel/mi300x/opcodes.h",
    "include/linux/virtio_rtc.h",
    "include/qemu/units.h",
    "linux-user/riscv/hwprobe.h",
    "tests/functional/accelerator/ethos-u65-kernels.h",
    "tests/functional/accelerator/mi300x-kernels.h",
    "tests/functional/b200/samples.h",
}
THIRD_PARTY_DIRS = (
    "hw/accel/wormhole/ttsim/",
    "tests/functional/b200/nvidia/",
    "tests/functional/tt-metal/",
)


def excluded_paths():
    manifest = json.loads((ROOT / "scripts/qemu-sources.json").read_text())
    paths = set(manifest["files"])
    text = (ROOT / "docs/qemu-derived-files.md").read_text().split("## Boundary", 1)[0]
    for line in text.splitlines():
        match = re.match(r"^(?:-\s+|\|\s*)`([^`]+)`", line)
        if match:
            paths.add(match.group(1))
    paths.update(THIRD_PARTY_FILES)
    return paths


def tracked_sources(parser):
    patterns = [f"*{extension}" for extension in EXTENSIONS]
    patterns.append("tests/*.c.inc")
    try:
        # An archive unpacked under another checkout inherits its Git root.
        top = subprocess.check_output(["git", "rev-parse", "--show-toplevel"], cwd=ROOT,
                                      text=True, stderr=subprocess.DEVNULL)
        if Path(top.rstrip("\n")).resolve() != ROOT:
            parser.error("expected an AEMU Git checkout, or specify source files explicitly")
        output = subprocess.check_output(["git", "ls-files", "-z", "--", *patterns], cwd=ROOT)
    except (FileNotFoundError, subprocess.CalledProcessError):
        parser.error("cannot list tracked sources, specify source files explicitly")
    return [path for path in output.decode().split("\0") if path and (ROOT / path).is_file()]


def normalize(path, parser):
    if not path.is_absolute():
        path = Path.cwd() / path
    try:
        relative = path.resolve().relative_to(ROOT).as_posix()
    except ValueError:
        parser.error(f"{path}: outside the repository")
    if not (ROOT / relative).is_file():
        parser.error(f"{path}: not a file")
    return relative


def check(files, clang_format):
    bad = set()
    for start in range(0, len(files), 128):
        result = subprocess.run(
            [clang_format, "--dry-run", "--Werror", *files[start:start + 128]],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        if not result.returncode:
            continue
        found = {
            match.group(1)
            for line in result.stderr.splitlines()
            if (match := re.match(r"^([^:]+):\d+:\d+: error: code should be clang-formatted", line))
        }
        if not found:
            sys.stderr.write(result.stderr)
            return result.returncode or 1
        bad.update(found)
    if bad:
        for path in sorted(bad):
            print(path, file=sys.stderr)
        print(f"{len(bad)} file(s) need formatting; run: python3 scripts/format.py", file=sys.stderr)
        return 1
    print(f"Checked {len(files)} file{'s' if len(files) != 1 else ''}.")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="*", type=Path,
                        help="files to format (default: all tracked non-derived C sources)")
    parser.add_argument("--check", action="store_true",
                        help="report files that need formatting without changing them")
    parser.add_argument("--clang-format", default="clang-format",
                        help="clang-format executable (default: clang-format)")
    args = parser.parse_args()

    excluded = excluded_paths()
    if args.files:
        candidates = [normalize(path, parser) for path in args.files]
    else:
        candidates = tracked_sources(parser)

    files = set()
    for path in candidates:
        if path in excluded or path.startswith(THIRD_PARTY_DIRS):
            if args.files:
                print(f"Skipping derived or third-party file: {path}", file=sys.stderr)
            continue
        files.add(path)
    files = sorted(files)

    if not files:
        if not args.files:
            parser.error("no tracked non-derived C sources found")
        print("No non-derived C sources to format.")
        return 0
    try:
        if args.check:
            return check(files, args.clang_format)
        for start in range(0, len(files), 128):
            result = subprocess.run([args.clang_format, "-i", *files[start:start + 128]], cwd=ROOT)
            if result.returncode:
                return result.returncode
        print(f"Formatted {len(files)} file{'s' if len(files) != 1 else ''}.")
        return 0
    except FileNotFoundError:
        print(f"{args.clang_format}: command not found", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
