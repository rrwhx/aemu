#!/usr/bin/env python3
"""Linux NVMe passthrough and block I/O alongside both VirtIO transports."""

from pathlib import Path
import subprocess
import sys
import tempfile


def fixture(path, marker):
    path.write_bytes(marker)
    with path.open("r+b") as image:
        image.truncate(8 << 20)
    return "file=" + str(path).replace(",", ",,")


def check(out, command, console, timeout, legacy):
    log = out / ("nvme-intx.log" if legacy else "nvme.log")
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        root = Path(tmp)
        rw, ro = root / "nvme, writable.raw", root / "nvme-ro.raw"
        rw_opts = fixture(rw, b"NVMe writable")
        ro_opts = fixture(ro, b"NVMe readonly")
        ro.chmod(0o444)
        pci = fixture(root / "pci.raw", b"VirtIO PCI disk")
        mmio = fixture(root / "mmio.raw", b"VirtIO MMIO disk")
        mode = " pci=nomsi" if legacy else ""
        expected_irq = "INTX" if legacy else "MSIX"
        args = [*command, "-device", f"nvme-pci,{rw_opts},serial=AEMU-test-1234567890",
                "-device", f"nvme-pci,{ro_opts},readonly=on",
                "-device", f"virtio-blk-pci,{pci},readonly=on",
                "-device", "virtio-rng-pci", "-device", f"virtio-blk-mmio,{mmio},readonly=on",
                "-append", f"console={console}{mode} -- aemu-virtio"]
        try:
            with log.open("wb") as transcript:
                result = subprocess.run(args, stdin=subprocess.DEVNULL, stdout=transcript,
                                        stderr=subprocess.STDOUT, timeout=timeout)
        except subprocess.TimeoutExpired as error:
            raise SystemExit(f"NVMe {expected_irq} boot timed out. See {log}") from error
        data = log.read_bytes()
        if result.returncode or b"reboot: Power down" not in data:
            raise SystemExit(f"NVMe guest failed with exit status {result.returncode}. See {log}")
        lines = data.splitlines()
        for marker in ("AEMU_NVME_READONLY_OK", "AEMU_NVME_IDENTIFY_OK", "AEMU_NVME_IO_OK",
                       "AEMU_NVME_RESET_OK", "AEMU_NVME_VIRTIO_OK", "AEMU_INIT_OK",
                       f"AEMU_NVME_{expected_irq}"):
            if marker.encode() not in lines:
                raise SystemExit(f"NVMe guest did not report {marker}. See {log}")

        size = 128 * 1024
        expected = bytearray(b"NVMe writable".ljust(8 << 20, b"\x00"))
        expected[4096:4096 + size] = bytes((i * 37 + (i >> 9)) & 255 for i in range(size))
        expected[4096 + 3 * 512:4096 + 4 * 512] = bytes(512)
        expected[(1 << 20):(1 << 20) + size] = b"\x5a" * size
        if rw.read_bytes() != expected or ro.read_bytes() != b"NVMe readonly".ljust(8 << 20, b"\x00"):
            raise SystemExit(f"NVMe backing file mismatch. See {log}")
    print(f"NVMe {expected_irq}, admin, I/O, reset, read-only disk and VirtIO transports passed. See {log}")


def main():
    out, timeout, console, *command = sys.argv[1:]
    for legacy in (False, True):
        check(Path(out), command, console, float(timeout), legacy)


if __name__ == "__main__":
    main()
