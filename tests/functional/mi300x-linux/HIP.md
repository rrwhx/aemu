# HIP module execution on MI300X

The optional x86-64 [HIP guest](hip.c) uses the distribution's HIP 7
runtime, ROCr and Linux amdgpu/KFD. It loads the same `/gemm.hsaco` as
the [ROCr and AQL probes](KFD.md). The HIP executable is a C program
compiled against `hip/hip_runtime_api.h`. AEMU itself needs no HIP
installation or host GPU.

## Prepare the guest libraries

Start with the [KFD kernel, firmware and ROCr dependencies](KFD.md#end-to-end-driver-test).
The HIP prefix must contain the development header, `libamdhip64.so` and
the runtime's code object manager, `libamd_comgr.so.3`. The latter loads
LLVM. Its dependencies must also be resolvable by `ldd` on the build host.

The tests used Ubuntu 26.04 amd64 packages `libamdhip64-7` and
`libamdhip64-dev` 7.1.0, `libamd-comgr3` 7.1.1 and `libllvm21`.
Use `HIP_PREFIX=/usr` for an installed SDK. To extract a private prefix
on that distribution, run the following from the repository root.

```bash
export HIP_PREFIX="$PWD/build/hip/usr"
mkdir -p "$HIP_PREFIX"
(
    set -e
    cd "$HIP_PREFIX/.."
    apt-get download libamdhip64-7 libamdhip64-dev libamd-comgr3 libllvm21
    for package in *.deb; do dpkg-deb -x "$package" .; done
)
```

## Build and run

Keep the exported KFD variables and the built kernel directory `$out`
from the [driver test](KFD.md). Enable `GEMM_TEST=1` and set both
`ROCR_PREFIX` and `HIP_PREFIX` before packaging. The same `usr` directory
can supply several prefixes. With the kernel already built, run

```bash
export GEMM_TEST=1 KFD_TEST=1
tests/functional/linux-boot/initrd.sh x86_64 "$LINUX_SRC" "$out" "$out/kfd.cpio"
KFD_PROBE=hip tests/functional/linux-boot/run.sh x86_64 "$out" build/aemu-system-x86_64
```

The runner gives the guest 1536 MiB and appends
`console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200 -- hip`.
Set `DETERMINISTIC=1` for instruction-based time. The tested initramfs
was about 232 MiB. The first HIP copy can take over a minute while the
runtime builds its internal copy kernels. Increase `TIMEOUT` on slower
hosts. To keep the smaller ROCr-only archive, unset `HIP_PREFIX` before
repacking.

## Verification

The guest selects device zero and checks its gfx942 architecture. It
calls `hipModuleLoad` and `hipModuleGetFunction` for the linked
[`gemm` kernel](gemm.cl), allocates device memory with `hipMalloc` and
copies the inputs and a sentinel-filled output to the GPU. A single
`hipModuleLaunchKernel` launches eight blocks of 64 threads. After
`hipDeviceSynchronize` it copies the result back and checks all 512
FP32 values against the [shared integer reference](gemm.h).

The log in `$out/hip.log` must contain `HIP GEMM verified 512 outputs`,
`AEMU_MI_HIP_GEMM_OK`, `AEMU_INIT_OK` and `reboot: Power down`.
The runner also requires a zero emulator exit status. The tested HIP
runtime reported `70152801` and `gfx942:sramecc-:xnack-` with Linux 7.2.2
in both clock modes. The [driver probe's limitations](KFD.md) apply here.

HIP loads COMGR dynamically, so packaging just the direct dependencies of
`/hip` can produce `hipErrorNoDevice`. [kfd.sh](kfd.sh) includes COMGR
and its dependencies explicitly. It also provides a writable guest
`/tmp` for compilation. Without it, initializing the first stream can fail
and `hipMemcpy` can report an invalid argument.
