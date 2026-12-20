#!/usr/bin/env bash
set -eu
if [[ $# != 3 ]]; then
    echo "usage: $0 QEMU_BUILD AEMU_BUILD OUTPUT" >&2
    exit 2
fi
qemu=$(realpath "$1")
aemu=$(realpath "$2")
here=$(dirname "$(realpath "$0")")
mkdir -p "$3"
out=$(realpath "$3")

for entry in i386:32 x86_64:64; do
    arch=${entry%:*}
    bits=${entry#*:}
    probe="$out/max-$arch"
    "${CC:-gcc}" -m"$bits" -static -nostdlib -fno-pie -no-pie "$here/max.S" -o "$probe"
    "$qemu/qemu-$arch" -cpu max "$probe"
    "$aemu/aemu-$arch" -cpu max "$probe"
done
