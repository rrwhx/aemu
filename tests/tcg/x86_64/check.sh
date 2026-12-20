#!/usr/bin/env bash
# Compare architectural results, including destructive operands and lanes.
# Requires an x86-64 reference host (or set REFERENCE to a reference runner).
set -eu
if [[ $# != 3 ]]; then
    echo "usage: $0 QEMU_SOURCE X86_64_AEMU OUTPUT" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
qemu=$(realpath "$1")
emu=$(realpath "$2")
mkdir -p "$3" && cd "$3"
src="$qemu/tests/tcg/i386"
cc=${CC:-gcc}
flags=(-march=x86-64 -static -fno-pie -no-pie)
"$cc" "${flags[@]}" -nostdlib -DLEVEL=1 "$here/probe.S" -o probe
"$emu" --cpu x86-64-v1 ./probe
"$cc" "${flags[@]}" -nostdlib -DLEVEL=1 "$here/lower-level.S" -o unsupported
"$cc" "${flags[@]}" -nostdlib "$here/baseline.S" -o baseline
${REFERENCE:+"$REFERENCE"} ./baseline
"$emu" --cpu x86-64-v1 ./baseline
"$cc" "${flags[@]}" -nostdlib "$here/fetch.S" -o fetch
${REFERENCE:+"$REFERENCE"} ./fetch
"$emu" --cpu x86-64-v1 ./fetch
python3 - "$emu" <<'PY'
import signal
import subprocess
import sys
import resource
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
for args, sig in ((["./unsupported"], signal.SIGILL), (["./baseline","v"], signal.SIGILL),
                  (["./baseline","e"], signal.SIGILL), (["./baseline","m"], signal.SIGSEGV),
                  (["./baseline","a"], signal.SIGSEGV), (["./baseline","s"], signal.SIGFPE),
                  (["./baseline","f"], signal.SIGFPE), (["./fetch","x"], signal.SIGSEGV),
                  (["./fetch","l"], signal.SIGSEGV)):
    status = subprocess.run([sys.argv[1], "--cpu", "x86-64-v1", *args]).returncode
    if status != -sig:
        raise SystemExit(f"{args}: expected {sig.name}, received status {status}")
PY
python3 "$src/test-mmx.py" "$src/x86.csv" test-mmx.h MMX SSE SSE2
python3 "$here/vector-cases.py" "$qemu" test-avx.h test-mmx.h
# Keep the upstream test table and register/memory transcript. Transfer
# just the architectural XMM view when running it on an SSE2-only guest.
sed -E -e 's/vmovdqa/movdqa/g' -e 's/ymm([0-9]+)/xmm\1/g' \
    -e '/reg_state \*init = t->init;/a\    result = *init;' \
    "$src/test-avx.c" > test-sse2.c
for spec in sse2 mmx; do
    file="$src/test-$spec.c"
    if [[ $spec == sse2 ]]; then file=test-sse2.c; fi
    "$cc" "${flags[@]}" -O -masm=intel -I. "$file" -o "test-$spec"
    ${REFERENCE:+"$REFERENCE"} "./test-$spec" > "$spec.reference"
    "$emu" --cpu x86-64-v1 "./test-$spec" > "$spec.result"
    if [[ $spec == sse2 ]]; then
        python3 "$here/compare-sse.py" "$spec.reference" "$spec.result"
    else
        cmp "$spec.reference" "$spec.result"
    fi
done
# test_xcnt requires post-baseline instructions. Describe the complete
# ten-byte BCD operand to GCC so its high words are observable in the dump.
sed -e '/^    test_xcnt();/d' -e 's/"=m" (bcd\[0\])/"=m" (bcd)/g' \
    -e 's/"m" (bcd\[0\])/"m" (bcd)/g' "$src/test-i386.c" >test-scalar.c
"$cc" "${flags[@]}" -I"$src" -O2 test-scalar.c -lm -o test-scalar
${REFERENCE:+"$REFERENCE"} ./test-scalar > scalar.reference
"$emu" --cpu x86-64-v1 ./test-scalar > scalar.result
cmp scalar.reference scalar.result
python3 "$here/x87-cases.py" "$src/x86.csv" x87-cases.inc
"$cc" "${flags[@]}" -O2 -I. "$here/x87.c" -o test-x87
${REFERENCE:+"$REFERENCE"} ./test-x87 > x87.reference
"$emu" --cpu x86-64-v1 ./test-x87 > x87.result
cmp x87.reference x87.result
for op in f2xm1 fbstp fldcst fpatan fscale fxam fxtract fyl2x fyl2xp1 snan-convert; do
    "$cc" "${flags[@]}" -O2 -fwrapv -mfpmath=sse \
        "$src/test-i386-$op.c" -lm -o "test-$op"
    ${REFERENCE:+"$REFERENCE"} "./test-$op" > "$op.reference"
    "$emu" --cpu x86-64-v1 "./test-$op" > "$op.result"
    cmp "$op.reference" "$op.result"
done
