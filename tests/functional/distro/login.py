#!/usr/bin/env python3
"""Time a serial root login and clean poweroff on a trusted disposable guest."""
import argparse
from functools import partial
import getpass
from pathlib import Path
import shlex
import sys

from disk import boot_command

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from bench.boot import LOGIN, measure


def root_login(password, expect, send):
    expect("login", LOGIN)
    send(b"root\r")
    expect("password", rb"Password: ")
    send(password + b"\r")
    expect("shell", rb"root@[^\r\n]{1,240}# ")
    # Split the marker so the shell's input echo cannot satisfy the check.
    send(b"""test "$(id -u)" = 0 && echo AEMU_ROOT_''OK && poweroff\r""")
    expect("uid_zero", rb"AEMU_ROOT_OK\r*\n")
    expect("powerdown", rb"reboot: Power down")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=("x86_64", "i386", "aarch64", "loongarch64", "riscv64"))
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--initrd", type=Path)
    parser.add_argument("--bios", default="/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin")
    parser.add_argument("--partition", type=int, default=1, help="root partition, 0 for a bare filesystem")
    parser.add_argument("--timeout", type=int, default=1200)
    args = parser.parse_args()
    if args.timeout <= 0 or args.partition < 0:
        parser.error("invalid partition or timeout")
    command = boot_command(args.arch, args.image, args.partition, args.kernel, args.initrd,
                           args.bios, build_dir=args.build_dir, rng=False, rootwait=False)
    command += ["-monitor", "none"]
    print(shlex.join(command), flush=True)
    password = getpass.getpass("Guest root password: ").encode()
    measure(command, args.timeout, partial(root_login, password))


if __name__ == "__main__":
    main()
