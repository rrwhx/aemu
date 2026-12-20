# Check GB100 memory, process isolation and notifications

Use these tests to run the NVIDIA Linux driver and CUDA programs in a guest with one `gb100-pci` device. They need no host GPU. You can reuse the same initrd for every check on a given architecture.

| Test | Evidence required by [the runner](run.sh) and [trace checks](check-device.py) |
| --- | --- |
| `nvidia-smi` | Match the UUID across `/proc`, `-L` and `-q`. Check driver version, PCI address, framebuffer and BAR1 sizes, outbound AtomicOps and the process table |
| [clients](clients.cu) | Keep two processes active, query both through NVML, switch CUDA contexts, trap in the child and reuse the parent's primary context |
| [hostAtomics](hostAtomics.cu) | Verify old and new values in mapped host RAM and trace all seven PCIe operation and width combinations |
| [managed counters](managed.cu) | Count remote accesses to a 4 MiB allocation, signal vector 65, drain C365 notifications and check the result without GPU faults |
| [managed pressure](managed.cu) | Exceed visible GPU memory, revisit old pages, pair faults with replays and verify every 4 KiB region on the CPU |
| [vmGraph](vmGraph.cu) | Check VA aliases, graph replay, managed memory and the asynchronous allocation pool |
| `vmGraph readonly`, `vmGraph unmap` | Verify the fault address, cancel the fault, then run `vectorAdd` in a fresh process in the same guest |

The process test runs the vendor's `nvidia-smi` and NVIDIA Management Library (NVML) inside Linux. It checks both PIDs and their GPU memory while the child is alive, then checks that only the parent remains. AEMU executes the channels on one host thread.

On R620.70.10, the trap and VA tests also check the operational event record, GSP `POST_EVENT` and the driver's `UPDATE_GET`. Xid 13 identifies the trap and Xid 31 the address fault. These checks cover device-scoped events with the GOE record format. The runner treats RM allocation failures and driver assertions as failures even when the program returns zero.

The detailed report has limits. Temperature and power readings can appear as `N/A`. The flat PCI bus has no upstream root port, so `Host Max` can show `Unknown Error`. The endpoint reports its own PCIe generation and width. The driver also logs unsupported CCU sample queries during initialization.

## Prepare an x86-64 image

