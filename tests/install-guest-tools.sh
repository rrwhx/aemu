#!/usr/bin/env bash
# Emit compiler settings for tests/guest_toolchain.py in GitHub Actions.
set -euo pipefail

if (( $# < 2 )); then
    echo "usage: $0 TOOLCHAIN_DIRECTORY ARCH..." >&2
    exit 2
fi

mkdir -p "$1"
dest=$(realpath "$1")
shift
cd "$dest"
version=15.2.0

# The edge mirror can time out before TLS negotiation. Use the same pinned
# digest on both endpoints and never extract an interrupted transfer.
fetch_toolchain() {
    local archive=$1 sha=$2 host
    local path="pub/tools/crosstool/files/bin/x86_64/$version/$archive"
    if [[ -f $archive ]] && printf '%s  %s\n' "$sha" "$archive" | sha256sum --check --status; then
        return
    fi
    for host in cdn.kernel.org mirrors.edge.kernel.org; do
        if curl -fsSL --connect-timeout 15 --speed-limit 16384 --speed-time 60 \
                --retry 1 --retry-all-errors "https://$host/$path" -o "$archive.part" &&
           printf '%s  %s\n' "$sha" "$archive.part" | sha256sum --check --status; then
            mv -- "$archive.part" "$archive"
            return
        fi
        echo "Could not fetch and verify $archive from $host" >&2
    done
    rm -f -- "$archive.part"
    return 1
}

for arch in "$@"; do
    case $arch in
        loongarch64)
            if command -v loongarch64-linux-gnu-gcc >/dev/null; then
                echo CROSS_COMPILE_LOONGARCH64=loongarch64-linux-gnu-
                continue
            fi
            sha=1f00c5ca79ed1fc75a6ee84964dcf8ae00f487e7d6a084d91e46a70910ca41a0 ;;
        aarch64) sha=a3b99f6f979ed427d43fbb9cfabfa2ca40e2f4e830dff9a37520d828ebc63e4d ;;
        riscv64) sha=b54e712dc3760d794203c2de9f0d4e31da601b1a40eee9fb943643006e0977f4 ;;
        *) echo "Unsupported toolchain: $arch" >&2; exit 2 ;;
    esac

    archive="x86_64-gcc-$version-nolibc-$arch-linux.tar.xz"
    fetch_toolchain "$archive" "$sha"
    tar -xf "$archive"
    prefix="$dest/gcc-$version-nolibc/$arch-linux/bin/$arch-linux-"
    test -x "${prefix}gcc"
    echo "CROSS_COMPILE_${arch^^}=$prefix"
    if [[ $arch != loongarch64 ]]; then
        # Use the distro's target headers and startup objects for the
        # glibc tests. The kernel.org toolchains have no target libc.
        sysroot="/usr/$arch-linux-gnu"
        test -f "$sysroot/lib/Scrt1.o"
        printf 'CC_%s="%sgcc" -B"%s/lib/" -isystem "%s/include"\n' \
            "${arch^^}" "$prefix" "$sysroot" "$sysroot"
    fi
done
