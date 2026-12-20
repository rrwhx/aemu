#!/usr/bin/env bash
# Optional test inputs. The simulator and its normal tests need none of these.
set -euo pipefail
if (( $# != 1 )); then
    echo "usage: $0 OUTPUT_DIR" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
mkdir -p "$1"
cd "$1"
model=https://huggingface.co/karpathy/tinyllamas/resolve/0bd21da7698eaf29a0d7de3992de8a46ef624add/stories260K
code=https://raw.githubusercontent.com/karpathy/llama2.c/350e04fe35433e6d2941dce5a1f53308f87058eb
for file in stories260K.bin tok512.bin run.c LICENSE; do
    case "$file" in
        *.bin) url="$model/$file?download=true" ;;
        *) url="$code/$file" ;;
    esac
    curl -fsSL --retry 3 --retry-all-errors "$url" -o "$file"
done
sha256sum -c "$here/stories.sha256"
