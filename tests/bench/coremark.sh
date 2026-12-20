#!/usr/bin/env bash
# Build upstream CoreMark's POSIX port as a static Linux executable.
set -eu

if [[ $# -lt 3 || $# -gt 4 ]]; then
    echo "Usage: $0 ARCH COREMARK_SRC EMULATOR [BUILD_ROOT]" >&2
    exit 2
fi

arch=$1
src=$(realpath "$2")
emu=$(realpath "$3")
out=$(realpath -m "${4:-build/coremark}/$arch")
here=$(dirname "$(realpath "$0")")
cflags=(-O2 -static)
emu_args=()
case $arch in
    i386) cflags+=(-m32) ;;
    x86_64) cflags+=(-m64) ;;
    aarch64|loongarch64) ;;
    riscv64)
        cflags+=(-march=rva23u64 -mabi=lp64d)
        emu_args+=(-cpu rva23u64)
        ;;
    *) echo "Unknown architecture: $arch" >&2; exit 2 ;;
esac

mkdir -p "$out"
cd "$src"
python3 "$here/../guest_toolchain.py" "$arch" "${cflags[@]}" -Ilinux -Iposix -I. "-DFLAGS_STR=\"${cflags[*]}\"" \
    -DITERATIONS=0 core_list_join.c core_main.c core_matrix.c core_state.c \
    core_util.c posix/core_portme.c -lrt -o "$out/coremark"

iterations=1000
timeout "${TIMEOUT:-180}" "$emu" "${emu_args[@]}" "$out/coremark" 0x3415 0x3415 0x66 \
    "$iterations" 7 1 2000 >"$out/coremark.log"
cat "$out/coremark.log"
python3 "$here/check_coremark.py" "$out/coremark.log" "$iterations"
