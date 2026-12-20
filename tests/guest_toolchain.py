"""Select the guest compiler and binutils prefix for Linux tests."""
import os
import shlex
import sys

ARCHITECTURES = ("i386", "x86_64", "aarch64", "loongarch64", "riscv64")

# Match the baseline virtual CPUs even when the distro compiler targets
# x86-64-v3. Otherwise even nolibc printf can use BMI2 in PID 1.
FIXTURE_FLAGS = {
    # Freestanding entry points run without libc initializing gp.
    "riscv64": ("-mno-relax", "-msmall-data-limit=0"),
    "i386": ("-m32",),
    "x86_64": ("-m64", "-march=x86-64"),
}


def guest_toolchain(arch, *, use_legacy=False, fixture=False):
    if arch not in ARCHITECTURES:
        raise ValueError(f"unsupported guest: {arch}")
    suffix = arch.upper()
    default_prefix = "" if arch in ("i386", "x86_64") else f"{arch}-linux-gnu-"
    if use_legacy:
        default_prefix = os.environ.get("CROSS_COMPILE", default_prefix)
    target_prefix = os.environ.get(f"CROSS_COMPILE_{suffix}")
    prefix = default_prefix if target_prefix is None else target_prefix
    legacy_cc = os.environ.get("CC") if use_legacy and target_prefix is None else None
    compiler = os.environ.get(f"CC_{suffix}") or legacy_cc or prefix + "gcc"
    command = [compiler] if os.path.isfile(compiler) else shlex.split(compiler)
    if not command:
        raise ValueError(f"empty guest compiler command for {arch}")
    if fixture:
        command.extend(FIXTURE_FLAGS.get(arch, ()))
    return prefix, command


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(f"usage: {sys.argv[0]} ARCH --config|[--fixture] COMPILER_ARGS...")
    arch, *args = sys.argv[1:]
    try:
        fixture = args[0] == "--fixture"
        if fixture:
            args = args[1:]
        prefix, command = guest_toolchain(arch, use_legacy=True, fixture=fixture)
        if args == ["--config"]:
            print(prefix)
            print(shlex.join(command))
        else:
            os.execvp(command[0], [*command, *args])
    except (ValueError, OSError) as error:
        sys.exit(str(error))
