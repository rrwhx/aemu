import os
from pathlib import Path
import re
import shlex
import subprocess

from frontend_common import ARCHITECTURES, ROOT, run


def output_commands(plan):
    for line in plan.splitlines():
        if " -o " in line:
            args = shlex.split(line)
            yield Path(args[args.index("-o") + 1]), args


def products(cpus):
    bins = {prefix + arch for arch in cpus for prefix in ("aemu-", "aemu-system-")}
    libraries = {f"libaemu-{mode}-{arch}.so" for arch in cpus for mode in ("system", "user")}
    return bins, libraries


def check_optional_objects(out, saved, option, macro, *objects):
    paths = [out / "obj/common" / obj for obj in objects]
    make = ["make", "-C", ROOT, f"BUILD_DIR={out}", *paths]
    # Switching a dependency must rebuild every consumer in either direction.
    available = saved[option + "_LIBS"]
    for value in ((0, 1, 0) if available else (0,)):
        build = make + [f"{option}={value}"]
        run(build + ["-q"], 1)
        commands = {ROOT / path: args for path, args in output_commands(run(build, 0).stdout.decode())}
        for path in paths:
            if path not in commands or (macro in commands[path]) != bool(value):
                raise SystemExit(f"incorrect {option}={value} compilation for {path}")
        run(build + ["-q"], 0)
    flags = {macro, *shlex.split(saved[option + "_CFLAGS"])} if available else set()
    return dict.fromkeys(paths, flags)


def check_instrumentation(out):
    # Pick a consumer of each feature, both, and neither. Inspect the actual
    # rebuild plan to cover generated headers, stamps and compiler depfiles.
    objects = {
        "loop": "x86_64/system/accel/interp/exec-loop.o",
        "stats": "common/accel/interp/exec-stats.o",
        "options": "x86_64/user/util/emu-options.o",
        "elf": "common/util/guest-elf.o",
        "reference": "loongarch64/diff/accel/interp/exec-loop.o",
    }
    paths = {out / "obj" / path: key for key, path in objects.items()}
    make = ["make", "-s", "-C", ROOT, f"BUILD_DIR={out}", *paths]
    run(make, 0)
    for change, expected in [("STAT=0", {"loop", "stats", "reference"}),
                             ("PLUGIN=1", {"loop", "options"})]:
        for settings in ([change], []):
            plan = run([*make, *settings, "-n"], 0).stdout.decode()
            actual = {paths[ROOT / obj] for obj, flags in output_commands(plan) if "-c" in flags}
            if actual != expected:
                raise SystemExit(f"wrong rebuild set for {settings}: {actual}, expected {expected}")
            run([*make, *settings], 0)
            run([*make, *settings, "-q"], 0)


