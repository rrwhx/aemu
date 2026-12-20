#!/usr/bin/env bash
set -eu
if [[ $# != 4 ]]; then
    echo "usage: $0 QEMU_SOURCE QEMU_X86_64 AEMU_X86_64 OUTPUT" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
src=$(realpath "$1")
qemu=$(realpath "$2")
emu=$(realpath "$3")
mkdir -p "$4"
cd "$4"

cc=${CC:-gcc}
flags=(-march=x86-64 -static -fno-pie -no-pie)
for level in 2 3; do
    "$cc" "${flags[@]}" -nostdlib -DLEVEL="$level" "$here/probe.S" -o "probe-v$level"
    "$emu" --cpu "x86-64-v$level" "./probe-v$level"
done
"$qemu" -cpu Haswell-noTSX ./probe-v3

"$cc" "${flags[@]}" -nostdlib -DLEVEL=2 "$here/lower-level.S" -o no-avx
python3 - "$emu" <<'PY'
import resource
import signal
import subprocess
import sys

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
status = subprocess.run([sys.argv[1], "--cpu", "x86-64-v2", "./no-avx"]).returncode
if status != -signal.SIGILL:
    raise SystemExit(f"AVX on v2: expected SIGILL, received status {status}")
PY

python3 "$here/vector-cases.py" "$src" test-avx.h --level 3
"$cc" "${flags[@]}" -O -masm=intel -I. "$src/tests/tcg/i386/test-avx.c" -o test-avx
"$qemu" -cpu Haswell-noTSX ./test-avx > avx.reference
"$emu" --cpu x86-64-v3 ./test-avx > avx.result
cmp avx.reference avx.result
