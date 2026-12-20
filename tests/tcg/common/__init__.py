"""Shared guest compiler, execution and differential record checks."""
from contextlib import contextmanager
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from guest_toolchain import guest_toolchain


@contextmanager
def workspace():
    """Keep reproducible failing cases. Successful runs leave no guest binaries."""
    root = Path(os.getenv("AEMU_TCG_WORK") or tempfile.gettempdir()).resolve()
    root.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=Path(sys.argv[0]).stem + "-", dir=root))
    try:
        rerun = shlex.join([sys.executable, *sys.argv])
        (directory / "rerun.sh").write_text(f"cd {shlex.quote(str(Path.cwd()))} && {rerun}\n")
        yield directory
    except (Exception, SystemExit, KeyboardInterrupt) as error:
        (directory / "failure.txt").write_text(str(error) + "\n")
        print(f"Failing test saved in {directory}", file=sys.stderr)
        raise
    else:
        shutil.rmtree(directory)


def compiler(arch, override=None):
    if override:
        return [override] if os.path.isfile(override) else shlex.split(override)
    return guest_toolchain(arch, use_legacy=True)[1]


def assemble(arch, output, source, *, cc=None, flags=(), cpp=False):
    """Keep the exact generated input, including assembler directives and seeds."""
    path = output.with_suffix(".S" if cpp else ".s")
    path.write_text(source.rstrip("\n") + "\n")
    abi = {"i386": ["-m32"], "x86_64": ["-m64"]}.get(arch, [])
    command = [*compiler(arch, cc), *abi, "-static", "-nostdlib", "-no-pie",
               *flags, "-o", output, path]
    output.with_suffix(".build.sh").write_text(shlex.join(map(str, command)) + "\n")
    subprocess.run(command, check=True, timeout=90)


def command(emulator, guest, cpu=None, args=()):
    if not emulator:
        return [guest, *args]
    exe = shutil.which(emulator) or emulator
    return [Path(exe).resolve(), *(["-cpu", cpu] if cpu else []), guest, *args]


def run(emulator, guest, cpu=None, args=(), *, timeout=60):
    cmd = command(emulator, guest, cpu, args)
    guest.with_suffix(".run.sh").write_text(
        f"cd {shlex.quote(str(guest.parent))} && {shlex.join(map(str, cmd))}\n")
    return subprocess.run(cmd, cwd=guest.parent, capture_output=True, timeout=timeout)


def check_signal(emulator, guest, cpu, sig, args=()):
    proc = run(emulator, guest, cpu, args)
    if proc.returncode not in (-sig, 128 + sig):
        raise SystemExit(f"{proc.args}: expected signal {sig}, got {proc.returncode}")


def records(guest, qemu, aemu, count, size, *, qcpu=None, acpu=None, args=(), timeout=60, reference_guest=None):
    """Run the identical image under both engines and reject partial transcripts."""
    if size <= 0 or count <= 0:
        raise ValueError("record size and count must be positive")
    engines = {
        "reference": command(qemu, reference_guest or guest, qcpu, args),
        "actual": command(aemu, guest, acpu, args),
    }
    results = []
    commands = [f"{shlex.join(map(str, cmd))} > {role}.bin 2> {role}.stderr"
                for role, cmd in engines.items()]
    replay = ["#!/bin/sh", "set -eu", "ulimit -c 0", f"cd {shlex.quote(str(guest.parent))}", *commands]
    guest.with_suffix(".replay.sh").write_text("\n".join(replay) + "\n")
    for role, cmd in engines.items():
        proc = subprocess.run(cmd, cwd=guest.parent, capture_output=True, timeout=timeout)
        (guest.parent / f"{role}.stderr").write_bytes(proc.stderr)
        (guest.parent / f"{role}.bin").write_bytes(proc.stdout)
        if proc.returncode or len(proc.stdout) != count * size:
            raise SystemExit(f"{proc.args}: exit {proc.returncode}, received {len(proc.stdout)}/{count * size}"
                             f" bytes after {len(proc.stdout) // size} records. {proc.stderr[-500:]!r}")
        results.append(proc.stdout)
    return results


def compare(guest, qemu, aemu, count, size, describe, *, normalize=None, **options):
    expected, actual = records(guest, qemu, aemu, count, size, **options)
    if expected == actual:
        return count
    for index in range(count):
        offset = index * size
        left, right = expected[offset:offset + size], actual[offset:offset + size]
        if normalize:
            left, right = normalize(index, left), normalize(index, right)
        if left != right:
            raise SystemExit(f"record {index} {describe(index)}\nreference {left.hex()}\nactual    {right.hex()}")
    return count


def x86_targets(options):
    for arch, baseline in (("i386", "i686"), ("x86_64", "x86-64-v3")):
        yield (arch, (options.qemu_build / f"qemu-{arch}").resolve(),
               (options.aemu_build / f"aemu-{arch}").resolve(), baseline)


def arm_system(options, directory, source):
    """Build a flat Arm virt probe and return both serial-console commands."""
    elf, image = directory / "elf", directory / "Image"
    assemble("aarch64", elf, source.read_text(), cc=options.cc, cpp=True,
             flags=["-march=armv8-a", "-Wl,-Ttext=0x40080000"])
    subprocess.run([options.objcopy, "-O", "binary", "-j", ".text", elf, image], check=True)
    return ([options.qemu, "-M", "virt,gic-version=2", "-cpu", "cortex-a53", "-m", "256M",
             "-nodefaults", "-nographic", "-serial", "stdio", "-kernel", image],
            [options.emulator, "-k", image])


def bochs(work, executable, vgarom, model, features=None, *, strict=False):
    extra = f', add_features="{features}"' if features else ""
    config = ['display_library: nogui', 'romimage: file="oracle.rom", address=0xffff0000',
              f'vgaromimage: file="{vgarom}"', f'cpu: model={model}, reset_on_triple_fault=0{extra}',
              'port_e9_hack: enabled=1', 'log: bochs.log', 'panic: action=fatal']
    if strict:
        config.extend(['speaker: enabled=0', 'error: action=fatal'])
    (work / "bochsrc").write_text("\n".join(config) + "\n")
    result = subprocess.run([executable, "-q", "-f", "bochsrc"], cwd=work, stdin=subprocess.DEVNULL,
                            capture_output=True, timeout=60)
    (work / "bochs.stdout").write_bytes(result.stdout)
    (work / "bochs.stderr").write_bytes(result.stderr)
    if b"Shutdown port: shutdown requested" not in result.stderr:
        raise SystemExit(f"Bochs stopped before shutdown. See {work / 'bochs.log'}")
    return result
