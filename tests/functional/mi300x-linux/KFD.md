# MI300X through Linux amdgpu

These optional x86-64 tests boot Linux with its own amdgpu and KFD drivers.
The guest uses distribution libraries to enumerate the GPU or submit work.
The [unbound PCI test](README.md) exercises the device directly.
See the [hardware model](../../../hw/accel/mi300x/README.md) for coverage
of command streams and firmware services.

## End-to-end driver test

Use Linux 7.2.2, a native x86-64 glibc toolchain and the dependencies below.
The optional ROCr tests also need an AMDGPU-capable Clang and LLD, the
`rocminfo` executable, ROCr headers and `libhsa-runtime64.so`. The tested
Ubuntu packages were `rocminfo` 7.1.1, `libhsa-runtime64-1` and
`libhsa-runtime-dev` 7.1.0. Extract the three packages under one prefix
or point `ROCR_PREFIX` at the installed `usr` directory. AEMU has no
build-time or runtime dependency on these guest packages. Configure
AEMU once from the source root before building the system emulator.

```bash
./configure
make -C build -j8 aemu-system-x86_64
export HSAKMT_PREFIX=/path/to/hsakmt/usr DRM_PREFIX=/path/to/drm/usr
export ROCR_PREFIX=/path/to/rocr/usr AMDGPU_FIRMWARE_DIR=/lib/firmware/amdgpu
export GEMM_TEST=1 AMDGPU_CLANG=clang-21 AMDGPU_LLD=ld.lld-21
out=build/linux-kfd
KFD_TEST=1 tests/functional/linux-boot/build.sh x86_64 "$LINUX_SRC" "$out"
run=(tests/functional/linux-boot/run.sh x86_64 "$out" build/aemu-system-x86_64)
for test in kfd drm queue rocminfo rocr; do
    KFD_TEST=1 KFD_PROBE="$test" "${run[@]}"
done
```

The driver fixture enables the futex, event, timer and NUMA interfaces
needed by ROCr. Linux boots one CPU. Keep this kernel separate from
`MI300X_TEST=1`, which needs the PCI function unbound. Set `DETERMINISTIC=1`
to repeat the probes with instruction-based time. To repack just the
userspace after changing an optional component, run

```bash
KFD_TEST=1 tests/functional/linux-boot/initrd.sh x86_64 "$LINUX_SRC" "$out" "$out/kfd.cpio"
```

| Probe | Extra build settings | Check |
| --- | --- | --- |
| `kfd` | None | Open KFD and enumerate a GPU node via libhsakmt |
| `drm` | `DRM_PREFIX` | Map VRAM, submit SDMA and PM4 work via libdrm, verify fences and results |
| `queue` | `GEMM_TEST=1` | Allocate GPU-visible buffers and dispatch an ELF kernel on a libhsakmt AQL queue |
| `rocminfo` | `ROCR_PREFIX` | Run the original distribution executable and require a gfx942 agent |
| `rocr` | `ROCR_PREFIX` and `GEMM_TEST=1` | Load the AMDHSA executable and run GEMM through the HSA runtime API |
| [`hip`](HIP.md) | `HIP_PREFIX`, `ROCR_PREFIX` and `GEMM_TEST=1` | Use HIP to load the module, allocate and copy buffers, launch GEMM and verify the results |

[queue.c](queue.c) and [rocr.c](rocr.c) use the same [OpenCL source](gemm.cl)
and [matrix inputs and reference](gemm.h). Each checks all 512 FP32
outputs. The former resolves the kernel descriptor from the ELF file and
programs a user queue. The latter uses ROCr's ELF loader, `hsa_executable_freeze`,
shared memory allocation, a multi-producer queue and a completion signal.
Neither uses AEMU's diagnostic register interface. Runtime tests exercise
a single virtual compute complex. They make no claim about application
coverage, full MI300X topology, physical performance or firmware execution.

## Build the initramfs

Use an x86-64 Linux host with glibc, a C compiler, Bash, GNU coreutils,
ldd and a built Linux tree containing `usr/gen_init_cpio`. Build PCI,
serial console, initramfs, devtmpfs, procfs, sysfs, ACPI poweroff, firmware
loading, `CONFIG_DRM_AMDGPU=y` and `CONFIG_HSA_AMD=y` into the guest
kernel. The examples use the kernel build directory in `KBUILD`.

`PREFIX` must contain `include/hsakmt/hsakmt.h` and `libhsakmt.so` in
`lib/x86_64-linux-gnu`, `lib64` or `lib`. For example, extract matching
Ubuntu amd64 `libhsakmt1` and `libhsakmt-dev` packages into one directory
with `dpkg-deb -x` and use its `usr` subdirectory. Supply trusted packages.
The script uses ldd to include the loader and runtime libraries, including
libdrm, libdrm_amdgpu and libnuma. No host GPU or root privileges are
required.

