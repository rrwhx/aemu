# NVIDIA Linux driver and CUDA samples on GB100

These optional tests boot Linux with `-device gb100-pci`. The guest runs
NVIDIA's open kernel modules, `libcuda.so.1` and CUDA Runtime. Only the
test image needs the vendor files. The host runs the C interpreter without
a GPU.

Use this guide for the x86-64 workload suite. For AArch64 or a smaller
driver test, see [memory, process isolation and notification checks](driver-checks.md).
That guide covers NVML, BAR1 resizing, PCIe atomics, UVM migration and
recovery after channel faults.

| NVIDIA CUDA Samples 12.8 | What a passing result checks |
| --- | --- |
| [deviceQueryDrv](https://github.com/NVIDIA/cuda-samples/tree/v12.8/Samples/1_Utilities/deviceQueryDrv) | Driver API initialization, enumeration and properties |
| [deviceQuery](https://github.com/NVIDIA/cuda-samples/tree/v12.8/Samples/1_Utilities/deviceQuery) | Runtime API enumeration and properties |
| [vectorAdd](https://github.com/NVIDIA/cuda-samples/tree/v12.8/Samples/0_Introduction/vectorAdd) | Device allocations, two host-to-device copies, a native kernel launch, readback and the sample's CPU check of 50,000 results |
| matrixMul | Blocked FP32 multiply with shared memory, barriers, events and 301 launches |
| reduction | Multiple passes with device-to-device copies, integer warp reduction and floating-point shuffles |
| simpleAtomicIntrinsics | 11 integer atomic checks, including compare-and-swap |
| simpleStreams | Pinned host memory, events, four streams and validation of every element |
| transpose | Eight copy and transpose kernels, including diagonal tile addressing |
| scan | All 17 short and large array sizes with CPU comparisons |
| matrixMulCUBLAS | NVIDIA cuBLAS SGEMM and the sample's CPU matrix comparison |
| cudaTensorCoreGemm | The high-performance WMMA kernel with FP16 inputs, FP32 accumulation and CPU verification |

The [device model](../../../../hw/accel/b200/README.md#nvidia-driver-interface)
implements the guest-visible GSP-RM protocol in C. The driver loads the
real `gsp_ga10x.bin` and, with R620, `ucodes_ga10x.bin`. AEMU reads
the registered firmware pages and models
the messages expected by the driver. It does not run firmware instructions.
The model reports a small logical topology, fixed clocks and 512 MiB
of local memory by default. Set `GB100_VRAM=2G` for [run.sh](run.sh)
to pass `-device gb100-pci,vram=2G`. Use `GUEST_RAM` to size Linux RAM
separately. With `GB100_VRAM=256G` and R620.70.10, `deviceQueryDrv`
reported 261,556 MiB available and `vectorAdd` verified 50,000 results.
These checks do not allocate the entire framebuffer.
Discovery results do not establish that every reported CUDA
capability works. The tested cases cover resident mappings, explicit
prefetch, replayable faults and two-device PCIe transfers. Graphics and
NVLink are outside this model.

## Prepare the guest

The following commands run from the AEMU repository on x86-64 Linux.
They use Linux 7.0.7, the NVIDIA 580.196.11 Ubuntu 24.04 packages and
CUDA 12.8.1 with a supported host compiler. Supply the Linux source
directory and the CUDA installation. Use a separate output tree for the
guest kernel. The supplied configuration is a test kernel for a single
emulated CPU. `CONFIG_TEST_HMM=m` selects the memory notifier interfaces
needed to build UVM. The guest does not load the HMM test module.

Configure AEMU once from the source root and build the x86-64 system emulator.

```sh
./configure
make -C build -j8 aemu-system-x86_64
```

Examples that run `build-stat/aemu-system-x86_64` also need instruction
statistics. Prepare that build once in a separate directory.

```sh
./configure --build-dir="$PWD/build-stat" --enable-stat
make -C build-stat -j8 aemu-system-x86_64
```

Stay in the AEMU source root to prepare the guest kernel. Set `WORK_DIR`
to choose where to store the kernel build, downloads and guest images.
The default parent directory is `build/tests`.

```bash
work=$(realpath -m "${WORK_DIR:-build/tests}/gb100-test")
linux=$(realpath /path/to/linux-7.0.7)
cuda=/usr/local/cuda-12.8
here=tests/functional/b200/nvidia
mkdir -p "$work"/{kernel,packages,src,tmp}
export TMPDIR="$work/tmp"
cp "$here/guest_defconfig" "$work/kernel/.config"
make -C "$linux" ARCH=x86_64 O="$work/kernel" olddefconfig
make -C "$linux" ARCH=x86_64 O="$work/kernel" -j12 vmlinux modules
```

Use the matching packages from the [NVIDIA driver repository](https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/x86_64/).
The packages are extracted locally. No kernel module is installed or loaded
on the host. For the upstream build and versioning requirements see the
[open driver README](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/580.196.11).

```bash
repo=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/x86_64
for package in nvidia-kernel-source-580-open nvidia-firmware-580 libnvidia-compute-580; do
    file=${package}_580.196.11-1ubuntu1_amd64.deb
    curl -fL "$repo/$file" -o "$work/packages/$file"
done
(cd "$work/packages" && sha256sum -c "$OLDPWD/$here/packages.sha256")
for file in "$work"/packages/*_580.196.11-1ubuntu1_amd64.deb; do
    dpkg-deb -x "$file" "$work/packages"
done
modules="$work/packages/usr/src/nvidia-580.196.11"
make -C "$modules" -j12 SYSSRC="$linux" SYSOUT="$work/kernel" \
    KERNEL_UNAME="$(cat "$work/kernel/include/config/kernel.release")" \
    NV_KERNEL_MODULES="nvidia nvidia-uvm" modules
```

Use one matching set of kernel modules, firmware and user-space driver
libraries per guest image. The `vmGraph` check also passed with 580.178.04.
For that version, change the version in the R580 commands above and use
[its checksum file](packages-580.178.04.sha256).

### R595 and R620 drivers

Keep the same Linux build, CUDA 12.8.1 toolkit and sample binaries.
Use a clean test directory for each version so that `$work/packages`
contains one driver. Choose `595.91.07`, `620.70.06` or `620.70.10`.
The Ubuntu 24.04 R620 open module sources are in `nvidia-dkms-open`.
The [packing script](pack.sh) reads the list of GA10x firmware files
from the built module. No additional emulator option is required.

```bash
repo=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/x86_64
version=620.70.10
case "$version" in
    595.91.07) source_package=nvidia-kernel-source-open ;;
    620.70.06|620.70.10) source_package=nvidia-dkms-open ;;
esac
for package in "$source_package" nvidia-firmware libnvidia-compute; do
    file=${package}_${version}-1ubuntu1_amd64.deb
    curl -fL "$repo/$file" -o "$work/packages/$file"
done
(cd "$work/packages" && sha256sum -c "$OLDPWD/$here/packages-$version.sha256")
for file in "$work"/packages/*_${version}-1ubuntu1_amd64.deb; do
    dpkg-deb -x "$file" "$work/packages"
done
modules="$work/packages/usr/src/nvidia-$version"
make -C "$modules" -j12 SYSSRC="$linux" SYSOUT="$work/kernel" \
    KERNEL_UNAME="$(cat "$work/kernel/include/config/kernel.release")" \
    NV_KERNEL_MODULES="nvidia nvidia-uvm" modules
```

The R595 checks cover `deviceQueryDrv`, `vectorAdd`, `vmGraph` with both
negative cases, `peer`, `tile` and `cutlassGemm`. The single-GPU tests also
passed with 580.196.11 and 595.91.07 for `cdpSimpleQuicksort`, `dynamic`,
`dependent`, `tensorMap`, `cutlassGen`, `cutlassFmha`, `cutlassMla`,
`cutlassFp4`, `cutlassGrouped`, `cutlassSparse` and `flashinferDecode`.
A six-token Stories42M
run with `llama-cli -fa` and the prompt `Once upon a time` also matched the
CPU build. Both Flash Attention kernels were identified using the
[GPU profile](#gpu-profiles).

Both R620 versions passed `deviceQueryDrv`, `vectorAdd`, `vmGraph`,
`cutlassGemm`, `cutlassGrouped`, `cutlassSparse` and `cdpSimpleQuicksort`.
The [620.70.10 driver](https://docs.nvidia.com/datacenter/tesla/tesla-release-notes-620-70-10/index.html)
also passed both `vmGraph` fault cases, the runtime query, stream and
atomic samples, the Transformer block, the attention and FP4 tests,
`texture`, `tensorMap`, `blackwell`, `dynamic`, `dependent` and `deviceGraph`.
The test runner checks each guest result
and the GB100 submission log. The CUDA driver version printed by
`deviceQueryDrv` describes the guest driver. These checks use CUDA 12.8
applications. The [CUDA 13.5 checks](#cuda-135-applications) build the
applications with the newer toolkit as well.

R620 logs can include messages about missing PCI port handles, SR-IOV,
CCU sample size and GPU operation event import. These optional facilities
are outside the tested compute path. The model supports unencrypted
GSP messages and a subset of the driver's resource manager commands.

## Build the three basic samples

The NVIDIA redist toolkit uses `lib` where some installations use `lib64`.
Set `CUDA_INCLUDE` for the packing script if the headers are outside the
directory adjacent to the library directory. The two runtime samples
link dynamically. The text in their stock startup banners is fixed.

```bash
base=https://raw.githubusercontent.com/NVIDIA/cuda-samples/v12.8
for file in helper_cuda_drvapi.h helper_cuda.h helper_string.h; do
    curl -fL "$base/Common/$file" -o "$work/src/$file"
done
for sample in deviceQuery deviceQueryDrv; do
    curl -fL "$base/Samples/1_Utilities/$sample/$sample.cpp" -o "$work/src/$sample.cpp"
done
curl -fL "$base/Samples/0_Introduction/vectorAdd/vectorAdd.cu" -o "$work/src/vectorAdd.cu"
(cd "$work/src" && sha256sum -c "$OLDPWD/$here/samples.sha256")
lib="$cuda/lib64"
test -d "$lib" || lib="$cuda/lib"
"$cuda/bin/nvcc" -I"$work/src" -O2 -arch=sm_100a \
    -c "$work/src/vectorAdd.cu" -o "$work/vectorAdd.o"
g++ -o "$work/vectorAdd" "$work/vectorAdd.o" -L"$lib" -lcudart -ldl -pthread
g++ -std=c++14 -I"$work/src" -I"$cuda/include" -O2 "$work/src/deviceQuery.cpp" \
    -L"$lib" -lcudart -o "$work/deviceQuery"
g++ -std=c++14 -I"$work/src" -I"$cuda/include" -O2 "$work/src/deviceQueryDrv.cpp" \
    "$work/packages/usr/lib/x86_64-linux-gnu/libcuda.so.1" -ldl -o "$work/deviceQueryDrv"
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/official.cpio"
```

## CUDA 13.5 applications

Use the R620.70.10 guest above and a separate CUDA 13.5.1 installation.
The tested build used nvcc 13.5.79, CUDART 13.5.76, cuBLAS 13.11.0.59
and GCC 13. Set `cuda` to the toolkit root. For separate cuBLAS packages
set `CUBLAS_INCLUDE` and `CUBLAS_LIB_DIR` to their header and library
directories. The script reads the library major version from
`cublas_api.h`. The [13.5 samples](https://github.com/NVIDIA/cuda-samples/tree/0ec046d5e99d7214cc8e9fbac2cc1e66f3019878)
place C++ programs in `cpp/`. Use a fresh output directory for each toolkit.

```bash
git clone --depth 1 --branch v13.5 https://github.com/NVIDIA/cuda-samples.git "$work/samples13"
export CUDA_DRIVER_LIB_DIR="$work/packages/usr/lib/x86_64-linux-gnu"
lib="$cuda/lib64"
test -d "$lib" || lib="$cuda/lib"
apps=(matrixMul simpleAtomicIntrinsics cudaTensorCoreGemm cdpSimpleQuicksort
      vmGraph tensorMap dependent dynamic deviceGraph transformer lowPrecision blasShapes)
CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/samples13" "$work/cuda13" \
    vectorAdd deviceQueryDrv deviceQuery "${apps[@]}"
bin="$work/cuda13/bin"
cp "$bin"/{vectorAdd,deviceQueryDrv,deviceQuery} "$work/"
extras=()
for app in "${apps[@]}"; do extras+=("$bin/$app"); done
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$bin/vectorAdd" "$bin/deviceQueryDrv" "$bin/deviceQuery" "$work/cuda13.cpio" "${extras[@]}"
for app in vectorAdd deviceQueryDrv deviceQuery "${apps[@]}"; do
    "$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" \
        "$work/cuda13.cpio" "$work/results/cuda13-$app" "$app" || exit 1
done
```

The 13.5 `vectorAdd` uses 1,024 managed elements. The runner requires a
matching CPU result, four CTAs and a replay in the GPU log. The new
`simpleAtomicIntrinsics` prints the contents of its arrays. The runner
checks all ten elements for add, maximum and compare-and-swap with each
of the three atomic APIs. The non-atomic rows intentionally race.
The 12.8 checks below retain their original result and copy requirements.

## Build the additional compute samples

Use the [CUDA Samples 12.8 sources](https://github.com/NVIDIA/cuda-samples/tree/db3eea23946bca2e90a75eca2b5b3e07158a9e11).
The build needs the CUDA profiler API header along with the C++ compiler,
`nvcc`, runtime headers and CCCL. The optional `matrixMulCUBLAS` sample also
needs cuBLAS headers and the shared libraries `libcublas.so.12` and
`libcublasLt.so.12`. The tested cuBLAS version is 12.8.4.1. For a separate
cuBLAS installation, export `CUBLAS_INCLUDE` and `CUBLAS_LIB_DIR` before
building and packing. The packing script includes the dynamic dependencies
in the initrd. Omit `matrixMulCUBLAS` from the list to keep the image small.

```bash
git clone --depth 1 --branch v12.8 https://github.com/NVIDIA/cuda-samples.git "$work/cuda-samples"
samples=(matrixMul reduction simpleAtomicIntrinsics simpleStreams transpose
         scan matrixMulCUBLAS cudaTensorCoreGemm cdpSimpleQuicksort)
CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/cuda-samples" "$work/extra" "${samples[@]}"
extras=()
for sample in "${samples[@]}"; do
    extras+=("$work/extra/bin/$sample")
done
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/compute.cpio" \
    "${extras[@]}"
```

[build-samples.sh](build-samples.sh) keeps the checkout intact. Three programs
have compile-time workload sizes. The default tests make the following
changes to copies in the build directory.

| Program | Upstream workload | Default test |
| --- | --- | --- |
| simpleStreams | 16,777,216 integers | 65,536 integers, still four streams and 100 iterations |
| scan | 6,815,744 integers, 100 repetitions per size | 262,144 integers, one repetition per size |
| cudaTensorCoreGemm | 4096 × 4096 × 4096 | 256 × 256 × 256 |

`FULL_SIZE=1` at build time retains the original sizes. The build always
enables the Tensor Core sample's `CPU_DEBUG` check. A full CPU reference
GEMM in an interpreted guest can take a very long time. Set `TIMEOUT` in
seconds to raise the 300-second default for long jobs. The other samples
use the original sources and, where available, command line size options.

## Run and diagnose

The [recursive quicksort sample](https://github.com/NVIDIA/cuda-samples/tree/v12.8/Samples/3_CUDA_Features/cdpSimpleQuicksort)
uses nvcc device linking. The runner supplies `-num_items=1024`, checks the
sample's sorted result and compares the number of child submissions with
the total number of entries processed by the completion queue.
To exercise queue growth with more recursive launches, override the size.
With 580.196.11 this run submitted and completed 1,674 child grids.

```bash
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/compute.cpio" \
    "$work/results/quicksort-16384" cdpSimpleQuicksort -num_items=16384
```

The x86 runner uses `Nehalem,+aes,+pclmulqdq,+sha-ni` for a pre-AVX CPU
with PAT and explicit crypto extensions. The extra extensions are test
settings. Earlier runs used `Westmere,sha-ni=on`. No initcalls
or crypto tests are skipped. The runner records the boot arguments in
`serial.log`. It requires the sample's success marker, exit status zero,
poweroff and a successful emulator exit. Each sample boots separately.

```bash
for mode in 0 1; do
    for sample in deviceQueryDrv deviceQuery vectorAdd; do
        DETERMINISTIC=$mode "$here/run.sh" build/aemu-system-x86_64 \
            "$work/kernel/vmlinux" "$work/official.cpio" \
            "$work/results/$mode-$sample" "$sample"
    done
done
```

For the extended image, the same runner accepts sample arguments after
the program name. Supplying any arguments replaces that sample's defaults.

```bash
for mode in 0 1; do
    for sample in "${samples[@]}"; do
        DETERMINISTIC=$mode "$here/run.sh" build/aemu-system-x86_64 \
            "$work/kernel/vmlinux" "$work/compute.cpio" \
            "$work/results/$mode-$sample" "$sample"
    done
done
for type in float double; do
    "$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/compute.cpio" \
        "$work/results/reduction-$type" reduction -n=32768 -threads=128 -kernel=4 -type="$type"
done
```

The default integer reduction uses kernel 7. The floating-point tests use
kernel 4. Some kernel 7 floating-point configurations, including 8,192
inputs and 128 threads, give incorrect results with the tested compiler.
The final block has 16 threads and the final reduction operates on a
single active lane. The compiled code doubles its value five times.
The sample uses shuffles with inactive sources, whose results are
[undefined in PTX](https://docs.nvidia.com/cuda/archive/12.8.1/parallel-thread-execution/index.html#data-movement-and-conversion-instructions-shfl-sync).
The runner checks the printed result because this sample can exit zero
after a failed comparison.

A successful run also requires matching QMD launches and completions.
The runner rejects unexpected faults, stopped channels, driver teardown
assertions and Tensor Core mismatches. Each compute channel retains its
own grid. In one device callback the host thread runs up to two compute
quanta and services one command channel. The streams test checks ordering
and results. Guest timings and throughput do not predict hardware performance.

The CUDA 12.8 vector addition run should show 196 blocks of 256 threads, the
sample's `Test PASSED` and `/vectorAdd exit=0`. The runner also checks
`gb100.log` for the QMD 4.1 launch, successful grid completion and the
three 200,000-byte data transfers.
The runner's `-d gb100` also records unsupported requests. Some are
optional, including the private binary API probe, Z-cull, ROP and CCU
telemetry. The Linux driver may log missing SR-IOV or PCIe port support
on this single root bus. The optional [driver probe](driver.c) runs in a
fresh guest process after a nonzero sample exit and prints the first
CUDA initialization, context or allocation failure.

The default [PCI tests](../../pci/check.py) use synthetic descriptors
and a checked-in machine code sample assembled from [kernels.ptx](../kernels.ptx).
They do not download software or require the CUDA toolkit.

## Functional checks

The following programs use the same guest and NVIDIA driver as the
official samples. They check results against independent CPU calculations.

| Program | Workload |
| --- | --- |
| [vmGraph](vmGraph.cu) | Test aliases in a 32 GiB VA reservation, three replays of a 256-kernel chain, the default async allocation pool, managed prefetch and fault replay during an atomic add and a global-to-shared copy. A second stream waits for the copied tile. |
| [dependent](dependent.cu) | Run Programmatic Dependent Launch, then replay a captured pair of kernels three times after destroying the graph and capture stream. Verify ranks in three two-block clusters. The same binary runs on the [host adapter](../../../../cuda/README.md#dependent-launches-and-graph-replay). |
| [dynamic](dynamic.cu) | Launch two child grids from a parent kernel twice. The tail-launched kernel must see the values produced by the fire-and-forget child. |
| [conditional](conditional.cu) | Update executable graph parameters and check device-selected if/else, while and switch nodes, including zero iterations and an unmatched switch value. |
| [deviceGraph](deviceGraph.cu) | Launch an uploaded child graph from a parent graph on the GPU. Check the child result and device-side submission status twice each for tail launch and fire-and-forget. |
| [cooperative](cooperative.cu) | Exchange data among four CTAs using two calls to `grid.sync()`. |
| [blackwell](blackwell.cu) | Verify TMA row permutation, convolution patches, bulk addition, tiled maximum and a fused QKᵀ, softmax and PV kernel with TMEM inputs. |
| [tensorMap](tensorMap.cu) | Rebind a tensor map, check packed FP4 and FP6 loads and verify the bytes after an FP6 store. Check 1D prefetch, load, store and reduction at a map boundary. |
| [texture](texture.cu) | Read linear, pitched and CUDA array resources. Check 1D filtering, bilinear interpolation, normalized RGBA, surface reads and writes, and a 37×27 array round trip. |
| [precision](precision.cu) | Round-trip FP16, BF16, FP4 E2M1 and FP8 E4M3 values and compare chained FP16 and BF16 matrix products against FP64 sums. |
| [resnet18 and resnet50](resnet.cpp) | Run the pretrained FP16 classifiers on one 224×224 image. Verify intermediate tensors, the predicted class and actual Tensor Core instructions. |
| [vit](vit.cu) | Run pretrained ViT-B/16 with cuBLAS and CUDA kernels. Compare 26 tensors with NumPy. |
| [tensorrt](tensorrt.cpp) and [trtConv](trtConv.cpp) | Build and reload a linear layer and a dynamic FP16 convolution. Check all outputs on the CPU. |
| [trtInt8 and trtFp8](quant-attention.py) | Check a two-head attention network with quantized projections, all 8,192 outputs and the executed Tensor Core instruction family. |
| [trtNvfp4](trtNvfp4.cpp) | Check a dynamic FP4 projection with E4M3 block scales against the scalar product of the decoded values. |
| [trtMnist](trtMnist.cpp), [trtResNet18 and trtVit](trtVision.cpp) | Parse ONNX models with NVIDIA's parser and compare TensorRT predictions with independent references. |
| [fusion](fusion.cpp) | Use the cuDNN Backend API to execute a convolution, residual addition and ReLU in one graph. Check 8,192 outputs and the Tensor Core profile. |
| [convolution](convolution.cpp) | Compare 3×3 FP32, FP16, BF16, INT8 and grouped FP32 convolutions, inference batch normalization and max pooling with scalar results. |
| [mnist](mnist.cpp) | Run the pretrained MNIST-12 classifier with cuDNN and cuBLAS. Compare intermediate outputs, the model's reference logits and ten test labels. |
| [fft](fft.cpp) | Compare a 64-point complex cuFFT transform to a scalar DFT and check the inverse. |
| [sparse](sparse.cpp) | Use cuSPARSELt to compress FP16, INT8 and E4M3 matrices. Compare all 16,384 FP16 outputs of each 2:4 sparse GEMM with CPU dot products. |
| [tile](tile.cu) | Check a 32 KiB TMA transfer with page replay, multicast, paired Gather4, shared-memory exchange, interleaved loads, wide IM2COL and masked stores. |
| [peer](peer.cu) | Check two independent devices, a staged copy, a kernel accessing remote memory and a peer copy. |
| [operations](operations.cu) | Capture and replay a two-stream graph. Check launch geometry, FP16/BF16 math, 64-bit warp matches, local and constant memory, and atomic updates from two warps. |
| [cutlassPrimitives](cutlassPrimitives.cu) | Run CUB warp collectives, block scans, histograms and radix sorts, CuTe prefetch and CUTLASS vector loads. |
| [lowPrecision](lowPrecision.cpp) | Run FP16 and BF16 GEMMs through both cuBLAS and cuBLASLt. |
| [cutlassFmha](cutlassFmha.cu) | Run CUTLASS example 77’s warp-specialized forward attention kernel with FP16 and FP8 E4M3 inputs. Check every output against scalar scaled dot-product attention, including causal masking with FP16 inputs. |
| [cutlassGen](cutlassGen.cu) | Run two grouped-query decoding steps with FP8 E5M2 inputs. Compare 4,096 outputs across two steps and both full KV buffers after each update. |
| [cutlassMla](cutlassMla.cu) | Decode two sequences with paged multi-head latent attention (MLA). Compare 131,072 output elements and 256 log-sum-exp values. |
| [cutlassFp4](cutlassFp4.cu) | Quantize FP32 inputs on the GPU and check packed values, scale factors and all 16,384 outputs of each NVFP4 and MXFP4 GEMM. |
| [cutlassGrouped](cutlassGrouped.cu) | Route 24 tokens to two of three experts, run two grouped FP8 products and check the weighted output for each token. |
| [cutlassSparse](cutlassSparse.cu) | Compress on the GPU and check four paired-CTA sparse products against dense CPU references. |
| [flashinferDecode](flashinferDecode.cu) | Append to non-contiguous KV pages, reuse a request slot and compare ordinary and split-KV decode with a scalar reference. |
| [cutlassGemm](cutlassGemm.cu) | Run an SM100 two-CTA FP16 kernel built from CUTLASS headers. |
| [blasShapes](blasShapes.cpp) | Run 137 × 67 GEMV in both directions with vector increments of two and three. Verify three strided 33 × 17 × 65 products with transposed A, nonzero beta and padded leading dimensions. Check the padding as well as the outputs. |
| [transformer](transformer.cu) | Check a single-head FP32 decoder block with 16 tokens, width 32 and 64 hidden units. Check intermediate results after RMSNorm, projections, masked softmax, attention, residuals and the SiLU feed-forward network. |

`cutlassGemm` and `lowPrecision` use [the same inputs and verifier](dense.h). Each
128 × 128 × 128 multiply uses signed, exactly representable inputs and
checks all 16,384 FP32 outputs. The GPU trace must show a two-CTA cluster.
The programs share [CUDA error and result helpers](check.cuh).

Use the environment from the compute sample build above. `vmGraph`,
`tile`, `blackwell`, `tensorMap` and `cutlassGemm` link against the CUDA driver library.
The CUTLASS tests use [CUTLASS 3.9.2](https://github.com/NVIDIA/cutlass/tree/ad7b2f5e84fcfa124cb02b91d5bd26d238c0459e).
The `flashinferDecode` build uses the headers from
[FlashInfer v0.2.5](https://github.com/flashinfer-ai/flashinfer/tree/v0.2.5/include/flashinfer).
`blasShapes` needs cuBLAS. `lowPrecision` also uses cuBLASLt.
Remove programs from `checks` to skip their dependencies. The emulator
build needs none of these source checkouts.

```bash
git clone --depth 1 --branch v3.9.2 https://github.com/NVIDIA/cutlass.git "$work/cutlass"
export CUTLASS_ROOT="$work/cutlass"
export CUDA_DRIVER_LIB_DIR="$work/packages/usr/lib/x86_64-linux-gnu"
git clone --depth 1 --branch v0.2.5 https://github.com/flashinfer-ai/flashinfer.git "$work/flashinfer"
export FLASHINFER_ROOT="$work/flashinfer"
checks=(operations precision vmGraph dependent deviceGraph dynamic conditional tile tensorMap peer transformer texture
        lowPrecision blasShapes
        cutlassPrimitives cutlassGemm cutlassFmha cutlassGen cutlassMla cutlassFp4 cutlassGrouped cutlassSparse
        flashinferDecode)
CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/cuda-samples" "$work/extra" "${checks[@]}"
bins=()
for app in "${checks[@]}"; do
    bins+=("$work/extra/bin/$app")
done
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/advanced.cpio" \
    "${bins[@]}"
for app in "${checks[@]}"; do
    "$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/advanced.cpio" \
        "$work/results/$app" "$app"
done
```

Both `deviceGraph` and `dynamic` use nvcc device linking. The first
submits an uploaded graph from the GPU. The second uses
[CUDA Dynamic Parallelism](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-c-programming-guide/index.html#cuda-dynamic-parallelism)
to launch child kernels directly. The runner checks device submissions
in both traces and requires completion queue service for the child grids.
These tests use the guest driver.

### Single-GPU inference checks

The `operations`, `tensorMap`, `tile`, `blackwell` and `flashinferDecode`
checks also passed in an [AArch64 guest with 64 KiB pages](driver-checks.md#prepare-an-aarch64-image-with-64-kib-pages).
That run used R620.70.10 and CUDA 13.5.1. All five passed again with
`DETERMINISTIC=1` and `GB100_REBAR=1`.

The attention probes share a [CPU reference](computeCheck.cuh) that
computes scaled dot products and a stable softmax with double-precision
accumulation. Each test compares every output with this reference.

The `cutlassFmha` test includes the upstream
[Blackwell FMHA headers](https://github.com/NVIDIA/cutlass/tree/v3.9.2/examples/77_blackwell_fmha).
It uses one 64-dimensional head with 256 queries and 256 keys. The two
128-key tiles exercise the running softmax update. The causal case
limits row `i` to keys 0 through `i`. Absolute error thresholds for these
inputs are 0.001 for FP16 and 0.01 for FP8.

`cutlassGen` groups eight query heads around two KV heads. The initial
lengths are 63 and 129 tokens, with swapped cache slots. Each step appends
one key and value per KV head. The CPU checks both writes and untouched
cache bytes. The maximum absolute error allowed for the FP16 outputs is
0.025 against the reference computed from the same E5M2 inputs. `cutlassMla` uses two CTAs, a 512-element latent vector and
64 rotary components. The two sequences contain 93 and 173 tokens, so
only the latter crosses a 128-token page boundary.

`flashinferDecode` calls the FlashInfer prefill and decode append kernels.
Physical pages alternate between the two ends of the allocation.
After each append, the CPU checks the entire key and value buffers,
including unused bytes. It compares ordinary and split decoding with
a double-precision attention and log-sum-exp reference.

The first two prompts have 37 and 89 tokens. Two longer requests cross
16-token page boundaries at 512 and 1,008 tokens. In the final test one
request grows from 2,047 to 2,050 tokens. The other starts again at one
token on the same physical pages.

`operations` checks each component of the old `float4` values returned
by 64 competing threads. Each component must contain every previous
value once. Components may have different orders. The kernel also
checks `float2` addition and a single winner for block-scoped CAS.
Four additional grids request 1, 2, 4 and 8 KiB of dynamic shared memory.
Each of 16 CTAs checks the last word of its allocation and reports
`%smid`, `%nsmid` and `%dynamic_smem_size` for host validation.
One more grid checks the CUDA intrinsics for saturated FP16 pair addition,
multiplication and fused multiply-add, plus BF16 pair minimum and maximum.
It also checks `__match_any_sync` and `__match_all_sync` against CPU masks.
One warp has repeated keys that require both 32-bit words to distinguish.
The other warp shares one 64-bit key.

For a short check, `cutlassPrimitives` launches eleven single-block grids.
The segmented sums use five-element segments with a short final segment.
Three multi-warp grids check atomic updates to shared histogram bins,
stable compaction by prefix sum and stable descending sort of key-value pairs.
The test checks every result and verifies that stores leave unused
output words untouched.

`cutlassFp4` uses the block-scaled GEMM builder from
[CUTLASS example 72](https://github.com/NVIDIA/cutlass/tree/v3.9.2/examples/72_blackwell_narrow_precision_gemm).
The deterministic inputs have exactly representable block scales. NVFP4
uses one E4M3 scale per 16 values and MXFP4 uses one UE8M0 scale per 32.
The CPU chooses the nearest E2M1 value with ties to even, then evaluates
the product of a 128×256 matrix and a 256×128 matrix. This input permits
an exact FP32 result check.

`cutlassGrouped` uses the grouped GEMM builder from
[CUTLASS example 75](https://github.com/NVIDIA/cutlass/tree/v3.9.2/examples/75_blackwell_grouped_gemm).
This small mixture of experts uses deterministic inputs. The GPU computes
the top two gate scores for each token, normalizes their weights and
assigns rows to the selected experts. These row counts determine the
group shapes on the device. A ReLU followed by E4M3 conversion connects
the two projections. The CPU checks the routes, weights, 12,288 FP16
projection values and 3,072 combined outputs. The absolute error limit
for the combined outputs is 0.0001.

`cutlassSparse` uses the compressor and sparse GEMM builders from
[CUTLASS example 83](https://github.com/NVIDIA/cutlass/tree/v3.9.2/examples/83_blackwell_sparse_gemm)
and [example 84](https://github.com/NVIDIA/cutlass/tree/v3.9.2/examples/84_blackwell_narrow_precision_sparse_gemm).
The GPU compresses A and generates its metadata for each product. The CPU
uses the original dense rows and checks all 32,768 outputs per case.
FP16 inputs produce FP32 outputs. NVFP4, MXFP8 × MXFP4 and MXFP8 × MXFP6
use varying block scales and produce BF16 outputs.

The same CUTLASS, FlashInfer and `tensorMap` binaries also run through
the [host adapter](../../../../cuda/README.md#validation).

For `cooperative` and `blackwell`, add the names to `checks` before
building the programs above. Keep `attention.cubin`, `attention.in`
and `attention.ref` beside the `blackwell` executable when packing.
The CUBIN executes one 128-thread CTA with 128 queries, 16 keys and
head width 16. It stages Q with `tcgen05.cp` and passes the probabilities
to the second MMA in TMEM. The model input is deterministic.

The optional library samples use cuFFT 11.3.3.83 and cuSPARSELt 0.7.1.
Add `fft` and `sparse` to `checks` when the corresponding SDKs are
installed. Set `CUFFT_INCLUDE`, `CUFFT_LIB_DIR`, `CUSPARSELT_INCLUDE`,
`CUSPARSELT_LIB_DIR` and `CUSPARSE_INCLUDE` for separate installations.
Use at least 4 GiB of guest RAM when combining large libraries. These
libraries run in the guest and are not linked into AEMU.

The `texture` check uses five CUDA grids and compares 6,292 values. The
runner also checks the two copy-engine submissions for a 37×27 FP32
array. The 148-byte rows cross 64-byte boundaries. The PCI tests check
packed and separate X/Y origin methods independently of the CUDA SDK.

For `tile`, the first load starts before the producer posts the expected
byte count. The multicast test gives each CTA a separate barrier. The
paired Gather4 test collects three nonconsecutive rows and one row
outside the map. It checks both copies and credits one barrier for both
CTAs. The interleaved tests use 16-byte and 32-byte channels and check
the raw FP16 IM2COL values and packed OOB FMA results. The W and W128
cases use `cuTensorMapEncodeIm2colWide` to check a strided width scan
across images, out-of-bounds fill and the order of halo pixels.
The runner requires a two-CTA launch and a GPU fault replay.

The build script requests only `sm_100a` machine code for `tile` and
`blackwell`. CUDA 13.5 also checks generic `compute_100` PTX when using
`-arch=sm_100a`. That target rejects paired Gather4 and Scatter4.

For `peer` the runner attaches two GB100 devices with 512 MiB and 1 GiB
of local memory. The test explicitly releases both contexts. It exercises
peer reads and writes on one PCI root. It does not require peer atomics.

The managed memory case in `vmGraph` directs half a warp to a resident
counter and half to a CPU-written managed page. It requires a fault and
replay in the GPU trace and exactly 16 increments of each counter.
The async transfer check copies a managed tile twice. Each lane first
copies all 16 bytes, then copies eight bytes and zeroes the remaining
eight. A second stream consumes each tile after a producer event. The
CPU checks every word, including the zero-filled suffix.
Two negative cases exercise read-only and unmapped addresses. The runner
requires a driver cancellation and Xid 31 at the offending address, then
checks that `vectorAdd` succeeds in a fresh process in the same guest.

```bash
for op in readonly unmap; do
    "$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" \
        "$work/advanced.cpio" "$work/results/vm-$op" vmGraph "$op"
done
```

The following test deliberately traps a kernel. It expects exactly one
failed grid and CUDA error 719. A new process in the same guest must then
complete the full `operations` workload. The failed context is discarded.

```bash
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/advanced.cpio" \
    "$work/results/trap" operations trap
```

### cuDNN inference

The tests use driver 580.196.11, CUDA 12.8.1 and cuDNN 9.8.0.87.
For separate installations, set `CUDNN_INCLUDE`, `CUDNN_LIB_DIR`,
`NVRTC_LIB_DIR`, `CUBLAS_INCLUDE` and `CUBLAS_LIB_DIR`. The packing script
includes the dynamically loaded cuDNN engines, CUDA 12.8 NVRTC, cuBLAS
and the driver's PTX compiler and NVVM libraries. Keep these tests in a
separate initrd from the other libraries. The cuDNN image alone exceeds
2 GiB. The convolution, fusion and ResNet checks use the [statistics build](#prepare-the-guest)
to verify the instructions that ran. Use `dnn=(convolution fusion)` for
the operator tests without downloading models.

```bash
dnn=(convolution fusion mnist resnet18 resnet50)
CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/cuda-samples" "$work/dnn" "${dnn[@]}"
bins=()
for app in "${dnn[@]}"; do
    bins+=("$work/dnn/bin/$app")
done
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/dnn.cpio" "${bins[@]}"
for app in "${dnn[@]}"; do
    GUEST_RAM=10G GB100_VRAM=2G TIMEOUT=600 "$here/run.sh" build-stat/aemu-system-x86_64 \
        "$work/kernel/vmlinux" "$work/dnn.cpio" "$work/results/$app" "$app" || exit 1
done
```

The FP16 NHWC operator test uses 32 input channels, 32 output channels
and a 16×16 image. It compares all 8,192 outputs with scalar calculations
and checks the trace for HMMA. The tested kernel issued 1,152 HMMA
instructions. Enabling tensor math alone does not guarantee that cuDNN
will choose a Tensor Core kernel.

#### Backend graph fusion

The [fusion test](fusion.cpp) builds a [cuDNN operation graph](https://docs.nvidia.com/deeplearning/cudnn/backend/v9.8.0/developer/graph-api.html)
with virtual FP32 intermediates. Only the FP16 input, weights, residual
and output have application-provided device addresses. A scalar reference
checks the final tensor. The runner requires exactly one grid using Tensor
Cores. The test queries heuristic A directly. With 580.196.11 and
cuDNN 9.8 it returned 13 candidates. The selected plan required zero
workspace and all 8,192 outputs matched. The other grid filled the
output with a sentinel before execution.

The earlier two-SM topology could report zero active clusters for a
2×2 cluster. This triggered a guest divide error during plan selection.
The eight-SM topology accommodates this cluster on one GPC.

#### MNIST-12

The [fixture builder](fetch-mnist.py) uses Python 3 and curl. It verifies
SHA-256 hashes and caches the [ONNX Model Zoo MNIST-12 archive](https://github.com/onnx/models/tree/c5cae0f1942c8d7727372c7b1f6b485aa39e4421/validated/vision/classification/mnist)
and MNIST test images and labels under `$work/dnn/obj/mnist`. It extracts
only the tensors used by this fixed network. No ONNX runtime is required.

The guest runs two stages of 5×5 convolution, bias, ReLU and max pooling,
followed by a 256×10 fully connected layer. Intermediate activations
stay on the GPU between layers. The CPU checks copies of the outputs at
each stage. The first input comes with ten reference logits in the model
archive. The next ten inputs are the first ten images of the MNIST test
split. The runner requires all ten labels to match and checks 227,150
values across eleven inputs, with an absolute tolerance of 0.0002. This
is a regression test for the execution path. It does not measure accuracy
over the full dataset.

#### ResNet-18 and ResNet-50

The [fixture builder](fetch-resnet.py) uses Python 3, NumPy, Pillow and curl.
It verifies the hashes of the Torchvision ImageNet V1 weights for
[ResNet-18](https://docs.pytorch.org/vision/stable/models/generated/torchvision.models.resnet18.html)
or [ResNet-50](https://docs.pytorch.org/vision/stable/models/generated/torchvision.models.resnet50.html)
and the [PyTorch Hub dog image](https://github.com/pytorch/hub/blob/c3beaae7d32fca2a23fec30aa7938ef5c9b6e5d5/images/dog.jpg)
before loading them. Keep each generated `.bin` beside its executable.
The weights, input and references live in the build tree.

The CPU computes cross-correlations from sliding windows, using FP32
products and rounding activations to FP16 between operators. The guest
uses cuDNN for convolution, batch normalization, ReLU, pooling and skip
connections. ResNet-50 uses 1×1, 3×3 and 1×1 bottlenecks with the stride
on the middle convolution. GPU outputs feed subsequent layers, including
the cuBLAS projection to 1,000 class logits.

Both tests require class 258 (Samoyed) and a trace containing HMMA,
TC_F16, TMA_LOAD and TMA_STORE. Each tensor must have relative L2 error
at most 0.01 and maximum absolute error at most 0.04 times its reference
peak. The convolution counts include the 1×1 shortcut projections.

| Model | Residual blocks | Convolutions | Tensor checks | Grids in the tested run | Largest relative L2 |
| --- | ---: | ---: | ---: | ---: | ---: |
| ResNet-18 | 8 | 20 | 51 | 88 | 0.000820352 |
| ResNet-50 | 16 | 53 | 125 | 227 | 0.00123788 |

A single image checks the execution path and gives no estimate of
ImageNet accuracy. The two models use the same [guest implementation](resnet.cpp).
The fusion test above exercises a separate plan.

### ViT-B/16 and TensorRT

Both tests use x86-64 Linux, driver 580.196.11 and CUDA 12.8.1. Use the
[statistics build](#prepare-the-guest) for the instruction checks. Pack each sample
separately to keep the initrd small. The commands use the same basic
sample paths as the cuDNN test.

```bash
run_inference() {
    local app=$1
    CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/cuda-samples" "$work/inference" "$app" &&
    "$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
        "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/$app.cpio" \
        "$work/inference/bin/$app" &&
    GUEST_RAM=9G GB100_VRAM=2G TIMEOUT=3600 "$here/run.sh" build-stat/aemu-system-x86_64 \
        "$work/kernel/vmlinux" "$work/$app.cpio" "$work/results/$app" "$app"
}
run_inference vit
```

[ViT-B/16](vit.cu) uses cuBLAS for projections and batched attention
products. CUDA kernels handle LayerNorm, softmax, GELU and residual
addition. The [fixture builder](fetch-vit.py) downloads the pinned
[Torchvision ImageNet V1 weights](https://docs.pytorch.org/vision/stable/models/generated/torchvision.models.vit_b_16.html).
It shares the image loader and Python dependencies with ResNet. The
guest reads references only to check the embedding, both residual
outputs of each of the 12 blocks and the 1,000 final logits. It uses
the same error limits as ResNet. The tested run issued 199 grids,
predicted class 258 and had a maximum relative L2 error of 0.000636.
The runner checks for HMMA, TC_F16, TMA_LOAD and TMA_STORE.

#### TensorRT engine tests

The [shared runner](tensorRTCheck.h) uses the TensorRT 10 C++ API.
The tested version was 10.16.1.11 for CUDA 12. Set `TENSORRT_LIB_DIR`
to a directory with `libnvinfer.so.10` and one matching SM100 builder
resource, such as `libnvinfer_builder_resource_sm100.so.10.16.1`.
The ONNX tests also require `NvOnnxParser.h` and `libnvonnxparser.so.10`.
Set `NVONNXPARSER_INCLUDE` and `NVONNXPARSER_LIB_DIR` if they are installed
separately. The emulator itself links none of these libraries.

```bash
export TENSORRT_INCLUDE="$work/tensorrt/include"
export TENSORRT_LIB_DIR="$work/tensorrt/lib"
run_inference tensorrt
run_inference trtConv
run_inference trtMnist
# The two exporters below also need Python onnx, NumPy and Pillow.
run_inference trtResNet18
run_inference trtVit
```

By default each invocation builds a network inside Linux with optimization level
zero and a 64 MiB workspace limit. It writes the plan to the guest
filesystem, frees the serialized buffer, opens the file again and
deserializes it with the runtime. Execution uses `enqueueV3`. Building a
large network in the interpreter can take tens of minutes.

| Sample | What the test checks |
| --- | --- |
| `tensorrt` | Two inputs to a static FP32 linear layer with ReLU, 1,024 output values in total. |
| `trtConv` | FP16 convolution with dynamic batch, height and width. One context visits minimum, maximum, optimum and minimum shapes and checks 4,456 outputs. |
| `trtMnist` | Parse the original MNIST-12 ONNX file. Compare the supplied ten logits and classify ten MNIST images. |
| `trtResNet18` | Export the pinned Torchvision classifier with folded inference batch normalization. Compare all 1,000 logits and require class 258. |
| `trtVit` | Export the 12-block ViT-B/16 with explicit precision changes. Compare all 1,000 logits and require class 258. |

The [ONNX exporter](export_vision.py) uses the same image and weights
as the standalone checks. The guest receives the NCHW image and the
final NumPy reference separately from the graph. Only the image is
bound to the TensorRT input. The two classifiers reuse the ResNet
error limits. The direct ViT test checks intermediate activations as
well. Plugins and other builder strategies need separate validation.

#### Quantized projections and attention

The [attention generator](quant-attention.py) uses NumPy, ONNX and
`ml_dtypes`. It emits opset 19 QuantizeLinear and DequantizeLinear
nodes on the activations and projection weights. Both graphs use 64
tokens and two heads of width 64. The reference rounds the inputs
to the selected format and computes attention independently. The
tests check all 8,192 output values against the same error limits as
the vision fixtures. They also require `TC_I8` or `TC_F8` in a
`STAT=1` trace.

[trtNvfp4](trtNvfp4.cpp) dynamically quantizes activations in groups of
16, with an FP8 scale for each group. The weights use packed E2M1
values. Every input block contains a known maximum, so its scale is
exactly representable. The runner requires `TC_F4` and checks all
8,192 half-precision products against the scalar result. These small
networks use deterministic inputs and do not measure model accuracy.

```bash
run_inference trtInt8
run_inference trtFp8
run_inference trtNvfp4
```

#### Reuse an engine across boots

Set `TRT_CACHE_DIR` to a **trusted local directory** and run the same
packed initrd twice. The guest needs virtio-9p. The first invocation
builds a plan on a private writable share. After a successful numerical
check, GPU trace checks and poweroff, the runner publishes a directory
containing `model.plan`, `metadata` and `SHA256SUMS`. Subsequent boots
verify both file hashes, mount the share read-only, check the TensorRT
runtime version and GPU identity, and deserialize the plan without a
builder or ONNX parser call. The inference checks run on every boot.

```bash
export TRT_CACHE_DIR="$work/engines"
run_inference trtFp8
GUEST_RAM=9G GB100_VRAM=2G TIMEOUT=600 "$here/run.sh" build-stat/aemu-system-x86_64 \
    "$work/kernel/vmlinux" "$work/trtFp8.cpio" "$work/results/trtFp8-reload" trtFp8
grep 'TRT loading saved engine' "$work/results/trtFp8-reload/serial.log"
```

The key covers the sample, the entire initrd and the GPU device arguments.
Repacking may change the key even when the model is unchanged. Keep the
original initrd to reuse its cache. A checksum detects accidental changes
but cannot authenticate a plan written by someone else. Use a new cache
directory to rebuild a rejected entry. The cache is optional and independent
of AEMU checkpoints.

## Qwen3, SmolVLM and quantized KV caches

Use the [statistics build](#prepare-the-guest) and a separate directory
for the [b6500 probe](inference.cpp).
This keeps the b5046 tensor replay tests below reproducible. The
new build adds the upstream `mtmd` image encoder and compiles the
same probe against both the CPU and CUDA backends. The CPU build also
provides the model converter and quantizer. The tested guest
used driver 620.70.10 and the [CUDA 13.5 setup](#cuda-135-applications).

```bash
export LLAMA_DIR="$work/llama-b6500"
export PATH="$cuda/bin:$PATH"
"$here/build-llama.sh" "$LLAMA_DIR" --inference
run_model() {
    local model=$1
    shift
    local tag="$model-${1:-default}"
    if [[ -n ${2:-} ]]; then tag+="-${2#--}"; fi
    if [[ ${3:-} == --request ]]; then tag+="-request-$4"; fi
    LLAMA_MODEL=$("$here/fetch-model.sh" "$LLAMA_DIR" "$model") || return
    export LLAMA_MODEL
    "$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
        "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$work/inference.cpio" \
        "$LLAMA_DIR/cuda/bin/inference" &&
    GUEST_RAM=6G GB100_VRAM=2G TIMEOUT=3600 "$here/run.sh" build-stat/aemu-system-x86_64 \
        "$work/kernel/vmlinux" "$work/inference.cpio" "$work/results/$tag" inference "$@"
}
run_model qwen3
run_model qwen3-q4-k-m q8
run_model qwen3-q6-k
run_model qwen3-q6-k q8
run_model smolvlm
run_model smollm2 q4
run_model smollm2 q8
```

The runner requires full layer offload, GPU submissions, finite logits
and agreement on each greedy token. The [Qwen3-0.6B Q8_0](https://huggingface.co/Qwen/Qwen3-0.6B-GGUF)
check generates three tokens from a short prompt. The
[SmolVLM-256M Q8_0](https://huggingface.co/ggml-org/SmolVLM-256M-Instruct-GGUF)
check packs a separate Q8_0 vision projector and the same dog image
used by ResNet. It requires the vision encoder to select CUDA too.
The tested image produced the continuation ` White dog.` on both backends.

The [additional Qwen3 weights](https://huggingface.co/bartowski/Qwen_Qwen3-0.6B-GGUF/tree/60b85c0e3d8fe0f6474f406922a26d12aca4550d)
use Q4_K_M or Q6_K. With Q8_0 keys and values, the 285-token prompt
spans three microbatches. Both models matched the CPU for six greedy
tokens across two turns.

**Known difference with Q4_0 KV.** The strict `run_model qwen3-q6-k q4`
check fails at the first token. The CPU selected 304 and CUDA selected
12095. All 6,997 GPU grids completed. The [prefill audit](#audit-qwen3-prefill)
checks the arithmetic behind each decision.

SmolLM2-135M uses Q4_0 weights in both runs. The argument selects Q4_0
or Q8_0 for both keys and values. A 293-token prompt spans three
microbatches. After three generated tokens, the probe appends a second
question without clearing the cache and generates three more tokens.
It checks the final cache position at every step. These are short
inference tests, with no measure of model quality or hardware throughput.

### Run four requests on one GPU

Use `run_model` above for the b6500 build. The [model script](fetch-model.sh)
verifies the Stories42M checkpoint and tokenizer before conversion.
For IQ4_XS, b6500 uses other formats for some matrices, including
IQ4_NL and Q5_1 for feed-forward projections. The MXFP4 case uses
`--pure MXFP4_MOE` to quantize all 58 matrices of this dense model.

```bash
run_model stories42m-iq4-nl q8
run_model stories42m-iq4-xs q8
run_model stories42m-mxfp4 q8
run_model stories42m-iq4-nl f16 --batch
run_model stories42m-mxfp4 f16 --batch
run_model qwen3-q6-k q8 --batch
```

The first three runs compare six greedy tokens across two turns.
`--batch` shares one prefix across three unequal prompts. The second
request stops after one step. A fourth request takes its slot while
the others continue decoding. The probe checks each KV position
and reruns the replacement request from scratch on both backends.
It also runs the other three requests separately on CPU. The strict
comparison requires the same ten tokens, including their request IDs.

The shared prefix has 580 tokens for Stories42M and 560 for Qwen3.
Stories42M declares a training context of 128 tokens. These longer
inputs exercise the execution path only. Use Qwen3 to stay within the
model's training context.

Full layer offload can still include CPU operations. In b6500, the
[CUDA attention selector](https://github.com/ggml-org/llama.cpp/blob/b6500/ggml/src/ggml-cuda/fattn.cu)
declines quantized values at a head width of 64. With Stories42M,
`f16` runs attention on the GPU. With `q8`, the guest CPU runs attention
and the GPU still runs the quantized matrix products. The prefill
audit reports the attention counts for each backend.

### Audit Qwen3 prefill

Use the Qwen3-0.6B Q6_K model and the b6500 builds above. Install NumPy
and the dependencies of the pinned `gguf-py` package in your Python
environment. Allow about 2 GiB per run for the two traces. The [callback](prefill.h)
records the prompt token IDs and saves tensor inputs and outputs before
ggml reuses their storage. The guest writes its trace through a writable VirtIO 9p
share under the results directory. Rebuild the CPU and CUDA probes together.
Regenerate older captures because trace version 3 records where each
attention operation runs.

```bash
run_model qwen3-q6-k q4 --prefill
run_model qwen3-q6-k q8 --prefill
```

This mode stops after the first decision. The [offline checker](prefill.py)
compares the 285 prompt token IDs and looks up their embeddings in the
GGUF. For each backend it recomputes 583 nonempty Q6_K products and 84
attention operations from the recorded inputs.

Between operators the checker reconstructs both residual additions, RMS
normalization, rotary position embeddings (RoPE) and the gated SiLU
activation. It checks the head ordering, packed KV bytes and causal
masks exactly, including cached rows from earlier microbatches.

| Check | Numerical criterion |
| --- | --- |
| Projection | Relative L2 error at most `1e-5` |
| Attention | Relative L2 error at most `0.002` |
| RMS normalization and SiLU | Relative L2 error at most `1e-6` |
| RoPE | Relative L2 error at most `2e-5` |
| All floating-point checks | Maximum absolute error at most the larger of `1e-5` and four times the relative limit times the reference peak |
| Output | Recomputed argmax must match the backend's printed token |

The first Q, K and V checks also hold the input fixed while changing
the activation quantizer. In the Q4_0 run the first Q projection differed
by about 0.798% in relative L2 between backends. Applying the CPU Q8_K
and CUDA Q8_1 quantizers to the same CPU input reproduced that difference.
Using Q8_1 for both inputs reduced the difference to about `5.2e-8`.
The CPU quantizer shares a scale across 256 activations and CUDA uses
groups of 32.

The audit reproduced each backend's first token for Q4_0 and Q8_0 KV.
It cannot establish agreement with a physical B200. Run without
`--prefill` to compare all six greedy tokens across both turns. That
check still requires identical tokens.

### Audit one request in isolation

Use `--prefill --request N` with request IDs 0 through 3. The probe
starts a fresh context with the same prefix and suffix token lists
as `--batch`. It records every generation step for that request. The
checker verifies that each new input token matches the preceding
decision on the same backend. It checks the rotary positions, existing
cache entries and appended rows again at each step. Allow about 4 GiB
for the two traces of Qwen3 request 3. The [CUDA vector kernel](https://github.com/ggml-org/llama.cpp/blob/b6500/ggml/src/ggml-cuda/fattn-vec-f32.cuh)
uses FP32 for single-token attention. With quantized keys, it scales
the query before packing groups of 32 values. The audit follows this
order and checks the Q4_0 offset against the unquantized query sum.

To exercise both paths on Qwen3, run the following two checks. Each
uses 570 prompt tokens and one incremental input. The checker validates
1,166 projections and 168 attention operations per backend.

```bash
run_model qwen3-q6-k q4 --prefill --request 3
run_model qwen3-q6-k q8 --prefill --request 3
```

The strict IQ4_XS batch comparison differs on request 3, which reuses
request 1's slot. With Q4_0 KV, request 0 also differs on its third
token. The CPU selects 2217 and the CUDA run selects 4802. Both
decisions repeat in isolation. Reproduce these cases using the [b6500 build](#qwen3-smolvlm-and-quantized-kv-caches).

```bash
run_model stories42m-iq4-xs q4 --prefill --request 0
run_model stories42m-iq4-xs q4 --prefill --request 3
run_model stories42m-iq4-xs q8 --prefill --request 3
run_model stories42m-iq4-xs f16 --prefill --request 3
```

Request 3 starts with 591 input tokens and generates two tokens.
The first decision checks 269 projections and 40 attention operations
per backend. The second adds 57 projections and eight attention
operations. The following results used b6500 and driver 620.70.10.

| KV format | CPU tokens | CUDA run tokens | Attention in the CUDA run |
| --- | --- | --- | --- |
| Q4_0 | 263, 2217 | 7254, 322 | Guest CPU |
| Q8_0 | 7254, 322 | 263, 2217 | Guest CPU |
| FP16 | 263, 2217 | 7254, 322 | GPU |

The first IQ4_XS query projection already differs before any attention
operation. Using Q8_K and Q8_1 activations on the same input reproduces
about 0.8% relative L2 difference. With Q8_1 on both inputs, the difference
falls below `1e-6`. The checker reports the first operation beyond the
cross-backend tolerance and the first greedy token difference separately.
It still checks each backend against its own reference. In the Q8_0
request 3 trace the largest error in that first projection was at token
index 37, output row 171. Use the [single-tile replay](../../../../cuda/README.md#replay-one-quantized-projection)
to compare its activation quantizer and matrix product without repeating
the full request.

## Stories260K inference

The [Stories260K checkpoint](https://huggingface.co/karpathy/tinyllamas/tree/0bd21da7698eaf29a0d7de3992de8a46ef624add/stories260K)
contains 260,032 learned FP32 parameters trained on TinyStories. The
[CUDA decoder](stories.cu) runs all five layers, including RMSNorm,
rotary position embeddings, grouped-query attention (eight query heads
and four key/value heads), SwiGLU and the final vocabulary projection.
Weights and per-layer key/value caches stay on the GPU. The decoder uses
the checkpoint's precomputed sine and cosine tables and shares matrix
products and warp reductions with the [block test](transformer.cu).

The [guest program](stories.c) uses the unmodified
[llama2.c source](https://github.com/karpathy/llama2.c/blob/350e04fe35433e6d2941dce5a1f53308f87058eb/run.c)
for tokenization, text decoding and an independent CPU forward pass.
Only the CUDA logits drive greedy generation. At every position, including
the prompt, the test checks all 512 logits for finite errors at most
`1e-4 + 1e-5 * abs(reference)` and requires identical argmax token IDs.
The runner also checks GPU submissions and completions.

Start with the guest and three basic samples built above. The
[download script](fetch-stories.sh) pins both upstream revisions and
verifies the [SHA-256 hashes](stories.sha256) of the checkpoint, tokenizer,
reference source and license. These inputs stay in the test workspace.
The local workload needs neither CUTLASS nor cuBLAS. Use `"$work/src"`
as the source directory argument when building only local programs.

```bash
export STORIES_DIR="$work/stories-inputs"
"$here/fetch-stories.sh" "$STORIES_DIR"
CUDA_HOME="$cuda" "$here/build-samples.sh" "$work/src" "$work/extra" stories
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" \
    "$work/stories.cpio" "$work/extra/bin/stories"
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/stories.cpio" \
    "$work/results/story" stories
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/stories.cpio" \
    "$work/results/cat" stories 64 Once there was a cat
```

With no arguments the program starts with the beginning-of-sequence
token and stops at the next sequence delimiter or after 512 steps.
The pinned model completes a story in 346 steps, checking 177,152 logits.
For a continuation, pass the maximum number of new tokens followed by
the prompt words. The prompt and generation share a 512-token context.
The second command uses six prompt tokens and generates 64 new tokens.
The runner passes words on the kernel command line. Whitespace is
normalized and `--then` is reserved for running another guest program.

To compare the complete default output with a separate CPU executable,
run the following on the host.

```bash
cc -O2 "$STORIES_DIR/run.c" -lm -o "$work/stories-cpu"
"$work/stories-cpu" "$STORIES_DIR/stories260K.bin" -z "$STORIES_DIR/tok512.bin" \
    -t 0 -n 512 >"$work/story.cpu"
tr -d '\r' <"$work/results/story/serial.log" | \
    sed -n '/^Stories260K prompt_tokens=/,/^Stories260K passed /{ /^Stories260K /!p; }' \
    >"$work/story.cuda"
cmp "$work/story.cpu" "$work/story.cuda"
```

## llama.cpp

This test runs upstream [`llama-simple` from b5046](https://github.com/ggml-org/llama.cpp/blob/b5046/examples/simple/simple.cpp)
in the guest. It loads ggml-org's [FP32 Stories260K GGUF](https://huggingface.co/ggml-org/models-moved/blob/499bc8821c6b12b4e53c5bffcb21ec206f212d81/tinyllamas/stories260K.gguf).
The program uses llama.cpp's tokenizer, graph scheduler, CUDA backend and
greedy sampler. Five repeating layers and the output layer are offloaded.
The CPU still handles host work such as tokenization and sampling.

Start with the guest and three basic samples above. Use CMake, a CUDA
12.8 toolkit with cuBLAS and cuBLASLt, and a supported host C++ compiler.
[build-llama.sh](build-llama.sh) downloads the pinned source archive and
model, verifies their [hashes](llama.sha256), and builds CPU-only and CUDA
executables from the same sources. Use `JOBS` to adjust build parallelism.
For a nonstandard toolkit see [upstream build options](https://github.com/ggml-org/llama.cpp/blob/b5046/docs/build.md#cuda).
Keep `LLAMA_DIR` set when packing the image and running tests.

```bash
export LLAMA_DIR="$work/llama"
JOBS=8 "$here/build-llama.sh" "$LLAMA_DIR"
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" \
    "$work/llama.cpio" "$LLAMA_DIR/cuda/bin/llama-simple"
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/llama.cpio" \
    "$work/results/llama" llama-simple
"$here/run.sh" build/aemu-system-x86_64 "$work/kernel/vmlinux" "$work/llama.cpio" \
    "$work/results/llama-cat" llama-simple 64 Once there was a cat
```

The default test generates 32 tokens after `Once upon a time`. Supply
the maximum token count and prompt words to change the request. For a
longer check use `llama-simple 341 Once upon a time` and increase `TIMEOUT`
if necessary. The runner passes `-ngl 99` in the guest and `-ngl 0` to the
host CPU build. It checks for the B200, all six layers on the GPU, the CUDA
model buffer, successful GPU submissions, program exit and poweroff. It
compares the complete text, including the prompt, in `cpu.txt` and
`cuda.txt` after normalizing serial line endings. See `cpu.log`, `serial.log`
and `gb100.log` for diagnostics.

The build targets SM100 with CUDA VMM, CUDA Graphs and Flash Attention
compiled in. The runner checks that the driver reports `VMM: yes`. The
pinned `llama-simple` invocation logs `flash_attn = 0`, so this run does
not test a fused Flash Attention kernel. OpenMP stays disabled and the
host CPU options keep the guest code free of AVX dependencies. The model
uses FP32 weights. cuBLAS can use TF32 and FP16 computations, so other
prompts may give different greedy choices. This test checks the final text.
For a per-step check of every logit use [the dedicated decoder](#stories260k-inference).

## Quantized inference

Start with the same R580 guest and `LLAMA_DIR` as above. The
[model helper](fetch-model.sh) pins source revisions and checks SHA-256
before using downloaded files. It converts the original Stories42M
checkpoint with the Stories15M vocabulary, then runs the b5046 quantizer.
The other inputs are published GGUF files. The model label names the
quantization preset. Individual tensors can use other types.

| Model argument | Upstream model | Executable | Prompt | Tokens | Guest RAM |
| --- | --- | --- | --- | ---: | ---: |
| `stories15m-q4` | [Stories15M Q4_0](https://huggingface.co/ggml-org/models-moved/tree/499bc8821c6b12b4e53c5bffcb21ec206f212d81/tinyllamas) | `llama-simple` | Once upon a time | 6 | 4G |
| `stories15m-q8` | Stories15M Q8_0 | `llama-simple` | Once upon a time | 6 | 4G |
| `stories42m` | [Stories42M](https://huggingface.co/karpathy/tinyllamas) | `llama-cli` | Once upon a time | 12 | 4G |
| `smollm2` | [SmolLM2-135M-Instruct Q4_0](https://huggingface.co/bartowski/SmolLM2-135M-Instruct-GGUF) | `llama-cli` | Once upon a time | 4 | 4G |
| `qwen2.5` | [Qwen2.5-0.5B-Instruct Q4_0](https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF) | `llama-cli` | The capital of France is | 4 | 8G |

For each run the harness requires all repeating layers and the output
layer on CUDA, completed grids, matching output bytes and clean shutdown.
The `llama-cli` cases pass `-fa` to both builds, select greedy sampling
and require the guest to report Flash Attention enabled. The commands
below exercise both the regular and vector Flash Attention kernels on
Stories42M. The table records the tested prompts. With Qwen and the
single-word prompt `Once`, the CPU and CUDA continuations differed.
Use the [statistics build](#prepare-the-guest) for these checks.

```bash
run_model() (
    name=$1 app=$2 ram=$3 tag=$1
    shift 3
    if [[ $app == llama-probe ]]; then tag=$name-probe; fi
    export LLAMA_MODEL
    LLAMA_MODEL=$("$here/fetch-model.sh" "$LLAMA_DIR" "$name")
    "$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
        "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" \
        "$work/$tag.cpio" "$LLAMA_DIR/cuda/bin/$app"
    GB100_VRAM=2G GUEST_RAM="$ram" TIMEOUT=900 DETERMINISTIC=1 \
        "$here/run.sh" build-stat/aemu-system-x86_64 "$work/kernel/vmlinux" \
        "$work/$tag.cpio" "$work/results/$tag" "$app" "$@"
)
run_model stories15m-q4 llama-simple 4G 6 Once upon a time
run_model stories15m-q8 llama-simple 4G 6 Once upon a time
run_model stories42m llama-cli 4G 12 Once upon a time
run_model smollm2 llama-cli 4G 4 Once upon a time
run_model qwen2.5 llama-cli 8G 4 The capital of France is
```

### Prefill, incremental decoding and KV replay

[llama-probe](llama-probe.c) records the CUDA computation in the guest.
The [build script](build-llama.sh) adds this target to both b5046 builds
through a [CMake include](llama-probe.cmake). The kernel needs VirtIO
9p and the 9p filesystem built in. The runner exports a fresh directory
under the result directory for the capture. Use the same model and
llama.cpp build for both passes.

Use the `run_model` function above. The prompt must fit in the 256-token
context including the optional incremental steps. For the pinned Qwen
model these commands check the switch from quantized matrix-vector
multiplication (MMVQ) at eight input tokens to matrix multiplication
(MMQ) at nine. Single-column projections such as the output layer can
still use MMVQ with a longer prompt.

```bash
run_model qwen2.5 llama-probe 8G --steps 2 Once upon upon upon upon upon upon upon
run_model qwen2.5 llama-probe 8G --steps 2 Once upon upon upon upon upon upon upon upon
```

The helper writes the latest logs to `$work/results/qwen2.5-probe`.
Each capture records input IDs, contiguous FP32 operator results and
selected quantized product inputs. `--steps N` appends N greedy tokens
chosen by CUDA. The CPU follows those same IDs even if it would choose
a different token. At each step the probe checks the KV position and
occupied cells. With at least one step it also removes the last token,
decodes it again and requires byte-identical logits on that backend.

* `serial.log` and `compare.log` show the eight highest CUDA and CPU
  logits. The CPU graph runs independently on the recorded token
  sequence. Differences include errors accumulated in earlier layers.
* `replay.log` compares each observed CPU result and substitutes the
  captured value before the next operation. The reader checks token
  IDs, node order, names, shapes, weight formats and stream length.
* Quantized products use a separate CPU calculation for each input
  column with the actual CUDA activation, CPU weights and double
  accumulation. The probe models the b5046 Q8_1 activation quantizer,
  the different MMVQ and MMQ reduction orders and the FP16 group
  coefficients used by the Q4_K and Q5_K MMQ kernels.

For a routed expert product, the probe records selected expert IDs
and verifies that replay selects the same IDs. It groups the token rows
by expert and reuses the regular quantized product check. A
[separate reference](llama-reference.h) models the FP16 accumulation
and TF32 operand rounding of the tested non-fused attention and routing
GEMMs. The independent CPU output and original element differences
remain in the logs.

The product check requires an absolute or relative error of `2e-5` per
output. Other observed operations use the same element check in replay.
For contexts longer than one token, RoPE and Flash Attention also report
element differences and use tensor-level limits when the element check
fails. The relative L2 limits are `2e-5` for RoPE and `0.01` for Flash
Attention. The maximum absolute difference must stay within four times
that limit times the largest reference magnitude, with a floor of `2e-5`.
These are regression thresholds for the tested model paths. The
`element_diffs` summary retains the element count outside the original
tolerance for non-product nodes. `mismatches` counts failures after
applying the operator-specific checks.

For Qwen2.5-0.5B-Instruct Q4_0 and `Once`, the first observed difference
was the first layer's query projection. The CPU Q4_0 dot product uses
Q8_0 activations. The CUDA MMVQ kernel uses Q8_1 and an FP16 sum of
the original activations for the zero-point correction. The ordinary
`llama-cli` check still requires byte-identical text. The probe runs a
separate instrumented graph, so use the original application for timing.

For additional weight formats the [model helper](fetch-model.sh) can
quantize the same Stories42M checkpoint with four b5046 presets. Some
layers use fallback formats because their dimensions do not admit
256-element blocks. Inspect the `format=` fields in the product log to
see which weights each run actually used.

```bash
for format in q4-k q5-k q6-k iq4-xs; do
    run_model "stories42m-$format" llama-probe 4G --steps 1 Once upon upon upon upon upon upon upon
done
```

### GPT-2 and Pythia

Use the same `run_model` function and the matching toolkit, driver and
sample executables. Build llama.cpp in a separate `LLAMA_DIR` with the
selected toolkit. The CUDA 13.5 check used b5046 with the same build flags
as the CUDA 12.8 check.

```bash
for model in gpt2-q3-k-s gpt2-q4-1 pythia-70m; do
    run_model "$model" llama-probe 6G --steps 3 The capital of France is
done
run_model gpt2-q3-k-s llama-cli 6G 4 The capital of France is
run_model pythia-70m llama-cli 6G 4 The capital of France is
```

The [GPT-2 weights](https://huggingface.co/RichardErkhov/openai-community_-_gpt2-gguf/tree/03c7acbc523a4b358c8aad715da707e12c47ad6b)
exercise Q3_K or Q4_1 projections and a Q6_K output matrix.
[Pythia-70M](https://huggingface.co/warriorknight3/pythia-70m-Q4_K_M-GGUF/tree/ba4a120b4593c70f38bb7a0b788d564266f9a4f1)
uses the GPT-NeoX architecture and Q4_K, Q5_K and Q6_K weights.
For GELU, b5046's CPU backend uses a half-precision table and its CUDA
backend evaluates a tanh approximation in FP32. Replay checks that
approximation against a scalar calculation from the captured input,
including when the CPU reused the input buffer for the output.

All three fixtures passed the three-step operator and KV replay checks
with CUDA 13.5. The CUDA 12.8 and 13.5 builds produced identical four-token
continuations for each fixture. The CPU also matched those continuations
for GPT-2 Q3_K_S and Pythia-70M.

For GPT-2 Q4_1 the first three tokens matched. At the fourth position the
CPU selected `the` and CUDA selected `France`. The ordinary `llama-cli`
test reports this difference as a failure. The first projection already
shows a numerical difference. For the Q4_1 offset correction, the
[CPU Q8_1 quantizer](https://github.com/ggml-org/llama.cpp/blob/b5046/ggml/src/ggml-quants.c)
scales the sum of the quantized integers. The
[CUDA quantizer](https://github.com/ggml-org/llama.cpp/blob/b5046/ggml/src/ggml-cuda/quantize.cu)
sums the input floats before conversion to FP16. The replay reference
checks the CUDA convention on the recorded inputs.

#### Isolate the Q8_1 sum in GPT-2 Q4_1

The Linux CPU-only target `llama-probe-sums` links the b5046 probe with
a wrapper around `quantize_row_q8_1`. It first calls the original CPU
function, then replaces only the stored block sum with the FP16-rounded
sum of the input floats in CUDA MMVQ order. Scales, quantized bytes and
the ordinary `llama-probe` executable are unchanged. Use the five-token
prompt above and a trace from one run.

```bash
cmake --build "$LLAMA_DIR/cpu" --target llama-probe-sums --parallel 4
out="$work/results/gpt2-q4-1-probe"
model=$("$here/fetch-model.sh" "$LLAMA_DIR" gpt2-q4-1)
"$LLAMA_DIR/cpu/bin/llama-probe-sums" compare "$out"/probe.*/trace "$model" \
    "The capital of France is" 3 >"$out/sums.log"
grep -m1 '^MUL_MAT wqkv-0 ' "$out/compare.log" "$out/sums.log"
```

In the CUDA 13.5 and 620.70.10 run, the first projection's relative L2
error fell from 0.00901648 to 0.000000123397. Both CPU runs still preferred
token 262 at the fourth position. CUDA preferred 4881 by about 0.199
logit units over 262. The sum change explains most of the first
projection difference.

For a single-column Q6_K output layer, the compare probe also runs
two projections on the same captured CUDA hidden vector. It uses
ggml's CPU dot product and the independent MMVQ reference. Neither
projection changes the continuation or writes into the model.

```bash
grep '^projection input=CUDA' "$out/compare.log" | tail -2
```

| Fourth position, same CUDA input | Token 262 | Token 4881 | Higher score |
| --- | ---: | ---: | --- |
| ggml CPU dot product | −72.10342 | −73.12469 | 262 |
| MMVQ reference | −72.17363 | −71.97501 | 4881 |
| Guest CUDA | −72.17363 | −71.97501 | 4881 |

For this input the output projection alone can reverse the ranking.
Earlier layers also differ between backends. The probe still checks
all 50,257 CUDA logits against the MMVQ reference.

### Mixtral

Both additional GGUF fixtures have attention head width 32. Use
`--no-fa` before the token count or `--steps` with b5046. The runner
selects ordinary attention for the CPU and GPU and still verifies full
layer offload. It checks the downloaded weights against pinned hashes.

```bash
run_model mixtral-4x248m llama-cli 8G --no-fa 4 Once upon a time
run_model mixtral-4x248m llama-probe 8G --no-fa --steps 1 Once upon a time
run_model tiny-mixtral llama-probe 8G --no-fa --steps 1 Once upon a time
```

The [12-layer GGUF](https://huggingface.co/RichardErkhov/Isotonic_-_TinyMixtral-4x248M-MoE-gguf)
selects two of four experts. The [two-layer GGUF](https://huggingface.co/RichardErkhov/TitanML_-_tiny-mixtral-gguf)
selects two of eight. Both passed numerical replay on the
recorded inputs. With 580.196.11 and 620.70.10, the 12-layer Q4_0
model offloaded all 13 layers including the output layer. Its four-token
continuation matched the CPU build on both drivers. The 620.70.10
run completed 2,568 GPU grids. This llama.cpp check uses the GGUF weights
independently of the synthetic FP8 grouped GEMM test.
The two-layer model's independent greedy CPU and GPU
continuations differed. A successful replay does not imply identical
text for every prompt.

For a mixed-size expert batch, run the following with the b5046 probe
and the tiny Mixtral model. The replay checks that the router's
probabilities sum to one and that each selected set contains the
highest-scoring experts. Ties are allowed. The observed 34-token
prefill and three decode steps, including the final KV replay, checked
43 router rows and 258 expert selections across the three projections.
The group sizes exercised both MMVQ and MMQ.

```bash
run_model tiny-mixtral llama-probe 6G --no-fa --steps 3 \
    The children boarded the train to Paris. They drew a map of Europe and \
    labelled the capitals of France, Italy, Spain, Germany, and Austria.
```

## Replay a guest grid

The [Stories42M host check](../../../../cuda/README.md#run-stories42m-with-native-mxfp4)
and [guest query check](mxfp4Query.cpp) use the same CUTLASS MXFP4
projection. The guest case extracts the first layer's query weights
and builds activations for the first 128 tokens of the b6500 journey
prompt. The [exporter](../../cuda/mxfp4_query.py) applies embedding
lookup, RMS normalization and MXFP4 quantization. It stores the two
packed operands and a CPU reference for all 65,536 outputs. Keep this
file and any captures private because they contain model data.

Use the kernel, modules and packaging environment from the
[functional checks](#functional-checks), the [statistics build](#prepare-the-guest)
and the b6500 model and Python environment from the host check. Set
`emu` and `kernel` to the matching system emulator and guest kernel image.
For [AArch64 driver checks](driver-checks.md), run
`make -C build-stat -j8 aemu-system-aarch64` and set
`emu=build-stat/aemu-system-aarch64`.

```bash
make -C build -j8 cuda
out="$work/query"
CUDA_HOME="$cuda" "$here/build-samples.sh" . "$out" mxfp4Query
python3 tests/functional/cuda/mxfp4_query.py \
    "$LLAMA_DIR/model/stories42m-mxfp4.gguf" "$out/bin/mxfp4Query.bin"
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$lib" \
    "$work/vectorAdd" "$work/deviceQueryDrv" "$work/deviceQuery" "$out/query.cpio" \
    "$out/bin/mxfp4Query"
AEMU_B200_CAPTURE="$out/query.grid" AEMU_B200_GRID=1 \
    "$here/run.sh" "$emu" "$kernel" "$out/query.cpio" "$out/results" mxfp4Query
build/aemu-cuda --replay "$out/query.grid" --repeat 3
```

On AArch64 Linux with 620.70.10 and CUDA 13.5.1, the query issued
32 `TC_MXF4` instructions. The guest checked every output. The standalone
runner then reproduced the grid without the guest driver. This guest
case covers one projection. The host check runs all eight layers.
For other programs select an independent launch by number. Review
[the recording limits](../../../../hw/accel/b200/README.md#single-grid-capture)
before interpreting a rejected capture.

## GPU profiles

A `STAT=1` build with `-d gb100` emits a profile for each completed or
failed grid. Run [profile.py](../profile.py) on the trace to group work by
entry PC and code fingerprint. An optional directory of CUBINs lets the
reader match CRC32 values over the first 256 bytes of each text section.
A shared prefix can be ambiguous. An unmatched entry can come from
another library or a relocated instruction. The `--require` check only
accepts an unambiguous match with executed instructions.

```bash
mkdir -p "$work/cli-cubins"
(cd "$work/cli-cubins" && "$cuda/bin/cuobjdump" -xelf all "$LLAMA_DIR/cuda/bin/llama-cli")
python3 "$here/../profile.py" "$work/results/stories42m/gb100.log" \
    --cubins "$work/cli-cubins" --require 'flash_attn_(vec_)?ext_'
```

Host time sums the execution slices for each grid. It excludes time spent
waiting for the guest and does not estimate hardware latency. A split
issue means ready lanes in a warp had different PCs. Predication alone
does not count. Global requests count mapped data spans, including
individual lanes, before coalescing. Atomics count once in each direction.
Fetches, constant banks and page-table reads are excluded. Tensor MACs
count scalar multiply-accumulates implied by the executed matrix shapes.

Compare two successful runs of the same guest binary with matching
host compiler settings. The comparison ignores relocated entry addresses
and requires matching code fingerprints, launch counts, opcode counts
and memory work. Timing is summed over GPU execution slices. Keep the
runner's output check enabled because equal work does not imply equal
results. The optional slowdown threshold is a percentage.

```sh
python3 "$here/../profile.py" "$work/results/current/gb100.log" \
    --baseline "$work/results/baseline/gb100.log" --max-slowdown 10
```

### Compact regression profiles

`profile.py --save FILE` writes a JSON snapshot with kernel fingerprints,
call and instruction counts, memory operations and aggregate engine time.
`--baseline` accepts either a trace or a saved snapshot. The runner also
accepts these options through environment variables. Save one baseline
per workload and build profile after validating the output.

```bash
GB100_SAVE_PROFILE="$work/attention.json" "$here/run.sh" build-stat/aemu-system-x86_64 \
    "$work/kernel/vmlinux" "$work/trtFp8.cpio" "$work/results/reference" trtFp8
GB100_BASELINE="$work/attention.json" GB100_MAX_SLOWDOWN=10 \
    "$here/run.sh" build-new/aemu-system-x86_64 "$work/kernel/vmlinux" \
    "$work/trtFp8.cpio" "$work/results/candidate" trtFp8
```

For TensorRT, warm the cache first or use two uncached runs. A build
and a reload can submit different GPU work. A changed workload stops
the comparison before any timing threshold is applied. Use repeated
runs on an otherwise idle host to investigate a slow result.

### Isolate failed instructions

On a failed compute launch, the runner invokes [scan.py](../scan.py).
For each distinct BAD_INSN word it writes 16 little-endian bytes and
records the kernel offset, warp and CTA in `failed-sass/cases.json`.
An address fault or a bad dependency does not produce an opcode case.
Use the same tool on older logs or diagnostics from the CUDA adapter.

```bash
python3 "$here/../scan.py" --log "$work/results/failed/gb100.log" \
    --extract "$work/failed-sass" --check
```

`--check` rejects any captured word the current decoder still cannot
identify. The reduced case tests decoding only. Add an execution
test for the operands and rerun the workload before claiming a fix.

## Differential testing

For a second reference, build [PantheonSim](https://github.com/pantheongpu/pantheonsim/tree/ef08aae3a697ecdb66a113d34f928af6bc39d900)
with CUDA 12.8 and provide the path to its `vgpu` command. Use the same
executables that were packed into the guest image. [compare.py](compare.py)
requires confirmation of SASS execution and rejects PTX fallback. Each
program runs its CPU checks and emits FP32 results in hexadecimal. The
script checks the result counts (384 each for `operations` and `precision`,
6,656 for `transformer`), rejects non-finite values
and compares each pair with absolute and relative tolerances of `2e-5`.
The `precision` workload chains four MMA instructions per output and
reports the errors of the GPU result and a sequential FP32 reference
against an FP64 sum. Its maximum difference between the two simulators
was 2.39e-7 rounded up. This check does not establish bit-exact agreement
with a physical GPU.

```bash
vgpu=/path/to/vgpu
for app in operations transformer precision; do
    python3 "$here/compare.py" build/aemu-system-x86_64 "$work/kernel/vmlinux" \
        "$work/advanced.cpio" "$work/results/compare-$app" "$vgpu" "$work/extra/bin/$app"
done
```
