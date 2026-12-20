#!/usr/bin/env bash
# Prepare one cross-gcc release for boot-matrix.py. Never run the bundled boot.sh.
set -euo pipefail

if (( $# != 3 )); then
    echo "usage: $0 ARCH {min|regular} IMAGE_DIR" >&2
    exit 2
fi

arch=$1
target=$arch
case $arch in
    i386) target=i686 ;;
    x86_64|aarch64|loongarch64|riscv64) ;;
    *) echo "Unknown guest architecture: $arch" >&2; exit 2 ;;
esac
case $2 in
    min) tag=latest-mini-kernels; suffix=-min ;;
    regular) tag=latest-images; suffix= ;;
    *) echo "Unknown kernel profile: $2" >&2; exit 2 ;;
esac

mkdir -p "$3"
root=$(realpath "$3")
dest=$root/boot$suffix-$arch
if [[ -e $dest || -L $dest ]]; then
    echo "Refusing to replace $dest" >&2
    exit 1
fi
tmp=$(mktemp -d "$root/.download.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"

archive=linux-$target-image$suffix.tar.gz
bundle=linux$suffix-$target
base=https://github.com/rrwhx/cross-gcc/releases/download/$tag
for file in SHA256SUMS.txt "$archive"; do
    curl -fsSL --retry 3 --retry-all-errors --connect-timeout 15 "$base/$file" -o "$file"
done

# Release tags roll forward. A mismatched download must fail before extraction.
sha=$(awk -v file="$archive" '$2 == file {print $1}' SHA256SUMS.txt)
[[ $sha =~ ^[0-9a-f]{64}$ ]] || { echo "Missing or ambiguous checksum for $archive" >&2; exit 1; }
printf '%s  %s\n' "$sha" "$archive" | sha256sum --check
mkdir image
files=(initrd.cpio config)
case $arch in
    i386|x86_64) files+=(vmlinux bzImage) ;;
    aarch64|riscv64) files+=(Image) ;;
    loongarch64) files+=(vmlinux) ;;
esac
members=("$bundle/manifests/image.txt")
for file in "${files[@]}"; do
    members+=("$bundle/boot/$file")
done
tar -xzf "$archive" --no-same-owner --strip-components=2 -C image "${members[@]}"
for file in image.txt "${files[@]}"; do
    if [[ ! -f image/$file || -L image/$file || ! -s image/$file ]]; then
        echo "Invalid image member: $file" >&2
        exit 1
    fi
done
printf '%s  %s\n' "$sha" "$archive" > image/SHA256SUMS.txt
cat image/image.txt image/SHA256SUMS.txt
mv -T image "$dest"
