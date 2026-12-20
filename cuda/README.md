# CUDA execution on a Linux host

Use this path to run a native SM100 kernel on the host CPU. It shares
the [SM100a interpreter](../hw/accel/b200/README.md) with the system
emulators. It needs no guest kernel, GPU, NVIDIA driver or CUDA SDK.
Use [gb100-pci](../tests/functional/b200/nvidia/README.md) when the
NVIDIA software stack itself is under test.

## Quick start

From the source root, [configure AEMU](../README.md#build) once and
build the host tool and libraries. The test fixture builds a small ELF
from checked-in SM100 instructions.

```sh
./configure
make -C build -j8 check-cuda
python3 tests/functional/cuda/fixture.py --output build/direct.cubin
build/aemu-cuda build/direct.cubin --list
build/aemu-cuda build/direct.cubin --coverage
build/aemu-cuda build/direct.cubin --run dimensions \
    --grid 3,4,5 --block 8,2,1 --arg out=24:build/dims.bin
od -An -tu4 build/dims.bin
```

The six unsigned values are `8 2 1 3 4 5`. The kernel reads both
`blockDim` and `gridDim`. Use `make -C build cuda` to build without running tests.

`--list` prints the ELF text section index, full entry name, parameter
size in bytes and static shared memory footprint including the 1 KiB
SM100 system reservation. `--coverage` counts 16-byte
instruction words matched by the generated decoder, including padding
and branches that a particular execution might skip. A match does not
establish that every operand form executes or gives the correct result.

To check a collection, pass files or directories to the coverage script.
It walks directories for `*.cubin`, lists entries with gaps and reports
module load errors separately. It exits unsuccessfully on a load error,
an unmatched word or an empty collection.

```sh
python3 tests/functional/cuda/coverage.py --build-dir build "$CUBIN_DIR"
```

For a library check, extract the SM100 and SM100a records with the
toolkit's `cuobjdump`. Start with an empty directory per toolkit.
Set `WORK_DIR` to override the default parent directory `build/tests`.
Use the major version of the installed cuBLAS libraries for `major`.

```bash
major=13
dir="${WORK_DIR:-build/tests}/blas-$major"
mkdir -p "$dir"
(
    cd "$dir"
    for lib in libcublas libcublasLt; do
        cuobjdump -xelf .sm_100 "$CUBLAS_LIB_DIR/$lib.so.$major"
    done
)
python3 tests/functional/cuda/coverage.py --build-dir build "$dir"
```

In the tested collections, every instruction word matched a decoder
pattern. The table counts kernel entries across the extracted modules.
The [guest application tests](../tests/functional/b200/nvidia/README.md#cuda-135-applications)
provide separate execution and numerical checks.

| Source | Modules | Kernel entries |
| --- | ---: | ---: |
| cuBLAS and cuBLASLt 12.8.4.1 | 1,557 | 9,666 |
| cuBLAS and cuBLASLt 13.11.0.59 | 1,239 | 10,496 |
| cuDNN 9.8.0.87 | 1,058 | 16,614 |
| cuSPARSELt 0.7.1 | 596 | 36 |
| llama-cli b5046, CUDA 12.8.1 | 83 | 2,124 |
| llama-cli b5046, CUDA 13.5.1 | 83 | 2,124 |
| llama.cpp b6500 inference, CUDA 13.5.1 | 115 | 3,517 |

The cuDNN collection covers the embedded SM100 images in the adv, cnn,
engines_precompiled, engines_runtime_compiled and ops libraries. For
cuSPARSELt the input is `libcusparseLt.so.0`. Module counts include images
without a kernel entry. The scan excludes code generated at runtime.
The [guest tests](../tests/functional/b200/nvidia/README.md#functional-checks)
exercise selected kernels through the NVIDIA driver.

For `--run NAME`, pass one `--arg` per parameter in declaration order.
Use `u32=N`, `u64=N`, `f32=F`, `in=FILE` or `out=BYTES:FILE`.
Each buffer argument supplies a 64-bit device pointer. The CLI reads
input files, zeroes output allocations, runs one grid and writes the
output files after success. Use `--shared BYTES` for dynamic shared memory.
The kernel sees the exact dynamic request. The scheduler rounds the
combined footprint to 128 bytes. Each SM has 228 KiB, leaving at most
227 KiB per block for user-defined static and dynamic storage together.

For example, the following launch passes a 32-bit integer followed by an
aligned 64-bit pointer. It returns a 64-bit counter of 49 and a 32-bit
value of 7.

```sh
build/aemu-cuda build/direct.cubin --run globals --arg u32=7 --arg out=12:build/values.bin
od -An -tu4 build/values.bin
```

## Capture and replay one grid

Capture one independent kernel dispatch from the host adapter or
[a Linux guest](../tests/functional/b200/nvidia/README.md#replay-a-guest-grid).
The replay tool needs only the capture file and the AEMU build. Using
the fixture from the [quick start](#quick-start), run

```sh
build/aemu-cuda build/direct.cubin --run globals --arg u32=7 \
    --arg out=12:build/values.bin --capture build/globals.grid
build/aemu-cuda --replay build/globals.grid --repeat 3
```

For an application, set `AEMU_B200_CAPTURE` to a new file and
`AEMU_B200_GRID` to the one-based launch number. The default is 1.
Numbering follows nonempty dispatches across channels in the emulator
process. Recording starts at execution, so capturing a CUDA graph does
not consume numbers. An application keeps running if recording fails.
Check the `aemu-b200: captured` message. An explicit `--capture` request
also returns nonzero if the file could not be created.

Each repetition restores the recorded inputs at their GPU virtual
addresses and runs the shared SM100 interpreter. It compares the final
status, instruction, PC, warp, step count and all bytes in writable
regions. A mismatch reports the outcome or the first differing address.
An exact reproduction of a recorded instruction fault succeeds and
prints the error and instruction. `checked_bytes` counts entire writable
regions, including bytes left unchanged. `host_ns` sums execution time
across repetitions, excluding file I/O, input reset and comparison.
With `STAT=1`, the opcode counts describe the last repetition.

Replay is strict about scheduling. An interpreter change that skips a
wait for a predicated-off instruction can change the step count while
preserving every output byte. Keep the recording build available for
comparison and capture a new baseline after validating the results.

Use trusted captures. The file can contain executable code, arguments,
model weights, prompts and neighboring bytes from accessed pages. AEMU
creates it with owner-only permissions and refuses to overwrite it.
Keep it private. See the [capture boundaries](../hw/accel/b200/README.md#single-grid-capture).

## Module formats

- The [ELF reader](../hw/accel/b200/cubin.c) accepts linked little-endian
  SM100 CUBIN images. The loader binds initialized and zero-filled globals,
  module constants and `R_CUDA_64` data relocations in `.nv.constant3`,
  `.nv.constant4` and `.nv.global.init`. REL entries use the addend from
  the original section. RELA entries supply an explicit signed addend.
  The resolved address must stay within the referenced section or point
  one byte past its end. Host loading also resolves SM100 low/high
  immediates, function pointers and absolute calls used by linked CUDA
  device-runtime stubs. Unsupported relocation forms fail the load.
- The loader recognizes two device imports. `__assertfail` terminates
  the kernel with a fault. The host launcher implements a bounded
  `vprintf` for the nvcc local argument buffer. It writes to stdout and
  accepts `%%`, `%c`, `%s`, `%p`, `%f` and integer formats `d i u x X` with
  optional `l` or `ll`. Width and precision fields are unsupported.
  It accepts up to 32 arguments and returns the argument count, −1 for
  a null format or −2 on error. The AEMU test devices have no host print
  callback. The native NVIDIA driver path uses the guest software stack.
- The [host image reader](image.c) prefers native SM100 ELF records
  in CUDA 12.8 and 13.5 fatbins. It reads uncompressed records and raw
  LZ4 blocks. Zstandard requires `libzstd`, detected at build time.
  The file and module storage limits are 64 MiB each.
- For standalone PTX or a fatbin without usable native code, set
  `AEMU_CUDA_PTXAS` to an absolute executable path. The loader selects
  the highest PTX target up to compute 100, invokes the assembler for
  `sm_100a` with anonymous files and loads the resulting CUBIN.
  This optional path requires `/proc/self/fd` and an assembler that
  understands the PTX version and target. There is no built-in PTX compiler.

```sh
AEMU_CUDA_PTXAS="$(command -v ptxas)" build/aemu-cuda tests/functional/cuda/direct.ptx --list
```

## Applications

`build/libaemu-cuda.so` implements the [Driver API subset](../include/aemu/cuda.h).
See the [C test](../tests/functional/cuda/api.c) for the full lifecycle.
Use `-Iinclude -Lbuild -laemu-cuda` with the AEMU header, or compile an
existing application against its CUDA 12.8 or 13.5 `cuda.h` and link with
`-Lbuild/cuda -lcuda`. Make `build` available to the dynamic loader when
linking directly. The driver accepts `kernelParams` or a packed `extra`
buffer using the [CUDA launch conventions](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-driver-api/group__CUDA__EXEC.html).
`cuModuleLoadData` requires a complete, trusted image in memory. Use
`aemu_cuda_load` when the byte count is available.

The [runtime adapter](runtime.c) supports a subset of Linux x86-64
`libcudart.so.12` and `libcudart.so.13`, tested with nvcc 12.8 and 13.5.
The adapters use separate symbol versions and `cudaDeviceProp` layouts.
They resolve kernel registrations through the same driver. Its
[entry table](entry.c) selects the supported calling convention by
requested CUDA version. The advertised driver API level is 13.5.
Applications using the NVIDIA runtime itself may require additional
driver APIs. Use the guest path to exercise that stack. For a CUDA C++ program with supported
runtime calls, build a dynamically linked executable with native SM100
code, then select the AEMU libraries for that process only.

```sh
nvcc -arch=sm_100a --cudart=shared -O3 -o build/vectorAdd vectorAdd.cu
LD_LIBRARY_PATH="$PWD/build/cuda" AEMU_CUDA_TRACE=1 build/vectorAdd
```

The private library directory also provides `libcuda.so.1`. Keep it out
of the system library search path. Statically linked cudart programs
cannot select the runtime adapter through `LD_LIBRARY_PATH`. The program's
CPU code executes directly on the host. Use trusted applications and
inputs. `AEMU_CUDA_TRACE=1` prints the number of launches and reports
failed launches. The [driver diagnostic](module.c) includes the kernel,
relative PC, warp, instruction and fault address.
With a `STAT=1` build, set `AEMU_CUDA_PROFILE=1` to log the kernel name,
steps, memory traffic, Tensor Core work and opcode counts per launch.

The [tensor map encoder](tensor-map.c) implements
[`cuTensorMapEncodeTiled`, `cuTensorMapEncodeIm2col` and `cuTensorMapReplaceAddress`](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-driver-api/group__CUDA__TENSOR__MEMORY.html).
The runtime resolves these three functions through `cudaGetDriverEntryPoint`
and `cudaGetDriverEntryPointByVersion`. Tiled maps accept ranks 1 through 5.
IM2COL accepts ranks 3 through 5 with ordinary element types. The engine
supports interleaved channels and floating-point out-of-bounds NaN fill.
Wide IM2COL descriptors require the NVIDIA driver in a guest. The host
adapter does not export `cuTensorMapEncodeIm2colWide`.
The guest tests cover a 16-byte interleaved FP16 image tile and its
subsequent packed FMA. The
[transfer engine](../hw/accel/b200/README.md) documents the supported
packed layouts. A successful encoding alone does not establish that
every instruction using the map can execute.

The functional model has one device, one active context, a single host
thread and 512 MiB of device allocations. Streams execute eagerly in
submission order, including operations requested as asynchronous.
The SM100 cooperative launch entry points accept grids that fit the
functional resident set. The occupancy API uses the same thread and
shared-memory limits as the scheduler. It reports up to two resident
blocks per modeled SM across eight SMs. The device attributes for block
and thread limits use the same [topology](../hw/accel/b200/caps.h). These limits describe functional
residency. Oversized cooperative grids return
`CUDA_ERROR_COOPERATIVE_LAUNCH_TOO_LARGE`. The [cooperative test](../tests/functional/b200/nvidia/cooperative.cu)
exchanges data across four blocks with two grid synchronizations.
Events measure host elapsed time. The default pool can reuse backing
memory after a free. Host allocations use ordinary process memory.
`cudaMallocManaged` and `cuMemAllocManaged` support global attachment.
Each managed allocation has one CPU-accessible mapping charged to the
device budget. The same allocation checks apply to GPU memory accesses.
Prefetch to the host or device zero checks the range and stream. Both
locations already see the same storage. Host-only attachment and
per-stream reassignment are unsupported.
There is no overlap model, managed migration, mapped host registration,
peer transfer, cuBLAS replacement or profiling backend. The capability
and clock values describe the emulator.

### Device address space

The host adapter keeps live allocations in device address order. A binary
search finds the candidate buffer, then the adapter validates the entire
requested span and its permissions. Pool reuse assigns a new address.
An allocation handle used for explicit mappings grants no access on its own.

The [VMM adapter](vmm.c) implements the single-device subset of
`cuMemAddressReserve`, `cuMemCreate`, mapping, access control and release.
Reserve large sparse ranges without allocating the corresponding host
memory. Pinned device allocations use a 64 KiB granularity. Map from
offset zero and unmap a complete mapping. New mappings start inaccessible.
`cuMemSetAccess` changes permissions in granules after validating the
entire range. Multiple addresses can refer to the same storage with
different permissions. Releasing the allocation handle leaves active
mappings valid until the last unmap. External handles and sharing
between devices are unsupported.

Grid execution errors reach the submitting API and the first subsequent
successful synchronization check. This lets callers of generated launch
stubs detect an illegal address or a step timeout even when the stub
discards the immediate return code. The context retains the first such
error until synchronization. The runtime's last-error slot is separate.

### Dependent launches and graph replay

`cuLaunchKernelEx` and `cudaLaunchKernelExC` accept cooperative launches,
explicit cluster dimensions and the programmatic stream serialization
attribute. Each grid dimension must be divisible by its cluster dimension.
A cluster can contain up to eight blocks. The loader honors
`.reqnctapercluster`, `.explicitcluster` and `.maxclusterrank`. A requested
shape must agree with any fixed shape in the CUBIN. An explicit 1×1×1
cluster sets `%is_explicit_cluster`. Captured kernels retain the cluster
shape and grid dimensions. Each execution, including a graph replay,
assigns a fresh `%gridid`. AEMU takes the serial
schedule allowed by [Programmatic Dependent Launch](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-c-programming-guide/index.html#programmatic-dependent-launch-and-synchronization).
A dependent grid sees all writes of its predecessor.

The [host graph implementation](graph.c) records kernel launches, async
HtoD, DtoH and DtoD copies, and D8/D32 fills. An event recorded on a
capturing stream can fork work onto another explicit stream. Join all
branches back to the origin with events before ending capture. The
[operations sample](../tests/functional/b200/nvidia/operations.cu) exercises
this fork and join pattern. An unjoined branch returns
`CUDA_ERROR_STREAM_CAPTURE_UNJOINED`. A synchronization or stream-ordered
allocation during capture invalidates the graph.

A captured kernel copies its packed arguments. A copy node retains
addresses, so changing a host input before replay changes the transfer.
Device mappings are checked again at replay. Keep modules and referenced
buffers alive through the final launch. The executable can outlive the
original graph, streams and events. Captured events encode dependencies
and do not provide timing samples. The host executes a legal serial order
without overlapping operations.

[Device dispatch](dispatch.c) handles child kernels and uploaded device
graphs. Instantiate device graphs with `cudaGraphInstantiateFlagDeviceLaunch`
and upload the child executable on the host before launching it from a
kernel. Direct launch of an executable from the host also uploads it.
The model serializes fire-and-forget children after the issuing grid.
Tail launches follow the other children, and graph tails wait for the
parent graph's nodes. Parameter buffers use device allocations and the
launch takes a copy of the packed arguments. Children pass through the
same launch validation, scheduler and fault handling as host work.

This subset targets the SM100 CDP2 and device graph calls emitted by
nvcc 12.8 and 13.5 (`cuda_device_runtime_api.h`). Nested launch depth is
bounded at 24 and the pending launch limit is 2,048. Device graphs
exclude CPU copies, re-entry into a running graph and sibling launches.
Single-grid recording stops at a device-runtime call. Use the
[guest driver path](../tests/functional/b200/nvidia/README.md#functional-checks)
for native queues, page-fault replay or driver integration.

The [dependent launch sample](../tests/functional/b200/nvidia/dependent.cu)
runs unchanged on both paths. The host run checks a producer and consumer
followed by three replays of a two-kernel graph and a six-block grid
that checks ranks within two-block clusters.

```sh
nvcc -arch=sm_100a --cudart=shared -O2 tests/functional/b200/nvidia/dependent.cu -o build/dependent
LD_LIBRARY_PATH="$PWD/build/cuda" AEMU_CUDA_TRACE=1 build/dependent
```

## Validation

`make -C build check-cuda` tests both Runtime ABIs without an SDK.
To compile [one sample](../tests/functional/cuda/compat.cu) with installed
toolkits, pass their roots as a space-separated list. Use a host compiler
and C library headers supported by both toolkits. CUDA 12.8 rejects GCC 15,
and newer glibc math declarations can conflict with that SDK even after
selecting an older compiler. The release checks used G++ 13 and glibc 2.39
headers to compile the samples. This optional test checks device properties,
context creation, managed memory and 32 output values from a shared-runtime executable,
a native fatbin and a PTX-only fatbin. Use a zstd-enabled build for
CUDA 13.5's default compressed PTX. The same command builds
[vmGraph](../tests/functional/b200/nvidia/vmGraph.cu),
[dynamic](../tests/functional/b200/nvidia/dynamic.cu) and
[deviceGraph](../tests/functional/b200/nvidia/deviceGraph.cu) with each SDK.
It checks both read-only and unmapped access faults. The host test
checks data visibility for managed allocations. The guest test also
checks fault replay in the driver trace.

```sh
make -C build check-cuda-sdk CUDA_SDKS="/opt/cuda-12.8 /opt/cuda-13.5"
```

The ABI references are each toolkit's `cuda.h`, `cudaTypedefs.h`,
`driver_types.h` and `crt/device_functions.h`. The optional test
also exercises the generated registration and launch stubs. The LZ4
decoder consumes the [block format](https://github.com/lz4/lz4/blob/dev/doc/lz4_Block_format.md)
within a bounded fatbin record.

The default tests cover the driver, runtime registration, malformed
images, module isolation, relocations, device printing, launch bounds, transfers, events,
stream-ordered allocation, graph lifetime and replay, packed FP16 and BF16 arithmetic, DP4A, signed
INT8 IMMA and selected global atomics. [The same fixture](../tests/functional/cuda/fixture.py)
also exercises module state in freestanding guests on both B200 transports.
To regenerate the instruction fixture, use CUDA 12.8.1 `ptxas` 12.8.93.

```sh
ptxas -arch=sm_100a tests/functional/cuda/direct.ptx -o build/probe.cubin
python3 tests/functional/cuda/check.py --cubin build/probe.cubin
python3 tests/functional/cuda/fixture.py --extract build/probe.cubin
```

To exercise SM100 kernels on the host, build the desired programs with the
[guest sample build script](../tests/functional/b200/nvidia/README.md#functional-checks).
The same dynamically linked executables run through the host adapter.
They check packed tensor maps, dense and sparse GEMM, a top-2 mixture
of experts, attention and paged decoding against CPU results. No Python
inference framework is required.

```sh
for app in cutlassPrimitives tensorMap cutlassGemm cutlassFp4 cutlassGrouped cutlassSparse \
           cutlassFmha cutlassGen cutlassMla flashinferDecode; do
    LD_LIBRARY_PATH="$PWD/build/cuda" AEMU_CUDA_TRACE=1 "$work/extra/bin/$app" || exit 1
done
```

The optional [instruction probes](../tests/functional/cuda/isa.py) assemble
one module, run individual kernels and compare the output bytes against
host calculations. They check FP4, FP6, FP8 and UE8M0 conversion, saturation,
directed rounding, signed and unsigned integer conversion, FP64 arithmetic,
packed half comparisons, mixed FP16/BF16 and FP32 arithmetic, NaN
propagation, ReLU and out-of-bounds FMA, signed and unsigned absolute
differences, bit fields, DP4A and atomic operations. A warp-level `cp.async`
test checks partial copies, zero fill, ignored sources and L2 hints
against a byte-for-byte reference. Expansion tests cover
both signs of every finite FP4, FP6 and FP8 code in the tested formats.
The atomic checks compare returned values and memory after each update.
They include FP32 vector additions and packed FP16/BF16 additions,
minima and maxima at block, device and system scope. The sparse matrix
checks cover every metadata lane selector for FP16, BF16 and TF32.
The script requires `ptxas` and runs without a physical GPU.

The shuffle probes vary the lane selector and segment control independently
between registers and immediates. They check both the selected value and
the validity predicate. Vote probes compare unanimity, ANY, ALL and the
ballot for three input masks. The MATCH probe compares keys that share
the same low word but differ in the high word, then repeats the test
with identical 64-bit keys. Conversion probes check all four rounding
directions on a warp of boundary values, including ties, infinities and
NaNs. These probes report the first differing lane and operand combination
or rounding direction. Other cases exercise saturating integer packs
at 2, 4, 8 and 16 bits, FP16 saturation and subnormal flushing, and
FP16 and BF16 minimum, maximum and comparison results.

```sh
python3 tests/functional/cuda/isa.py --build-dir build --ptxas "$(command -v ptxas)"
```

With CUDA 13, add `--ptx9` to exercise 256-bit global loads and stores
with independent register groups. With CUDA 13.5, `--ptx94` also tests
four-element add, subtract, multiply and fused multiply-add across the
[PTX 9.4 input types](https://docs.nvidia.com/cuda/parallel-thread-execution/index.html#alternate-floating-point-instructions-add).
The common probes include signed and unsigned byte packing, FP32 warp
reductions, half conversions, transposed byte matrices, packed FP4/FP6
loads and barrier phases after a participant drops out. PTX 9.4 also
checks scalar and vector FP32 atomic addition with `.noftz`. Regenerate
saved outputs when changing probe definitions.

### Compare the same CUBIN on two machines

`isa.py` can save the assembled SM100a image and ordered result bytes.
The default runner uses `aemu-cuda`. `--driver` selects a CUDA Driver API
library and requires no Python CUDA package. A record includes a SHA-256
over the CUBIN, generated PTX and ordered inputs. Replay checks this
digest before execution and needs no assembler. Use only trusted records.

```bash
# Record on a compatible GPU with the NVIDIA driver and CUDA 13.5.
python3 tests/functional/cuda/isa.py --ptx94 --driver libcuda.so.1 --record sm100-results
# Transfer the complete directory to the emulator host.
python3 tests/functional/cuda/isa.py --build-dir build --replay sm100-results
```

For a local check, pass the absolute path to `build/libaemu-cuda.so`
as the recording driver. This checks the adapter against the CLI. It
does not establish agreement with hardware. The recording step writes
the record even if a value differs from the scalar oracle, then exits
with a failure status. A mismatch names the operation and case. The
comparison is bitwise, including NaN payloads and signed zeros.
The probes exercise special-function instructions at exact points,
MMA fragments, scoped memory operations, conversions and atomics.

The [CUDA 13.5 application checks](../tests/functional/b200/nvidia/README.md#cuda-135-applications)
use NVIDIA's runtime in a guest. The host ABI check above uses
AEMU's runtime adapters.

For optional application tests, collect the Linux x86-64 binaries from
the [basic](../tests/functional/b200/nvidia/README.md#build-the-three-basic-samples),
[compute](../tests/functional/b200/nvidia/README.md#build-the-additional-compute-samples)
and [Transformer](../tests/functional/b200/nvidia/README.md#functional-checks)
builds in one directory. Keep the reduced sample sizes and CPU checks
from the build script. To include [Stories260K](../tests/functional/b200/nvidia/README.md#stories260k-inference),
add the `stories` executable and pass the directory containing
`stories260K.bin` and `tok512.bin`.

```sh
python3 tests/functional/cuda/samples.py "$BIN" --model "$MODEL" --tokens 341
```

The test checks deviceQuery, deviceQueryDrv, vectorAdd, matrixMul, two
reduction variants, simpleAtomicIntrinsics, simpleStreams, transpose,
scan, cudaTensorCoreGemm and the Transformer block. It runs the additional
SM100 tests above when their executables are present. To include
[blackwell](../tests/functional/b200/nvidia/blackwell.cu), keep its
`attention.cubin`, `attention.in` and `attention.ref` files in the
same directory as the executable. The Stories260K
program checks every FP32 logit and greedy token against llama2.c.
One 341-token continuation of `Once upon a time` matched the saved
reference text. The run checked 176,640 logits over 345 steps.

### Selected llama.cpp kernels

Use the CUDA object files from the [llama.cpp b5046 build](../tests/functional/b200/nvidia/README.md#llamacpp)
and the Stories260K CUDA object. `GGML_OBJ` names the build's
`ggml/src/ggml-cuda/CMakeFiles/ggml-cuda.dir` directory.
Extract the modules offline with [cuobjdump](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-binary-utilities/index.html).
The tests use actual kernel entry points from those objects.

```bash
mkdir -p build/ggml
(
    cd build/ggml
    for name in norm softmax rope mmv unary cpy quantize mmvq; do
        cuobjdump -xelf all "$GGML_OBJ/$name.cu.o"
    done
)
python3 tests/functional/cuda/llama.py build/ggml
for bits in 4 8; do
    python3 tests/functional/cuda/quantized.py "$MODEL" "$STORIES_CUBIN" build/ggml --bits "$bits"
done
```

`STORIES_CUBIN` is the linked SM100 image from `stories.cu`. The mixed
precision test quantizes Q, K, V, gate, up and classifier weights on the
host. The llama.cpp Q8_1 activation quantizer and Q4_0 or Q8_0 matrix-vector
kernels run in the interpreter. Residual projections and the remaining
decoder operations use the FP32 Stories kernels. The CPU recomputes every
quantized dot product from the stored weights and device-produced Q8_1
blocks. Each 32-token run checked 103,392 such outputs. This test drives
individual kernels. The complete `llama-simple` application is covered by
the separate NVIDIA guest driver test.

### Check llama.cpp b6500 kernels

Build the [b6500 CPU and CUDA probes](../tests/functional/b200/nvidia/README.md#qwen3-smolvlm-and-quantized-kv-caches).
Use NumPy and the dependencies of that checkout's `gguf-py` package.
Extract the SM100 images into an empty directory. The first command
after extraction checks decoding. The second executes 95 kernels.

```bash
kernels="$LLAMA_DIR/inference-cubins"
mkdir -p "$kernels"
(cd "$kernels" && cuobjdump -xelf all "$LLAMA_DIR/cuda/bin/inference")
export PYTHONPATH="$LLAMA_DIR/src/gguf-py${PYTHONPATH:+:$PYTHONPATH}"
python3 tests/functional/cuda/coverage.py --build-dir build "$kernels"
python3 tests/functional/cuda/llama_kernels.py --build-dir build "$kernels"
```

The [numerical checks](../tests/functional/cuda/llama_kernels.py) use
nonuniform packed IQ4_NL, IQ4_XS and MXFP4 weights. For each format they
exercise eight matrix-vector kernels (MMVQ) and 22 tiled matrix kernels
(MMQ). The MMQ inputs cover complete tiles and a partial final tile.
NumPy computes each reference product from the unpacked weights and
the same Q8_1 activations. A separate Q8_1 test checks every FP32 scale
and signed level against a CPU calculation for zero blocks and positive
and negative rounding boundaries. The other four kernels cover FP16 and FP32
convolution weights, bilinear upscaling and three-tap state space
convolution. These checks use the pinned kernel ABI. They need no GGUF
model or guest.

### Run Stories42M with native MXFP4

The [model check](../tests/functional/cuda/mxfp4.py) uses the same
Stories42M GGUF as the [b6500 tests](../tests/functional/b200/nvidia/README.md#run-four-requests-on-one-gpu).
Here the activation blocks and the weights are both MXFP4. The
[CUTLASS kernel](../tests/functional/b200/nvidia/mxfp4.cu) rearranges
the two nibbles per byte and the UE8M0 scales to match the SM100 layout.
It preserves the stored weights. `--check-profile` requires a `TC_MXF4`
instruction in every projection and checks the expected projection count.

Use CUDA 12.8.1, CUTLASS 3.9.2, NumPy and b6500's `gguf-py` on a Linux
x86-64 host. Set `CUDA_HOME`, `CUTLASS_ROOT` and `LLAMA_DIR` to those
toolkit, source and b6500 build directories. Only the optional sample
requires nvcc and CUTLASS. The first check needs no model file.

```bash
here=tests/functional/b200/nvidia
build="$PWD/build-mxfp4"
./configure --build-dir="$build" --enable-stat
make -C "$build" -j8 cuda
"$here/build-samples.sh" . "$build" mxfp4
export PYTHONPATH="$LLAMA_DIR/src/gguf-py${PYTHONPATH:+:$PYTHONPATH}"
check=(python3 tests/functional/cuda/mxfp4.py "$build/bin/libmxfp4.so" --check-profile)
LD_LIBRARY_PATH="$build/cuda" "${check[@]}"
model="$LLAMA_DIR/model/stories42m-mxfp4.gguf"
LD_LIBRARY_PATH="$build/cuda" "${check[@]}" --model "$model" --tokens 3
```

The three-step run starts from BOS and `Once`. It generated `upon a time`
with 171 MXFP4 projections across eight layers and the vocabulary head.
The [auxiliary CUDA kernels](../tests/functional/b200/nvidia/mxfp4_ops.cu)
handle embedding expansion, normalization, quantization, RoPE, causal
attention, KV updates, SwiGLU and residuals. Python schedules the kernels,
retains the KV arrays between calls and picks the next token. Each call
transfers its inputs and outputs. These timings include validation work.

The CPU checker compares packed activations byte for byte and computes
the dot products from the same quantized values. It also recomputes each
full prefix without the CUDA cache and checks all 32,000 logits and the
greedy decision. This is a focused Stories42M inference test. The
llama.cpp MMQ workload uses Q8_1 activation blocks and can make different
decisions. The [guest projection](../tests/functional/b200/nvidia/README.md#replay-a-guest-grid)
tests the same MXFP4 GEMM under the NVIDIA driver.

### Replay one quantized projection

To isolate a difference in the first query projection, reuse a
[b6500 prefill trace](../tests/functional/b200/nvidia/README.md#audit-one-request-in-isolation)
and the matching GGUF. The example uses Stories42M IQ4_XS, request 3
with Q8_0 KV storage. Set `trace` to the `probe.*/gpu.dat` file in that
run's results directory. Keep `kernels` and `PYTHONPATH` from the previous
section. The selected tile contains 128 tokens and rows 128 through 255.

```bash
python3 tests/functional/cuda/llama_kernels.py "$kernels" --build-dir build \
    --model "$LLAMA_DIR/model/stories42m-iq4-xs.gguf" --trace "$trace" \
    --row 171 --record query.npz
python3 tests/functional/cuda/llama_kernels.py "$kernels" --build-dir build --replay query.npz
```

To compare with a compatible SM100 GPU, use `--driver libcuda.so.1` in
place of `--build-dir build` on that machine. Replay needs the same CUBINs
and the record. It checks the SHA-256 digest of the kernel images and
inputs, then compares Q8_1 scales, signed levels and MMQ outputs bit for
bit. Both recording and replay also check the quantizer against the CPU
calculation. The record includes model weights and prompt-derived activations.
Keep it local unless you have permission to share them.

### Measuring quantized matrix-vector and softmax kernels

Use [mmvq.py](../tests/functional/cuda/mmvq.py) with the extracted
`mmvq` and `quantize` modules above. Each shape uses deterministic
inputs. The script checks every dot product against a scalar evaluation
of the matrix weights and the actual Q8_1 activations before timing.
It alternates the build order and compares output bytes after every run.
Only the synchronous kernel launch is timed. Use separate build directories
with the same host compiler, flags and `STAT` setting. With `--softmax`,
also extract `softmax.cu.1.sm_100.cubin`. The runner tests 32, 128, 512
and 1,024 columns against a double-precision reference. The optional
slowdown threshold compares each median to the first build.

```sh
taskset -c 3 python3 tests/functional/cuda/mmvq.py build/ggml build-before build-after \
    --softmax --rounds 15 --max-slowdown 10
```

To measure Q6_K, use the [b6500 inference build and Qwen3 model](../tests/functional/b200/nvidia/README.md#qwen3-smolvlm-and-quantized-kv-caches).
Reuse `kernels` and `PYTHONPATH` from the
[b6500 kernel check](#check-llamacpp-b6500-kernels). The script selects kernels
by symbol, uses a 1,024 by 1,024 slice of the first query matrix and checks
each result with dequantized weights before timing. One and six columns
exercise MMVQ. The 32-column and 128-column cases exercise MMQ.

```bash
taskset -c 3 python3 tests/functional/cuda/mmvq.py "$kernels" \
    build-before build-after --rounds 15 \
    --q6-model "$LLAMA_DIR/model/qwen3-q6-k.gguf"
```

Use a CPU available on your host. To include the guest driver and graph
scheduler, compare [GB100 execution profiles](../tests/functional/b200/nvidia/README.md#gpu-profiles)
with the same guest image, prompt and token count.
