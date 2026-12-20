#!/usr/bin/env python3
"""Run the same freestanding accelerator workload on each AEMU system board."""
import argparse
from pathlib import Path
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "frontend"))
from frontend_common import ARCHITECTURES, ROOT, guest_toolchain, run
sys.path.insert(0, str(HERE.parent / "cuda"))
from fixture import cubin as direct_module

DEVICES = ("mi300x-mmio", "wormhole-mmio", "ethos-u65-mmio", "wormhole-mmio")


def build(arch, path, *, pci=None, cubin=None):
    prefix, cc = guest_toolchain(arch, fixture=True)
    flags = {
        "i386": [],
        "x86_64": ["-mgeneral-regs-only"],
        "riscv64": ["-mcmodel=medany"],
        "loongarch64": [],
        "aarch64": ["-mgeneral-regs-only"],
    }[arch]
    if pci:
        flags.extend(["-DTEST_PCI", f"-DTEST_{pci.upper()}_PCI"])
    if pci == "b200":
        image, entries = direct_module()
        images = {"direct": image}
        flags.extend([f"-DGLOBALS_SECTION={entries['globals']}",
                      f"-DLAUNCH_INFO_SECTION={entries['launch_info']}"])
        if cubin:
            images["module"] = cubin.read_bytes()
            flags.append("-DB200_CUBIN")
        asm = path / "modules.S"
        with asm.open("w") as out:
            print(".section .rodata", file=out)
            for name, data in images.items():
                (path / f"{name}.cubin").write_bytes(data)
                print(f'.balign 256\n.global {name}_begin, {name}_end\n'
                      f'{name}_begin:\n.incbin "{name}.cubin"\n{name}_end:', file=out)
        flags.extend(["-Wa,-I," + str(path), asm])
    addr = {"riscv64": 0x80200000, "aarch64": 0x40080000}.get(arch, 0x200000)
    elf = path / f"{arch}.elf"
    run([*cc, *flags, "-Wall", "-Werror", "-O2", "-ffreestanding", "-fno-tree-vectorize",
         "-fno-stack-protector", "-fno-pie", "-nostdlib", "-static", "-no-pie",
         f"-Wl,--defsym=LOAD_ADDR={addr:#x},--build-id=none", "-T", HERE / "guest.ld",
         "-I", ROOT / "include", HERE / "start.S", HERE / "guest.c", "-o", elf], 0)
    if arch == "aarch64":
        image = path / "Image"
        run([prefix + "objcopy", "-O", "binary", elf, image], 0)
        return image
    return elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--arch", choices=ARCHITECTURES, action="append")
    parser.add_argument("--b200-cubin", type=Path, help="also run b200/assemble.py's linked module")
    args = parser.parse_args()
    build_dir = args.build_dir.resolve()
    devices = [opt for name in DEVICES for opt in ("-device", name)]
    with tempfile.TemporaryDirectory(dir=build_dir) as path:
        for arch in args.arch or ARCHITECTURES:
            emu = build_dir / f"aemu-system-{arch}"
            image = build(arch, Path(path))
            command = [emu, "-m", "64M", "-kernel", image, *devices]
            for flags in ([], ["-icount", "shift=3,sleep=off"]):
                run([*command, *flags], 0, b"AEMU_ACCEL_OK\n", stdout=True)
            slots = {"i386": 4, "x86_64": 4, "loongarch64": 7}.get(arch, 8)
            overflow = command + ["-device", "virtio-rng-mmio"] * (slots + 1 - len(DEVICES))
            run(overflow, 2 if slots == 8 else 1, b"VirtIO devices")
            print(f"{arch}: accelerator compute, DMA, IRQ, reset and isolation passed")

            for name in ("wormhole", "mi300x", "b200", "gb100"):
                module = args.b200_cubin if name == "b200" else None
                pci_image = build(arch, Path(path), pci=name, cubin=module)
                command = [emu, "-m", "64M", "-kernel", pci_image, "-device", name + "-pci"]
                if name == "gb100":
                    command[-1] += ",vram=8G"
                if name == "wormhole":
                    command += ["-device", "wormhole-mmio"]
                    if arch != "i386":
                        command += ["-device", "wormhole-pci"]
                if name == "b200":
                    command += ["-device", "b200-mmio"]
                marker = f"AEMU_{name.upper()}_PCI_OK\n".encode()
                for flags in ([], ["-icount", "shift=3,sleep=off"]):
                    proc = run([*command, *flags], 0, marker, stdout=True)
                    if module and b"AEMU_B200_CUBIN_OK\n" not in proc.stdout:
                        raise SystemExit(f"{arch}: B200 module did not complete")
                if name == "gb100":
                    print(f"{arch}: GB100 ReBAR, requester control, high VRAM, FLR and MSI passed")
                else:
                    print(f"{arch}: {name} PCIe BARs, queues, DMA, interrupts and compute passed")


if __name__ == "__main__":
    main()
