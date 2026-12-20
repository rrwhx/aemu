#!/usr/bin/env bash
# Exercise Linux task switching with independent XMM and YMM markers.
set -eu
if [[ $# != 4 ]]; then
    echo "usage: $0 LINUX_SRC KERNEL_OUTPUT X86_64_EMULATOR TEST_OUTPUT" >&2
    exit 2
fi
src=$(realpath "$1")
kbuild=$(realpath "$2")
emu=$(realpath "$3")
here=$(dirname "$(realpath "$0")")
mkdir -p "$4"
out=$(realpath "$4")
for level in 1 3; do
    run="$out/v$level"
    mkdir -p "$run/root"
    ${CC:-gcc} -Os -march=x86-64 -static -nostdlib -fno-pie -no-pie -fno-stack-protector \
        -DXSTATE_LEVEL="$level" -I"$src/tools/include/nolibc" -I"$kbuild/usr/include" \
        "$here/task-xstate.c" -o "$run/root/init"
    (cd "$run/root" && printf '%s\n' init | cpio -o --quiet -H newc >"$run/xstate.cpio")
    timeout "${TIMEOUT:-300}" "$emu" --cpu "x86-64-v$level" -k "$kbuild/vmlinux" \
        --initrd "$run/xstate.cpio" </dev/null >"$run/boot.log" 2>&1
    grep -aq "AEMU_XSTATE_OK" "$run/boot.log"
    grep -aq "reboot: Power down" "$run/boot.log"
done

${CC:-gcc} -nostdlib -static -no-pie -Wl,-Ttext=0x101000,--build-id=none \
    "$here/checkpoint-xstate.S" -o "$out/checkpoint.elf"
printf '\001cckpt %s\nquit\n' "$out/xstate" |
    timeout 15 "$emu" --cpu x86-64-v3,+aes,+pclmulqdq -icount shift=3,sleep=off -m 64M -k "$out/checkpoint.elf" \
        >"$out/checkpoint.stdout" 2>"$out/checkpoint.log"
grep -q 'checkpoint saved' "$out/checkpoint.log"
checkpoint=$(sed -n 's/^.*checkpoint saved at instruction \([0-9][0-9]*\)$/\1/p' "$out/checkpoint.log")
test -n "$checkpoint"
timeout 15 "$emu" -restore "$out/xstate_icount_$checkpoint" </dev/null >"$out/resume.stdout"
test "$(cat "$out/resume.stdout")" = K
