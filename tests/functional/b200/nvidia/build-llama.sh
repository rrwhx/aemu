#!/usr/bin/env bash
# Build matching CPU and CUDA probes against an unmodified llama.cpp tree.
set -euo pipefail
if (( $# < 1 || $# > 2 )) || [[ $# == 2 && $2 != --inference ]]; then
    echo "usage: $0 OUTPUT_DIR [--inference]" >&2
    exit 2
fi
here=$(dirname "$(realpath "$0")")
mkdir -p "$1"
cd "$1"
mkdir -p src model tmp
export TMPDIR="$PWD/tmp"
version=b5046
manifest=llama.sha256
if [[ ${2:-} == --inference ]]; then
    version=b6500
    manifest=inference.sha256
fi
archive=llama.cpp-$version.tar.gz
if [[ -d src/ggml && ! -f $archive ]]; then
    echo "Use a separate build directory for $version" >&2
    exit 2
fi
repo=https://huggingface.co/ggml-org/models-moved/resolve/499bc8821c6b12b4e53c5bffcb21ec206f212d81
if [[ ! -f $archive ]]; then
    curl -fsSL --retry 3 --retry-all-errors \
        https://codeload.github.com/ggml-org/llama.cpp/tar.gz/refs/tags/"$version" -o "$archive"
fi
if [[ $version == b5046 && ! -f model/stories260K.gguf ]]; then
    curl -fsSL --retry 3 --retry-all-errors "$repo/tinyllamas/stories260K.gguf?download=true" \
        -o model/stories260K.gguf
fi
sha256sum -c "$here/$manifest"
tar -xzf "$archive" -C src --strip-components=1
# Match the non-AVX guest CPU and target SM100 machine code only.
common=(-DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DLLAMA_CURL=OFF
        -DCMAKE_PROJECT_llama.cpp_INCLUDE="$here/llama-probe.cmake"
        -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_SERVER=OFF -DGGML_OPENMP=OFF
        -DGGML_NATIVE=OFF -DGGML_BMI2=OFF -DGGML_AVX=OFF -DGGML_AVX2=OFF
        -DGGML_FMA=OFF -DGGML_F16C=OFF -DGGML_CCACHE=OFF)
if [[ $version == b6500 ]]; then
    common+=(-DAEMU_INFERENCE=ON)
fi
cmake -S src -B cpu "${common[@]}" -DGGML_CUDA=OFF
cmake -S src -B cuda "${common[@]}" -DGGML_CUDA=ON -DGGML_CUDA_NO_VMM=OFF \
    -DGGML_CUDA_GRAPHS=ON -DGGML_CUDA_FA=ON -DGGML_ALL_WARNINGS=OFF \
    -DCMAKE_CUDA_ARCHITECTURES=100-real -DCMAKE_CUDA_RUNTIME_LIBRARY=Shared
for profile in cpu cuda; do
    targets=(llama-simple llama-cli llama-probe)
    if [[ $version == b6500 ]]; then
        targets=(inference)
    fi
    if [[ $profile == cpu ]]; then
        targets+=(llama-quantize llama-convert-llama2c-to-ggml)
    fi
    cmake --build "$profile" --target "${targets[@]}" --parallel "${JOBS:-4}"
done
