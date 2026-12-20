import json
import os
import shlex
import subprocess

from frontend_common import ROOT

# Headers imported from QEMU or Linux keep their upstream include
# dependencies. Pinned files come from scripts/qemu-sources.json; the
# remaining exceptions are listed in docs/qemu-derived-files.md.
EXTERNAL_HEADERS = {
    "include/exec/helper-proto.h",
    "include/hw/char/serial.h",
    "include/qemu/bswap.h",
    "include/qemu/crc32.h",
    "include/qemu/fifo8.h",
    "include/qemu/osdep.h",
    "include/tcg/tcg.h",
    # Linux UAPI and header copies.
    "include/linux/virtio_rtc.h",
    "include/qemu/units.h",
}

TARGET_CONTEXTS = {
    "i386": "i386",
    "x86_64": "i386",
    "aarch64": "arm",
    "loongarch64": "loongarch",
    "riscv64": "riscv",
}
ALL_TARGETS = tuple(TARGET_CONTEXTS)

# These headers depend on target definitions from target/<arch>/cpu.h.
# The value is (required prelude, target contexts).
TARGET_HEADERS = {
    "include/exec/cpu-container.h": ("cpu.h", ALL_TARGETS),
    "include/exec/decode-cache.h": ("cpu.h", ALL_TARGETS),
    "include/exec/interp-memory.h": (None, ALL_TARGETS),
    "include/exec/interp-runtime.h": (None, ALL_TARGETS),
    "include/exec/risc-insn.h": (None, ("loongarch64", "riscv64")),
    "include/exec/risc-gpr.h": (None, ("loongarch64", "riscv64")),
    "include/exec/system-memory.h": (None, ALL_TARGETS),
    "include/hw/core/interp-machine.h": (None, ALL_TARGETS),
}


def write_wrapper(tmp, name, body):
    path = tmp / name
    path.write_text(body)
    return path


def check_headers(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    manifest = json.loads((ROOT / "scripts/qemu-sources.json").read_text())["files"]
    skip = set(manifest) | EXTERNAL_HEADERS | set(TARGET_HEADERS)
    headers = sorted(
        str(path.relative_to(ROOT))
        for path in (ROOT / "include").rglob("*.h")
        if str(path.relative_to(ROOT)) not in skip
    )
    sources = [
        write_wrapper(tmp, f"header-{index}.c", f'#include "{path}"\n')
        for index, path in enumerate(headers)
    ]
    # QEMU style requires each .c file to include qemu/osdep.h first; headers
    # may rely on the types and macros it provides.
    subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-fsyntax-only",
                    "-I.", "-Iinclude", "-include", "qemu/osdep.h",
                    *sources], cwd=ROOT, check=True)

    for arch, target in TARGET_CONTEXTS.items():
        sources = []
        for index, (header, (prelude, targets)) in enumerate(TARGET_HEADERS.items()):
            if arch not in targets:
                continue
            body = f'#include "{prelude}"\n' if prelude else ""
            body += f'#include "{header}"\n'
            sources.append(write_wrapper(tmp, f"header-{arch}-{index}.c", body))
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-fsyntax-only",
                        "-I.", "-Iinclude", "-include", "qemu/osdep.h",
                        f"-Itarget/{target}", f"-DTARGET_{arch.upper()}", *sources], cwd=ROOT, check=True)

    print(f"Headers: {len(headers)} AEMU headers and {len(TARGET_HEADERS)} "
          "target-context headers compile with qemu/osdep.h first")