Follow [Prepare the guest](README.md#prepare-the-guest) to set `work`, `here`, `modules` and `cuda`. Use a matching NVIDIA kernel module, firmware, compute package and CUDA Samples checkout. The tested pairs include R580.196.11 and R595.91.07 with CUDA 12.8.1, and R620.70.10 with CUDA 13.5.1.

For CUDA 12.8, set `samples` to the checkout from [Build the additional compute samples](README.md#build-the-additional-compute-samples). For CUDA 13.5, use [the v13.5 checkout](README.md#cuda-135-applications).

```bash
samples=$work/cuda-samples
# For CUDA 13.5 use samples=$work/samples13
export CUDA_HOME=$cuda
export CUDA_DRIVER_LIB_DIR=$work/packages/usr/lib/x86_64-linux-gnu
export CUDA_LIB_DIR=$cuda/lib64
test -d "$CUDA_LIB_DIR" || export CUDA_LIB_DIR=$cuda/lib
kernel=$work/kernel/vmlinux
emu=build/aemu-system-x86_64
```

Continue with [Build and run the checks](#build-and-run-the-checks).

## Prepare an AArch64 image with 64 KiB pages

On an x86-64 Linux host, install the AArch64 GNU C and C++ compilers with glibc and libstdc++ for the target. The tested build used GCC 15.2, Linux 7.0.7 sources and CUDA 13.5.1. Configure AEMU once from the source root and build both modes. [pack.sh](pack.sh) runs the AArch64 dynamic linker with `aemu-aarch64` to resolve the guest libraries.

The kernel build, packages and guest image go under `build/tests/gb100-arm64`.
Set `WORK_DIR` to change the parent directory.

```bash
here=tests/functional/b200/nvidia
work=$(realpath -m "${WORK_DIR:-build/tests}/gb100-arm64")
linux=$(realpath /path/to/linux-7.0.7)
export CUDA_HOME=/usr/local/cuda-13.5
mkdir -p "$work"/{tmp,packages,kernel}
export TMPDIR=$work/tmp
./configure
make -C build -j12 aemu-aarch64 aemu-system-aarch64
emu=build/aemu-system-aarch64
kernel=$work/kernel/arch/arm64/boot/Image
```

Use the [Ubuntu 24.04 SBSA packages](https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/sbsa/) and the [pinned SHA-256 hashes](packages-620.70.10-arm64.sha256). Extract the packages without installing them on the host.

```bash
repo=https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2404/sbsa
manifest=$(realpath "$here/packages-620.70.10-arm64.sha256")
(
    set -e
    cd "$work/packages"
    while read -r digest file; do
        curl -fLO "$repo/$file"
    done <"$manifest"
    sha256sum -c "$manifest"
    for file in ./*_arm64.deb; do dpkg-deb -x "$file" .; done
)
samples=$work/samples13
git clone --depth 1 --branch v13.5 \
    https://github.com/NVIDIA/cuda-samples.git "$samples"
```

Start with the [shared kernel config](guest_defconfig). Select the ARM page size, PCI host and serial port. Linux needs a clock source for the driver's PTIMER synchronization. On this board the [runner](run.sh) adds `virtio-rtc-pci` after the GPU, so Linux sets the wall clock before loading the NVIDIA module.

```bash
export CROSS_COMPILE=aarch64-linux-gnu-
K=$work/kernel
cp "$here/guest_defconfig" "$K/.config"
"$linux/scripts/config" --file "$K/.config" \
    -e ARM64_64K_PAGES -e ARM64_VA_BITS_48 -e ARM64_PA_BITS_48 \
    -e PCI_HOST_GENERIC -e ARM_AMBA -e SERIAL_AMBA_PL011 \
    -e SERIAL_AMBA_PL011_CONSOLE -d SERIAL_8250 -d RANDOMIZE_BASE \
    -d ARM64_VA_BITS_52 -d ARM64_PA_BITS_52 -d ARM64_4K_PAGES \
    -d KVM -d COMPAT -d WERROR -d EFI -d ACPI -e RUNTIME_TESTING_MENU
make -C "$linux" ARCH=arm64 O="$K" olddefconfig
make -C "$linux" ARCH=arm64 O="$K" -j12 Image modules
```

Build the vendor modules against this kernel. Use the host `nvcc` for SM100a code and the cross compiler for the CPU code.

```bash
modules=$work/packages/usr/src/nvidia-620.70.10
export CXX=${CROSS_COMPILE}g++ CC=${CROSS_COMPILE}gcc
make -C "$modules" -j12 ARCH=arm64 CC="$CC" LD="${CROSS_COMPILE}ld" \
    OBJCOPY="${CROSS_COMPILE}objcopy" NM="${CROSS_COMPILE}nm" \
    SYSSRC="$linux" SYSOUT="$K" \
    KERNEL_UNAME="$(cat "$K/include/config/kernel.release")" \
    NV_KERNEL_MODULES="nvidia nvidia-uvm" modules
export NVCC_PREPEND_FLAGS="-ccbin=$CXX"
export CUDA_INCLUDE=$CUDA_HOME/include
export CUDA_DRIVER_LIB_DIR=$work/packages/usr/lib/aarch64-linux-gnu
export CUDA_LIB_DIR=$work/packages/usr/local/cuda-13.5/targets/sbsa-linux/lib
```

## Build and run the checks

Run the following commands from the AEMU checkout in the same shell as the architecture setup. Use a separate output tree for each driver and toolkit. For a nondefault build directory, set `emu` to the system executable and `AEMU_USER` to the corresponding Linux user executable.

```bash
apps=(hostAtomics managed clients vmGraph)
bin=$work/checks/bin
"$here/build-samples.sh" "$samples" "$work/checks" \
    vectorAdd deviceQueryDrv deviceQuery "${apps[@]}"
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$CUDA_LIB_DIR" \
    "$bin/vectorAdd" "$bin/deviceQueryDrv" "$bin/deviceQuery" \
    "$work/checks.cpio" "$bin/"{hostAtomics,managed,clients,vmGraph}
```

Each command boots a new guest. `GB100_REBAR=1` asks PID 1 to select the largest supported BAR1 size through Linux sysfs, verify the assigned base and length, then load the driver.

```bash
run_check() {
    local name=$1
    shift
    GUEST_RAM=5G GB100_VRAM=${GB100_VRAM:-2G} TIMEOUT=600 \
        "$here/run.sh" "$emu" "$kernel" "$work/checks.cpio" \
        "$work/results/$name" "$@"
}
run_check smi nvidia-smi
run_check clients clients
run_check atomics hostAtomics
run_check counters managed counters
GB100_VRAM=512M run_check pressure managed pressure
GB100_REBAR=1 run_check rebar vectorAdd
GB100_REBAR=1 run_check rebar-smi nvidia-smi
run_check graph vmGraph
run_check readonly vmGraph readonly
run_check unmap vmGraph unmap
```

## Interpret managed memory results

The counter test sets the UVM module's migration option and a threshold of two. It maps CPU pages for remote GPU access and leaves the preferred location unset. The driver chooses whether to migrate the pages. The pressure test uses the module defaults.

CUDA 13.5 adds [location queries](https://docs.nvidia.com/cuda/cuda-runtime-api/group__CUDART__MEMORY.html). The test samples every Linux page for the counter workload and one location per MiB under pressure. Compare the `UVM residency` lines in `serial.log` with the corresponding events in `gb100.log`.

* On x86-64 with 4 KiB pages, the tested drivers drain the notifications and leave the remotely mapped allocation on the CPU. The [R620 UVM handler](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/620.70.10/kernel-open/nvidia-uvm/uvm_gpu_access_counters.c#L1731-L1753) skips migration for this page size.
* With R620.70.10 and 64 KiB AArch64 pages, the counter test checks that all 64 pages migrate to the GPU without a replayable fault. Intermediate residency counts can vary. A final CPU prefetch brings every page back.
* Under pressure, both architectures check the same 4 KiB access pattern. The test verifies the allocation exceeds visible GPU memory and each reported page fault has a matching replay.

## Run an inference check on AArch64

With the same cross environment, build [Stories260K](README.md#stories260k-inference) and compare all 512 logits with a guest CPU reference at every step.

```bash
export STORIES_DIR=$work/stories-inputs
"$here/fetch-stories.sh" "$STORIES_DIR"
"$here/build-samples.sh" "$samples" "$work/checks" stories
"$here/pack.sh" "$work/kernel" "$modules" "$work/packages" "$CUDA_LIB_DIR" \
    "$bin/vectorAdd" "$bin/deviceQueryDrv" "$bin/deviceQuery" \
    "$work/story.cpio" "$bin/stories"
GUEST_RAM=5G GB100_VRAM=2G TIMEOUT=600 \
    "$here/run.sh" "$emu" "$kernel" "$work/story.cpio" \
    "$work/results/story" stories
```

The default AArch64 run with R620.70.10 and CUDA 13.5.1 took 346 decoding steps. It checked 177,152 logits and matched the text from the separate `llama2.c` CPU executable. The [CPU comparison commands](README.md#stories260k-inference) use the same results directory.