def check_configure(tmp):
    out = tmp / "configured"
    out.mkdir()
    make = ["make", "-C", out]
    run(["make", "-C", ROOT, f"BUILD_DIR={out}", "-n"], 2, b"configure")
    run([ROOT / "configure", f"--build-dir={out}", "--core=la664"], 2, b"--core")
    options = ["--enable-stat", "--disable-slirp", "--disable-zstd", "--disable-lto"]
    result = subprocess.run([ROOT / "configure", *options], cwd=out, capture_output=True, timeout=30)
    if result.returncode:
        raise SystemExit(f"configure failed: {result.stdout!r} {result.stderr!r}")
    files = [out / name for name in ("Makefile", "config-host.mak", "config.status", "config.log")]
    if not all(f.is_file() for f in files):
        raise SystemExit("configure did not produce the build files and log")
    saved = [f.read_bytes() for f in files[:3]]
    for option in ("slirp", "zstd"):
        run([ROOT / "configure", f"--build-dir={out}", f"--enable-{option}", "--pkg-config=false"],
            1, option.upper().encode())
    if [f.read_bytes() for f in files[:3]] != saved:
        raise SystemExit("failed probe changed a working configuration")
    run([out / "config.status"], 0)
    if [f.read_bytes() for f in files[:3]] != saved:
        raise SystemExit("config.status changed the build settings")

    plan = run(make + ["-n"], 0).stdout.decode()
    commands = list(output_commands(plan))
    linked = {path.name for path, _ in commands
              if path.name.startswith(("aemu-", "libaemu-", "aemu_ref"))}
    bins, libraries = products(ARCHITECTURES)
    if linked != bins | libraries:
        raise SystemExit(f"unexpected configured build: {linked}")
    for _, args in commands:
        if "-DCONFIG_STAT" in args or "-DCONFIG_PLUGIN" in args:
            raise SystemExit(f"global instrumentation flag: {args}")
        if any(arg.startswith(("-flto", "-DHAVE_LIBSLIRP", "-lslirp", "-DHAVE_LIBZSTD", "-lzstd"))
               for arg in args):
            raise SystemExit(f"disabled option in configured build: {args}")

    obj = out / "obj/x86_64/system/accel/interp/memory-access.o"
    local = make + [obj.relative_to(out)]
    check_instrumentation(out)
    run(local, 0)
    for command in (local, ["make", "-C", ROOT, f"BUILD_DIR={out}", obj]):
        run(command + ["-q"], 0)
        run(command + ["-q", "STAT=0"], 1)
    keep = out / "x86_64/kernel.img"
    keep.parent.mkdir()
    keep.write_text("keep")
    external = out / "plugins/libexternal.so"
    external.parent.mkdir()
    external.write_text("external")
    run(make + ["clean"], 0)
    if external.read_text() != "external" or obj.exists():
        raise SystemExit("clean removed an external plugin or left a compiled object")
    run(local, 0)
    run(make + ["distclean"], 0)
    if (keep.read_text() != "keep" or external.read_text() != "external" or
            any(f.exists() for f in [obj, *files])):
        raise SystemExit("distclean removed user data or left generated files")


def check_device_objects(goals, products, compiled, out):
    # Discover the engine sources independently of the Make lists. A new
    # device file must be shared and absent from CPU-only products.
    has_system = any(name == "aemu_ref.so" or name.startswith(("aemu-system-", "libaemu-system-"))
                     for name in products)
    directories = ("accel", "accel/b200", "accel/mi300x", "accel/ethos-u65", "pci", "nvme")
    sources = {path.relative_to(ROOT) for directory in directories
               for path in (ROOT / "hw" / directory).glob("*.c")}
    sources.update(Path("hw") / name for name in ("accel/wormhole/chip.c", "core/device.c",
                                                  "core/dma.c", "block/virtio-blk.c",
                                                  "virtio/virtio-pci.c"))
    objects = {}
    for obj, flags in compiled.items():
        objects.setdefault(flags[-1], []).append(obj)
    for name in sorted(sources):
        actual = objects.get(str(name), [])
        expected = [(out / "obj/common" / name).with_suffix(".o")] if has_system else []
        if actual != expected:
            raise SystemExit(f"incorrect objects for {name} in {goals}: {actual}")


