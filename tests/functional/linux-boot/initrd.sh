#!/usr/bin/env bash
# Build an external cpio initrd using nolibc headers and a host generator.
set -eu

if [[ $# != 4 && $# != 5 ]]; then
    echo "usage: $0 ARCH NOLIBC_SOURCE NOLIBC_BUILD INITRD_FILE [STATIC_COREMARK]" >&2
    exit 2
fi
arch=$1
src=$(realpath "$2")
kbuild=$(realpath "$3")
archive=$(realpath -m "$4")
here=$(dirname "$(realpath "$0")")
gen="$kbuild/usr/gen_init_cpio"
if [[ ! -x $gen || ! -f $kbuild/usr/include/linux/reboot.h ]]; then
    echo "expected gen_init_cpio and exported Linux headers in $kbuild" >&2
    exit 2
fi

source "$here/fixtures.sh"
fixture=$(boot_fixture)
init="$here/init.c"
flags=()
if [[ $fixture == wormhole ]]; then
    init="$here/../wormhole-linux/init.c"
    flags+=(-iquote "$kbuild/tt-kmd")
elif [[ $fixture == b200 ]]; then
    init="$here/../b200/init.c"
    flags+=(-iquote "$here/../../../include")
elif [[ $fixture == mi300x ]]; then
    init="$here/../mi300x-linux/init.c"
    flags+=(-iquote "$here/../../../include")
elif [[ $fixture == nvme ]]; then
    init="$here/../nvme/init.c"
elif [[ $fixture == virtio ]]; then
    init="$here/virtio-init.c"
elif [[ $fixture == ethosu ]]; then
    init="$here/../ethosu-linux/init.c"
fi
coremark=
if [[ $# == 5 ]]; then
    if [[ $fixture != initrd ]]; then
        echo "Create the CoreMark and $fixture archives separately" >&2
        exit 2
    fi
    coremark=$(realpath "$5")
    [[ -f $coremark ]] || { echo "missing CoreMark executable: $5" >&2; exit 2; }
    init="$here/../../bench/system-coremark-init.c"
fi

if [[ $fixture == kfd ]]; then
    exec "$here/../mi300x-linux/kfd.sh" "$kbuild" "${HSAKMT_PREFIX:?set HSAKMT_PREFIX}" \
        "$archive" ${AMDGPU_FIRMWARE_DIR:+"$AMDGPU_FIRMWARE_DIR"}
fi

dest=$(dirname "$archive")
mkdir -p "$dest"
tmp=$(mktemp -d "$dest/.initrd.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT

if [[ $fixture == wormhole && -n ${WORMHOLE_KERNEL_CACHE:-} ]]; then
    init="$here/../tt-kernel/init.c"
    python3 "$here/../tt-kernel/pack.py" "$WORMHOLE_KERNEL_CACHE" >"$tmp/kernels.h"
    flags+=(-iquote "$tmp")
fi
python3 "$here/../../guest_toolchain.py" "$arch" --fixture "${flags[@]}" \
    -Os -nostdlib -static -no-pie -fno-pie -fno-stack-protector \
    -I"$src/tools/include/nolibc" -I"$kbuild/usr/include" -o "$tmp/init" "$init"
cat >"$tmp/initramfs.list" <<'EOF'
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
file /init init 0755 0 0
EOF
if [[ $fixture == wormhole ]]; then
    ln -s "$kbuild/tt-kmd/tenstorrent.ko" "$tmp/tenstorrent.ko"
    printf '%s\n' 'file /tenstorrent.ko tenstorrent.ko 0644 0 0' >>"$tmp/initramfs.list"
fi
if [[ $fixture == mi300x ]]; then
    "$here/../mi300x-linux/code-object.sh" "$tmp"
    echo 'file /gemm.hsaco gemm.hsaco 0444 0 0' >>"$tmp/initramfs.list"
fi
if [[ $fixture == b200 ]]; then
    if [[ -n ${B200_CUBIN:-} ]]; then
        cp -- "$B200_CUBIN" "$tmp/workloads.cubin"
    else
        python3 "$here/../b200/assemble.py" --ptxas "${PTXAS:-ptxas}" --output "$tmp"
    fi
    echo 'file /workloads.cubin workloads.cubin 0444 0 0' >>"$tmp/initramfs.list"
    if [[ -n ${B200_CUDA_CUBIN:-} ]]; then
        cp -- "$B200_CUDA_CUBIN" "$tmp/native.cubin"
        echo 'file /native.cubin native.cubin 0444 0 0' >>"$tmp/initramfs.list"
    fi
fi
if [[ -n $coremark ]]; then
    ln -s -- "$coremark" "$tmp/coremark"
    printf '%s\n' 'file /coremark coremark 0755 0 0' >>"$tmp/initramfs.list"
fi
(cd "$tmp" && "$gen" initramfs.list >initrd.cpio)
mv -fT -- "$tmp/initrd.cpio" "$archive"
