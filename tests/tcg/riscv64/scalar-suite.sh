#!/usr/bin/env bash
# Execute the upstream RV64 integer, atomic, floating and compressed suites.
set -eu
if [[ $# != 3 ]]; then
    echo "Usage: $0 RISCV_TESTS_CHECKOUT AEMU OUTPUT" >&2
    exit 2
fi
isa=$(realpath "$1/isa")
emu=$(realpath "$2")
out=$3
env_dir=$(dirname "$(realpath "$0")")
cc=${CC:-riscv64-linux-gnu-gcc}
mkdir -p "$out"
for src in "$isa"/rv64u{i,m,a,f,d,c}/*.S; do
    suite=$(basename "$(dirname "$src")")
    name=$(basename "$src" .S)
    bin=$out/$suite-$name
    ldflags=()
    if [[ $suite/$name == rv64uc/rvc ]]; then
        # Upstream puts its mutable compressed load/store fixture in .text.
        ldflags+=(-Wl,-N)
    fi
    "$cc" -march=rv64gc -mabi=lp64d -nostdlib \
        -nostartfiles -static -no-pie -Wl,--no-relax -Wl,-e,_start \
        "${ldflags[@]}" -I"$env_dir" -I"$isa/macros/scalar" "$src" -o "$bin"
    if timeout 20 "$emu" -cpu rva23u64 "$bin" >"$bin.log" 2>&1; then
        echo "PASS $suite/$name"
    else
        status=$?
        echo "FAIL $suite/$name (exit $status)" >&2
        exit "$status"
    fi
done
"$cc" -march=rva23u64 -mabi=lp64d -static -nostdlib "$env_dir/compressed.S" \
    -o "$out/compressed"
timeout 20 "$emu" -cpu rva23u64 "$out/compressed"
echo "PASS Zcb/Zcmop"