def check_build_options(tmp):
    # A single real object suffices to exercise transitions in both directions
    # and make -q, without rebuilding any of the caller's emulator binaries.
    out = tmp / "objects"
    run([ROOT / "configure", f"--build-dir={out}"], 0)
    obj = out / "obj/x86_64/system/accel/interp/memory-access.o"
    base = ["make", "-s", "-C", ROOT, f"BUILD_DIR={out}", obj]
    run(base, 0)
    run(base + ["-q"], 0)
    run(base + ["-q", "-W", "configs/targets/x86_64.mak"], 0)
    run(base + ["-q", "DEBUG=1"], 1)
    run(base + ["DEBUG=1"], 0)
    run(base + ["DEBUG=1", "-q"], 0)
    run(base + ["-q"], 1)
    run(base, 0)
    run(base + ["-q", "LDFLAGS=-pthread"], 0)
    run(base + ["-q", "STAT=1"], 1)
    run(base + ["STAT=1"], 0)
    run(base + ["-q", "STAT=1"], 0)
    run(base, 0)
    run(base + ["NATIVE=1", "-q"], 1)
    run(base + ["NATIVE=1"], 0)
    run(base + ["NATIVE=1", "-q"], 0)
    run(base + ["NATIVE=0", "-q"], 1)
    run(base, 0)
    run(base + ["GDB=1"], 2, b"GDB=1 has been removed")
    run(base + ["CLI=1"], 2, b"-monitor stdio")
    run(base + ["COSIM=1"], 2, b"DIFF_MODE_COSIM")
    for setting in ("DEBUG=foo", "STAT=yes", "PLUGIN=on", "NATIVE=2"):
        run(base + ["-n", setting], 2, setting.split("=")[0].encode())

    gen = out / "obj/aarch64/generated"
    decoders = [gen / f"trans_a64.{ext}" for ext in ("h", "c.inc")]
    dtb = gen / "board-dtb.inc"
    arm = ["make", "-s", "-C", ROOT, f"BUILD_DIR={out}"]
    run(arm + decoders + [dtb], 0)
    for decoder in decoders:
        run(arm + ["-q", "-W", "target/arm/a64.decode", decoder], 1)
        run(arm + ["-q", "-W", "hw/arm/virt.dts", decoder], 0)
    run(arm + ["-q", "-W", "target/arm/a64.decode", dtb], 0)
    run(arm + ["-q", "-W", "hw/arm/virt.dts", dtb], 1)

    syscall = gen / "linux-syscall-table.h"
    run(arm + [syscall], 0)
    run(arm + ["-q", "-W", "linux-user/syscall.tbl", syscall], 1)
    run(arm + ["-q", "-W", "scripts/gen-linux-syscalls.py", syscall], 1)
    run(arm + ["-q", "-W", "linux-user/syscall.tbl", dtb], 0)

    # Mixed explicit targets should link only the requested executables.
    named = ["aemu-i386", "aemu-riscv64", "aemu-system-riscv64"]
    all_bins, all_libraries = products(ARCHITECTURES)
    riscv_libraries = {"libaemu-system-riscv64.so", "libaemu-user-riscv64.so"}
    aggregate = ("all", "emulators")
    cases = [(["STAT=1"], all_bins | all_libraries), (named, set(named))]
    cases += [([goal, "STAT=1"], all_bins if goal == "emulators" else all_bins | all_libraries)
              for goal in aggregate]
    cases.append((["emulators-riscv64", "library-riscv64"], set(named[1:]) | riscv_libraries))
    cases += [(["libraries"], all_libraries), (["PLUGIN=1"], all_bins | all_libraries)]
    cases += [([name], {name}) for name in sorted(riscv_libraries)]
    diff_options = ["STAT=1", "PLUGIN=1"]
    cases.append((["aemu_ref.so", *diff_options], {"aemu_ref.so"}))
    cases.append((["check-frontend"], all_bins | all_libraries | {"aemu_ref.so"}))
    cases.append((["aemu-loongarch64", out / "aemu_ref.so", "STAT=1"],
                  {"aemu-loongarch64", "aemu_ref.so"}))
    # Use the saved probes, including custom pkg-config paths.
    saved = dict(line.split(" := ", 1) for line in
                 (out / "config-host.mak").read_text().splitlines() if " := " in line)
    optional = check_optional_objects(out, saved, "SLIRP", "-DHAVE_LIBSLIRP", "net/slirp.o")
    optional.update(check_optional_objects(out, saved, "ZSTD", "-DHAVE_LIBZSTD",
                                           "block/qcow2.o", "cuda/image.o"))
    check_configure(tmp)
    for goals, expected in cases:
        plan = run(["make", "-n", "-C", ROOT, f"BUILD_DIR={out}", "CFLAGS=-O2",
                    "CPPFLAGS=-DAEMU_TEST_HOST_FLAG", *goals], 0).stdout.decode()
        linked = set()
        softfloat = []
        compiled = {}
        for path, args in output_commands(plan):
            output = ROOT / path
            if output.parent == out:
                linked.add(output.name)
                if "-rdynamic" in args or any(
                        arg.startswith("-Wl,--dynamic-list") for arg in args):
                    raise SystemExit(f"incorrect plugin exports for {output.name}: {goals}")
            if "-c" in args:
                compiled[output] = args
                if args[-1] == "fpu/softfloat.c":
                    softfloat.append((output, args))
        if linked != expected or re.search(r"^(?:\S+/)?(?:g?make)\s", plan, re.MULTILINE):
            raise SystemExit(f"unexpected build for {goals}: {linked}")
        if len(softfloat) != 1:
            raise SystemExit(f"unexpected SoftFloat compilation count for {goals}: {len(softfloat)}")
        output, flags = softfloat[0]
        if output != out / "obj/common/fpu/softfloat.o" or "-fPIC" not in flags:
            raise SystemExit(f"incorrect common SoftFloat options: {flags}")
        elf_readers = [obj for obj, argv in compiled.items() if argv[-1] == "util/guest-elf.c"]
        if elf_readers != [out / "obj/common/util/guest-elf.o"]:
            raise SystemExit(f"incorrect common ELF objects for {goals}: {elf_readers}")
        host_macros = {"-DAEMU_TEST_HOST_FLAG"}
        for obj, flags in compiled.items():
            if not obj.is_relative_to(out / "obj/common"):
                continue
            optional_flags = optional.get(obj, set())
            if obj.is_relative_to(out / "obj/common/hw/accel/wormhole"):
                generated = out / "obj/common/hw/accel/wormhole/generated"
                if generated.is_relative_to(ROOT):
                    generated = generated.relative_to(ROOT)
                optional_flags = {"-Ihw/accel/wormhole/ttsim/src",
                                  f"-I{generated}"}
                if not {"-std=gnu11", "-fPIC", "-ffp-contract=off"}.issubset(flags):
                    raise SystemExit(f"incorrect Wormhole flags for {obj}: {flags}")
            expected_macros = host_macros | {flag for flag in optional_flags if flag.startswith("-D")}
            expected_includes = {"-I.", "-Iinclude"} | {flag for flag in optional_flags if flag.startswith("-I")}
            if ({flag for flag in flags if flag.startswith("-D")} != expected_macros or
                    {flag for flag in flags if flag.startswith("-I")} != expected_includes or
                    {"-fno-strict-aliasing", "-fwrapv"}.intersection(flags)):
                raise SystemExit(f"guest options reached common object {obj}: {flags}")
            header = ("poison-target.h" if obj.name in ("exec-loop.o", "exec-stats.o")
                      else "poison-shared.h")
            includes = [value for option, value in zip(flags, flags[1:]) if option == "-include"]
            if includes != [f"include/exec/{header}"]:
                raise SystemExit(f"incorrect poison header for {obj}: {includes}")
        if "aemu_ref.so" in expected:
            for name in ("exec-loop.o", "exec-stats.o"):
                flags = compiled.get(out / "obj/loongarch64/diff/accel/interp" / name, [])
                if not {"-fPIC", "-DCONFIG_DIFF", "-DTARGET_LOONGARCH64"}.issubset(flags):
                    raise SystemExit(f"incorrect difftest options for {name}: {flags}")
        check_device_objects(goals, expected, compiled, out)
        for obj, flags in compiled.items():
            if {"-DCONFIG_CLI", "-DCONFIG_GDB", "-DCONFIG_COSIM"}.intersection(flags):
                raise SystemExit(f"obsolete mode flags reached {obj}: {flags}")

    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    probe = out / "poison-probe.c"
    for macro, header in (("TARGET_I386", "poison-target.h"), ("CONFIG_DIFF", "poison-shared.h")):
        probe.write_text(f"#ifdef {macro}\n#endif\n")
        run([*cc, "-fsyntax-only", "-include", ROOT / "include/exec" / header, probe],
            1, b"poisoned")
