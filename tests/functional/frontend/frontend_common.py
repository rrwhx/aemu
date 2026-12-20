from contextlib import nullcontext
from pathlib import Path
import resource
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DEFAULT_SYSTEM_RAM = 4 << 30
ICOUNT_OPTIONS = ("-icount", "shift=3,sleep=off")
sys.path.insert(0, str(ROOT / "tests"))
from guest_toolchain import ARCHITECTURES, guest_toolchain


def suppress_expected_core():
    # Linux fs/coredump.c skips even piped core handlers for a one-byte
    # limit. A zero limit alone still invokes the host crash reporter.
    _, hard = resource.getrlimit(resource.RLIMIT_CORE)
    if hard != 0:
        resource.setrlimit(resource.RLIMIT_CORE, (1, hard))


def run(argv, status, message=None, stdout=False, data=None, pass_fds=()):
    # Queue scripted input before a fast guest can reach the IRQ or power off.
    with (tempfile.TemporaryFile() if data is not None else nullcontext()) as queued:
        if queued is not None:
            queued.write(data)
            queued.seek(0)
        proc = subprocess.run(argv, stdin=queued, capture_output=True, timeout=15,
                              pass_fds=pass_fds, preexec_fn=suppress_expected_core if status < 0 else None)
    if proc.returncode != status or (message and message not in (proc.stdout if stdout else proc.stderr)):
        raise SystemExit(f"{argv}: exit={proc.returncode}, stdout={proc.stdout!r}, stderr={proc.stderr!r}")
    return proc


def build_loop(cc, binutils, arch, tmp):
    elf = tmp / f"{arch}-loop"
    address = {"aarch64": "40080000", "riscv64": "80001000"}.get(arch, "201000")
    run([*cc, "-nostdlib", "-static", "-no-pie", f"-Wl,-Ttext=0x{address},--build-id=none",
         "-o", elf, HERE / "plugin.S"], 0)
    image = elf
    if arch == "aarch64":
        image = tmp / "loop.Image"
        run([binutils + "objcopy", "-O", "binary", elf, image], 0)
    return elf, image
