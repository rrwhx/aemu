# TT-Metalium host examples on AEMU Wormhole

Run the C++ examples from [TT-Metalium v0.84.0](https://github.com/tenstorrent/tt-metal/releases/tag/v0.84.0)
unchanged. The upstream runtime compiles firmware and kernels with SFPI and
runs the normal host program. TT-UMD opens `libaemu-wh.so` via
`TT_METAL_SIMULATOR`. The adapter implements the single-chip Wormhole
[libttsim C interface](https://github.com/tenstorrent/ttsim/blob/26ee6f8400ef3437dd572c86d5e66449eb75aa44/docs/libttsim_api.md)
with the same C objects that back `-device wormhole-pci`. Configuration,
BAR traffic and clock steps all go through `wh_transfer`. The adapter
forwards DMA to TT-UMD's host buffer callbacks.

This integration runs on the host and bypasses guest Linux and tt-kmd.
The [Wormhole Linux test](../wormhole-linux/README.md) exercises that path
separately. Only this optional test needs the upstream C++ SDK and SFPI.
The emulator and adapter build from C without any Tenstorrent binaries,
vendor simulator library, hardware or kernel module.

## Prepare a local SDK

Use an x86-64 Linux host with the normal AEMU build tools, CMake 3.22+,
Ninja, a C++20 compiler, curl, sha256sum and dpkg-deb. The Ubuntu 24.04
SDK uses `libopenmpi3t64`, `libhwloc15`, `libnuma1`, `libpmix2t64`,
`libatomic1`, `zlib1g` and `nlohmann-json3-dev`. If these SDK packages
are already unpacked, pass their `usr` directory as `--prefix`.

From the repository root, download the four release packages and check
their SHA-256 digests before extracting them into a private directory.
No packages are installed system-wide.

```sh
set -e
sdk="$PWD/build/metalium-0.84.0"
tests="$PWD/tests/functional/tt-metal"
base=https://github.com/tenstorrent/tt-metal/releases/download/v0.84.0
mkdir -p "$sdk"
unpack_sdk_packages() (
    cd "$sdk"
    while read -r digest package; do
        curl -fL --retry 3 "$base/$package" -o "$package"
    done < "$1"
    sha256sum -c "$1"
    while read -r digest package; do
        dpkg-deb -x "$package" .
    done < "$1"
)
unpack_sdk_packages "$tests/SHA256SUMS"
```

## Run

```sh
test=tests/functional/tt-metal/check.py
out=build/tt-metal
python3 "$test" --prefix "$sdk/usr" --build-dir "$out"
python3 "$test" --prefix "$sdk/usr" --build-dir "$out" --all
```

The smoke set covers the three compute RISCs printing from the device,
integer addition on a data movement RISC, tile addition and multi-core
matrix multiplication. `--all` selects 18 programs, including NoC tile
transfer, loopback, sharding, custom SFPI operations, an SFPU chain and
four matrix multiplication strategies. By default each program runs in
both slow dispatch (host BAR transfers) and fast dispatch (device queues
and host DMA). To generate just two kernel sets in a fresh directory, run

```sh
python3 "$test" --prefix "$sdk/usr" --build-dir build/metalium-kernels \
    --dispatch slow --example eltwise_binary --example matmul_single_core
```

The [Linux TT-Metalium kernel test](../tt-kernel/README.md) can reuse
`build/metalium-kernels/cache/slow` from this run.

The runner checks exit status, device messages or upstream result markers,
and the upstream Pearson correlation thresholds where reported. The
sharding example checks completion only. Every run must advance the AEMU
clock and transfer data in both directions over BARs. Fast dispatch must
also issue DMA reads and writes. Cycle counts describe simulated progress
and do not measure hardware performance.

Each build directory contains `build.log`, one `<mode>-<example>.log` per
execution, and SFPI output in `cache/<mode>/tt-metal-cache*/{firmware,kernels}`.
Use a fresh build directory when changing SDKs. The default timeout is 180
seconds per execution. Adjust it with `--timeout` and build parallelism
with `--jobs`. The runner enables device printing only for Hello World.

## Optional TT-NN C++ tests

With `libxtensor-dev` available, use the same shell and SDK directory to
add TT-NN from the same release.

```sh
unpack_sdk_packages "$tests/SHA256SUMS.ttnn"
python3 "$test" --prefix "$sdk/usr" --build-dir build/tt-nn --ttnn
```

The official `ttnn_example_add` creates a tiled 32×64 BF16 tensor, adds a
scalar and exits without reading the result. The second program,
[`ttnn.cpp`](ttnn.cpp), uses the public TT-NN API to compute `X = A + 1`
and `Y = X × B` on 64×64 tensors. It copies both results back and checks
all 8,192 values against independent scalar calculations. Small integer
inputs keep every partial sum exactly representable in BF16.
