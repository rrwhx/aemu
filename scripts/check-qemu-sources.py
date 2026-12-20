#!/usr/bin/env python3
"""Check vendored sources against the recorded QEMU revision."""

import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu-src", type=Path,
                        help="verify the files against the pinned commit in this Git checkout")
    args = parser.parse_args()
    directory = Path(__file__).resolve().parent
    manifest = json.loads((directory / "qemu-sources.json").read_text())
    revision = manifest["revision"]
    failed = False
    for path, source in manifest["files"].items():
        try:
            data = (directory.parent / path).read_bytes()
        except OSError as err:
            print(err, file=sys.stderr)
            failed = True
            continue
        if hashlib.sha256(data).hexdigest() != source.get("local_sha256", source["sha256"]):
            print(f"{path}: does not match the recorded checksum", file=sys.stderr)
            failed = True
        if args.qemu_src:
            name = f"{revision}:{source['upstream']}"
            result = subprocess.run(["git", "-C", args.qemu_src, "show", name],
                                    capture_output=True)
            if result.returncode:
                print(result.stderr.decode(errors="replace").strip(), file=sys.stderr)
                failed = True
            elif hashlib.sha256(result.stdout).hexdigest() != source["sha256"]:
                print(f"{path}: QEMU {name} does not match the recorded upstream checksum", file=sys.stderr)
                failed = True
    if not failed:
        print(f"Verified {len(manifest['files'])} QEMU files at {revision}")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
