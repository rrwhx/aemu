#!/usr/bin/env python3
"""Check the common CLI and Linux-user ABI on the selected targets."""
import argparse
from pathlib import Path
import tempfile

from check_build import check_build_options
from check_checkpoint import check_reference_modes
from check_cli import check_cli
from check_core import check_core_libraries
from check_devices import (
    check_clock_and_console, check_local_share, check_machine_devices, check_shared_helpers,
    check_system_tlb, check_virtio_9p, check_virtio_blk, check_virtio_rtc,
)
from check_headers import check_headers
from check_linux_user import check_linux_user
from check_riscv import check_riscv_pmp_reset
from check_target import check_target
from check_x86 import check_x86_rmw_faults
from frontend_common import ARCHITECTURES, ROOT, guest_toolchain


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build",
                        help="emulator output directory (default: build/)")
    parser.add_argument("--arch", choices=ARCHITECTURES, action="append",
                        help="test one architecture (repeatable, default all)")
    parser.add_argument("--plugins", action="store_true", help="require the portable trace plugin")
    parser.add_argument("--stat", action="store_true", help="require execution statistics")
    parser.add_argument("--require-reference", action="store_true",
                        help="require and test aemu_ref.so")
    args = parser.parse_args()
    targets = tuple(dict.fromkeys(args.arch or ARCHITECTURES))
    library = args.build_dir / "aemu_ref.so"
    if args.require_reference and not library.is_file():
        parser.error(f"missing required reference library {library}")
    with tempfile.TemporaryDirectory() as temp:
        tmp = Path(temp)
        for arch in targets:
            user = (args.build_dir / f"aemu-{arch}").resolve()
            kernel = (args.build_dir / f"aemu-system-{arch}").resolve()
            check_cli(user, kernel, arch, tmp)
            prefix, cc = guest_toolchain(arch, fixture=True)
            check_target(user, kernel, cc, prefix, arch, tmp, args)
            check_linux_user(user, kernel, cc, prefix, arch, tmp, args)

        check_headers(tmp)
        check_clock_and_console(tmp)
        check_system_tlb(tmp)
        check_shared_helpers(tmp)
        check_virtio_blk(tmp)
        check_machine_devices(tmp)
        check_local_share(tmp)
        check_virtio_9p(tmp)
        check_virtio_rtc(tmp)
        check_build_options(tmp)
        print("build options: unsupported mode, rebuild and incremental queries passed")
        check_core_libraries(args.build_dir, tmp, targets)
        if "riscv64" in targets:
            check_riscv_pmp_reset(tmp)
        for arch in targets:
            if arch in ("i386", "x86_64"):
                check_x86_rmw_faults(args.build_dir, tmp, arch)
        if "loongarch64" in targets and library.is_file():
            check_reference_modes(library.resolve(), tmp)


if __name__ == "__main__":
    main()