From the repository root, build a KFD-only probe or set `DRM_PREFIX` to
include the DRM submission test in the same guest. The second example
uses `DRM` pointing at the `usr` directory from matching `libdrm-dev`,
`libdrm-amdgpu1`, `libdrm2` and `libdrm-common` packages.

```bash
probe=tests/functional/mi300x-linux/kfd.sh
firmware=/lib/firmware/amdgpu
"$probe" "$KBUILD" "$PREFIX" build/kfd.cpio "$firmware"
DRM_PREFIX="$DRM" "$probe" "$KBUILD" "$PREFIX" build/mi300x.cpio "$firmware"
```

The firmware directory supplies eight files, PSP 13.0.6 SOS and TA, SMU
13.0.6, GC 9.4.3 RLC, MEC and SJT MEC, SDMA 4.4.2 and VCN 4.0.3. The script
accepts plain `.bin` files, `.bin.zst` with zstd or `.bin.xz` with xz. Omit
the directory to test missing firmware. Libraries and firmware stay in
the local test archive.

## Run

```bash
run=(build/aemu-system-x86_64 -m 512M -kernel "$KBUILD/vmlinux"
     -initrd build/mi300x.cpio -device mi300x-pci -monitor none)
console='console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200'
timeout 600 "${run[@]}"
timeout 600 "${run[@]}" -append "$console -- drm"
```

The first command selects the default KFD probe. Linux passes the word
after `--` to the guest init process in the second command. Both commands
also support `-icount shift=3,sleep=off`.

* **KFD** prints the device numbers of the KFD and DRM nodes and the sysfs
  GPU count. It opens KFD, checks the driver ABI, queries each node through
  libhsakmt, releases the topology snapshot and closes KFD. Success requires
  a node with device ID `1002:74a1` and at least one compute SIMD.
* **DRM** opens the primary render node and checks the GPU ID and memory
  heaps. It writes a pattern into a 1 MiB buffer, unmaps it, maps it again
  and checks every word. The per-file VRAM residency in procfs must increase
  by at least 1 MiB. The test then maps the buffer into the GPU address
  space and calls `amdgpu_cs_submit` twice. SDMA writes 64 input values
  with `WRITE_LINEAR`. PM4 `DISPATCH_DIRECT` runs the same
  [gfx942 kernel](../mi300x/compute.h) as the freestanding test. The guest
  waits for both fences and checks the intermediate data and every output
  word against `3 * i + 7` before releasing the buffer and context.

Require the probe markers below, followed by `AEMU_INIT_OK`,
`reboot: Power down` and a zero emulator exit status. The guest also powers
off after `AEMU_MI_FAILED`. A zero exit status alone cannot establish success.

## Observed results

The unmodified ROCm 7.1 tools and libraries recognized `AMD Instinct MI300X`
with a `gfx942` agent. The libhsakmt queue and ROCr queue tests returned
a completion signal of zero and matching GEMM results. The test kernel
lacks XNACK mode queries, so ROCr reports that it assumes XNACK disabled.
AEMU implements the firmware-facing protocols in C. No vendor firmware
runs as host code.

Linux 7.2.2, Ubuntu `libhsakmt1` 7.1.0+dfsg-0ubuntu9, libdrm 2.4.131-1
and `linux-firmware-amd-graphics` 20260319.git217ca6e4-0ubuntu3 passed
both probes with the default and instruction-driven clocks. Neither run used an
amdgpu parameter override. Selected lines from the KFD run follow.

```text
/dev/kfd char 253:0
/dev/dri/renderD128 char 226:128
KFD sysfs nodes=2 gpu_nodes=1
hsaKmtOpenKFD rc=0
KFD ABI 1.23
node=0 cpus=1 simd=0 device=0000:0000 drm_minor=0
node=1 cpus=0 simd=160 device=1002:74a1 drm_minor=128
libhsakmt nodes=2 gpu_nodes=1 mi300x=1
AEMU_MI_KFD_GPU_OK
```

The DRM run reported the following heap sizes in bytes and residency in KiB.

```text
DRM 3.64 device=74a1 name=AMD Instinct MI300X VRAM=206143954944 visible=132325376
VRAM resident=12 KiB
VRAM resident=1036 KiB
ip=2 fence=1 signaled=1
AEMU_MI_DRM_SDMA_OK
ip=1 fence=1 signaled=1
AEMU_MI_DRM_COMPUTE_OK
amdgpu_bo_free rc=0
amdgpu_device_deinitialize rc=0
AEMU_MI_DRM_VRAM_OK
```

The driver logged unsupported PSP `LOAD_TA` and `UNLOAD_TA` requests
with status `0xFFFF000A`. The probes do not exercise trusted applications.

Without firmware the same kernel exposed `/dev/kfd`, one CPU node and no
GPU or DRM render nodes. `hsaKmtOpenKFD` returned 20
(`HSAKMT_STATUS_KERNEL_IO_CHANNEL_NOT_OPENED`) and the kernel reported
`no gpu node! Cannot create KFD process`. The guest printed
`AEMU_MI_FAILED probe=kfd` and powered off.
