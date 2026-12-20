#!/usr/bin/env bash
# Build one self-contained gfx942 ELF for all three guest paths.
set -eu
here=$(dirname "$(realpath "$0")")
"${AMDGPU_CLANG:-clang}" -target amdgcn-amd-amdhsa -mcpu=gfx942 -nogpulib -O2 \
    -c "$here/gemm.cl" -o "$1/gemm.o"
"${AMDGPU_LLD:-ld.lld}" -shared "$1/gemm.o" -o "$1/gemm.hsaco"
