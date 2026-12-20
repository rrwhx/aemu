# Linux boot and CoreMark tests

Run these commands from the repository root after [building AEMU](../../../README.md#build).

| Workflow | Kernel and userspace | Coverage |
| --- | --- | --- |
| [AEMU CI](../../../.github/workflows/ci.yml), push and pull request | Five targets with both [cross-gcc releases](https://github.com/rrwhx/cross-gcc/releases) | BusyBox shell, Monitor, MMIO, PCI, clock modes, checkpoint restore and CoreMark |
| [Linux from source](../../../.github/workflows/linux-source.yml), manual | Small kernels, upstream defconfigs and independent initrds | Driver-specific configurations, serial tests, writable root disks and command-line checks |

## Test the published kernels

The [download helper](fetch-cross-gcc.sh) maps AEMU's `i386` to the `i686`
packages. For each profile it checks the selected archive against the release's
`SHA256SUMS.txt` before extracting the kernel, configuration, initrd and build
manifest. It leaves the supplied `boot.sh` and host tools in the archive.
The release tags move as new kernels are built. Keep `image.txt` and the
selected checksum with results. Use a fresh image directory for a new run
to avoid mixing releases.

| Profile | Release | Devices | x86 boot path in CI |
| --- | --- | --- | --- |
| `min` | [latest-mini-kernels](https://github.com/rrwhx/cross-gcc/releases/tag/latest-mini-kernels) | VirtIO MMIO, then a separate serial guest for checkpointing | ELF `vmlinux` |
| `regular` | [latest-images](https://github.com/rrwhx/cross-gcc/releases/tag/latest-images) | VirtIO PCI | Compressed `bzImage` |

To reproduce one architecture with Ubuntu's `curl`, `tar` and `sha256sum`,
start with a configured build. RISC-V also needs OpenSBI.

```bash
arch=x86_64
make -C build -j8 "aemu-system-$arch"
testdir=tests/functional/linux-boot
images=build/kernels
for profile in min regular; do
    "$testdir/fetch-cross-gcc.sh" "$arch" "$profile" "$images"
done
run=(python3 "$testdir/boot-matrix.py" --arch "$arch" --cpu default
     --images "$images" --output build/boot-logs)
"${run[@]}" --profile min --checkpoint
"${run[@]}" --profile regular --transport pci --x86-bzimage
```

Both profiles use the default CPU and run with the host clock and
`-icount shift=3,sleep=off`. The [external image tests](#external-linux-boot-matrix)
check device discovery and guest results. The standard LoongArch boot also
checks that the i8042 probe reports the absent controller.

The checkpoint case boots the same minimal image again with 256 MiB of RAM
and no optional devices. It stops a BusyBox shell at a serial read, saves
the guest and restores it in a fresh emulator. A successful run returns the
saved shell variable and all 192 input bytes, wakes after a sleep and powers
off with status zero. The separate [smoke initrd](init.c) below uses
`AEMU_INIT_OK` as its PID 1 marker.

## Build a kernel and smoke initrd

Keep the kernel configuration and the userspace test independent. The
[build script](build.sh) creates a small kernel
and [initrd.sh](initrd.sh) builds a separate PID 1.
The [runner](run.sh) can boot that initrd on
a [distribution kernel](../distro/README.md#extract-a-kernel-and-initrd).

```sh
# Use a clean Linux source tree (tested with 7.0.7) and EEMBC CoreMark.
export LINUX_SRC=/path/to/linux
COREMARK_SRC=/path/to/coremark
arch=x86_64

make -C build -j8 "aemu-$arch" "aemu-system-$arch"
tests/functional/linux-boot/build.sh "$arch" "$LINUX_SRC" "build/linux-smoke/$arch"
tests/functional/linux-boot/run.sh "$arch" "build/linux-smoke/$arch" "build/aemu-system-$arch"
tests/bench/coremark.sh "$arch" "$COREMARK_SRC" "build/aemu-$arch"
```

The boot and benchmark commands run independently. The boot test uses the board's default command line. Set
`BOOT_APPEND` to replace it or `BOOT_APPEND_EXTRA` to extend it.
`BOOT_LOG` selects a log path and `INITRD_FILE` attaches a separate initrd.
On x86, set `X86_KERNEL` to a `bzImage` path to exercise decompression.
You can use `initrd.sh` with any
compatible nolibc source tree and its build directory containing
`usr/gen_init_cpio` and exported Linux headers. Those inputs can come from a
different kernel release than the one under test.

## Diagnose a slow or failed boot

Keep the kernel version, boot image type, exact command line and clock options
with the serial log. AEMU's [board defaults](../../../include/hw/core/machine-boot.h)
skip three initialization routines. Use an explicit `-append` with the board
console to measure a kernel without this blacklist. Record any additional
probe or self-test bypass separately.

- The test initrd deliberately faults a child when checking page permissions.
  Check the PID 1 marker, guest shutdown and emulator status. The serial
  stream can contain binary data and timestamped kernel banners. Use
  `grep -a` when reviewing it.
- Allow at least 240 seconds for a stock i386 kernel. Debian's
  `crypto_algapi_init` has taken about 90 seconds in a guest. Compare the
  PC and retired instruction count in the [Monitor](../../../README.md#interactive-monitor)
  before diagnosing a stall. Add `initcall_debug` with `BOOT_APPEND_EXTRA`
  to locate a slow initializer. Guest timestamps depend on the selected clock.
- On x86, a raw `0xff` before the first ttyS0 message can come from the
  legacy IRQ probe. Check the COM1 ACPI resources and the Linux PnP driver.
  On LoongArch, keep the i8042 probe enabled when checking stock kernels.

Use [boot.py](../../bench/boot.py) to time a complete AEMU command on the
host. It reports kernel, init, systemd and serial getty milestones when
the guest prints them. A timeout reports the last observed milestone
without printing a serial transcript. The [distribution guide](../distro/README.md#measure-a-serial-login-and-poweroff)
shows how to stop at a login prompt or measure authentication and shutdown.
For a trusted BusyBox test initramfs that prints `Welcome to BusyBox initramfs`
and starts a root shell, use `--until shell`. The runner times the prompt,
then checks a marker, guest poweroff and exit status.

```sh
python3 tests/bench/boot.py --runs 3 --until shell build/aemu-system-x86_64 \
    -kernel "$KERNEL" -initrd "$BUSYBOX_INITRD"
```

## Serial, checkpoint and storage tests

`SERIAL_TEST=1` sends input through a PTY, checks timer wakeup, and verifies
that the host terminal settings are restored. Add `DETERMINISTIC=1` to test
the same path with the instruction-driven clock. `CHECKPOINT_TEST=1` saves
the guest at its serial prompt and runs the same checks after restoring it
in a new emulator process.

Set `DISK_TEST=1` for both scripts to exercise the VirtIO disk. The runner
uses `cpio` and `mke2fs` to create a temporary ext2 image, boots Linux with
that image as its root, and verifies the data written on the first boot
is still present on the second.

```sh
DISK_TEST=1 tests/functional/linux-boot/build.sh "$arch" "$LINUX_SRC" "build/linux-disk/$arch"
DISK_TEST=1 tests/functional/linux-boot/run.sh "$arch" "build/linux-disk/$arch" "build/aemu-system-$arch"
```

The runner keeps snapshot, write, read and read-only logs under
`disk/<device>/<format>/<clock>/` inside the kernel output directory.

Set `VIRTIO_TEST=1` for both scripts to exercise the disk, entropy, network
and 9p devices together. The runner uses a temporary export and a local
packet socket, and tests guest receive wakeup without external network
access. Set `VIRTIO_9P_RW=1` on the runner to check that guest writes persist,
or `VIRTIO_NET_TEST=user` to exercise UDP, TCP and HTTP through libslirp using
temporary listeners on the host.
Set `VIRTIO_MULTI=1` on the runner to exercise two disks and two independently
tagged 9p shares, including read-only and writable backends.

## Driver fixtures

The smoke kernel starts from Linux `tinyconfig`. The shared configuration
enables procfs, sysfs, tmpfs with POSIX ACLs, devtmpfs and Unix98 PTYs. It also
provides high-resolution timers, idle tick suppression, kernel symbols and
timestamped kernel logs. It supports static ELF programs, shebang scripts and
gzip-compressed initramfs archives. Each board adds its serial and poweroff
support. Use `DISK_TEST=1` for VirtIO block and ext2, `RTC_TEST=1` for a
required VirtIO RTC boot, or `VIRTIO_TEST=1` for
the full VirtIO test fixture, including a read-only RTC check on kernels with the VirtIO RTC driver.
Use `ETHOSU_TEST=1` on AArch64 for the [NPU driver test](../../../hw/accel/README.md#validation).

The build produces the kernel and a basic external `initrd.cpio`. Select
multiple driver fixtures at build time and one per run. The additional
archives include `virtio.cpio`, `nvme.cpio`, `ethosu.cpio`, `mi300x.cpio`, `b200.cpio`
and `wormhole.cpio`. The [AMD driver tests](../mi300x-linux/KFD.md)
use a dedicated `KFD_TEST=1` kernel and `kfd.cpio`.
For example, run the [PCI host tests](../pci/check.py), then
boot the same kernel through three different guest drivers using

```bash
make -C build check-pci
out=build/linux-pci/aarch64
NVME_TEST=1 VIRTIO_PCI_TEST=1 ETHOSU_TEST=1 \
    tests/functional/linux-boot/build.sh aarch64 /path/to/linux-7.2.2 "$out"
run=(tests/functional/linux-boot/run.sh aarch64 "$out" build/aemu-system-aarch64)
NVME_TEST=1 "${run[@]}"
VIRTIO_PCI_TEST=1 "${run[@]}"
ETHOSU_TEST=1 "${run[@]}"
DISK_TEST=nvme "${run[@]}"
DISK_TEST=virtio-pci "${run[@]}"
DISK_FORMAT=qcow2 DISK_TEST=nvme "${run[@]}"
```

Use `MI300X_TEST=1` on both scripts with an AMDGPU-capable Clang and LLD
to [build and run the GPU workload](../mi300x-linux/README.md).
Use `B200_TEST=1` with a preassembled module or an offline SM100a assembler
for the [Blackwell Linux test](../../../hw/accel/b200/README.md#validation).
Run `python3 tests/functional/block/check.py` for standalone format checks.

The [Wormhole test](../wormhole-linux/README.md) additionally
takes `TT_KMD` pointing to the driver sources and `WORMHOLE_TEST=1`.

## Kernel and toolchain coverage

The manual [source workflow](../../../.github/workflows/linux-source.yml)
uses Linux 7.0.7 on Ubuntu 22.04 and Linux 7.3.9 on Ubuntu 26.04. Both
exercise the external smoke initrd, serial console, checkpoints and root
disk persistence. The newer runner also checks VirtIO PCI, NVMe, MI300X,
Wormhole, the AArch64 Ethos-U driver and unmodified upstream defconfigs.
The RISC-V jobs use the runner distribution's OpenSBI package.

The runner attaches the archive with `-initrd`. Its PID 1 writes
`AEMU_INIT_OK` and calls `reboot(POWER_OFF)`.
The runner checks the Linux banner, PID 1 marker and poweroff message in the
serial log and requires a successful emulator exit.
The CoreMark script builds the upstream POSIX port with a static libc and
runs 1000 iterations. All three runners check the iteration count and the
2K validation CRCs. A run under ten guest seconds can pass these functional
checks even though CoreMark prints a warning and rejects the score.

The Ubuntu 26.04 LoongArch64 job also boots Linux built with the upstream
`loongson64_defconfig`. It boots with the external smoke initrd and the default
command line. The job requires the i8042 probe to complete, the init marker
to appear and the guest to power off successfully.
A manual CI run also boots unmodified upstream defconfigs for i386,
x86-64, AArch64 and RISC-V with separate smoke initrds. Both x86 targets
boot the direct ELF image and the compressed `bzImage`. The stock jobs
retain boot transcripts and allow up to 600 seconds for these boots.

The front-end, Linux boot and CoreMark tests share guest toolchain settings.
Set `CROSS_COMPILE_<ARCH>` for a compiler and binutils prefix or `CC_<ARCH>`
to select the compiler command. Use the uppercase target name, for example
`CROSS_COMPILE_LOONGARCH64=/opt/toolchain/bin/loongarch64-linux-gnu-`.
The shell scripts also accept the existing `CC` and `CROSS_COMPILE`
overrides. At the top-level `make`, `CC` selects the compiler for the
emulator running on the host.

The x86-64 test programs target the baseline ISA. The dynamic linking
test selects `-cpu x86-64-v3` for the distribution loader and glibc,
which may require BMI2 even for a baseline application. On Ubuntu 22.04
the frontend CI uses [pinned kernel.org toolchains](../../install-guest-tools.sh)
for AArch64 and RISC-V extension tests. They use the distribution's cross
headers, startup objects and libraries for the glibc tests. The Linux
boot jobs use the distribution cross compilers for those architectures.

## CoreMark under Linux

To run CoreMark under the **same guest Linux kernel**, build a second initrd
with a static guest CoreMark binary. The archive contains the benchmark PID 1
and `/coremark`. Set `INITRD_FILE` to select this archive when running the
guest. A fourth argument to `build.sh` also selects a CoreMark initrd.

```sh
arch=x86_64
out="build/linux-smoke/$arch"
tests/functional/linux-boot/initrd.sh "$arch" "$LINUX_SRC" "$out" "$out/coremark.cpio" \
    "$HOME/coremark_bin/coremark-x86_64-linux-gnu.exe"
INITRD_FILE="$out/coremark.cpio" \
    tests/functional/linux-boot/run.sh "$arch" "$out" build/aemu-system-x86_64 2000
```

The runner checks CRCs, iteration count and poweroff. Serial markers around
fork/exec and wait let it measure host iterations per second independently
of boot and shutdown. Guest clocks may advance at a different rate. Use
the same kernel, guest binary, iteration count and host CPU for comparisons.
The serial transcript is in `$out/coremark.log`.

RISC-V CoreMark requires a compiler with `-march=rva23u64` support. The
i386 guest build uses GCC's 32-bit multilib support on x86 Linux.

## External Linux boot matrix

`tests/functional/linux-boot/boot-matrix.py` discovers `boot-ARCH` and
`boot-min-ARCH` directories. Each directory supplies `initrd.cpio` and
either `Image` (AArch64 and RISC-V) or `vmlinux` (x86 and LoongArch).
The external initrd must start a root shell, mount 9p shares under
`/mnt/TAG`, include BusyBox and `/root/coremark`, and power off on shell
exit. Use a kernel with early console, VirtIO RTC, block and 9p support.
Use `--x86-bzimage` to select `bzImage` on the two x86 targets.
Supply the RISC-V OpenSBI firmware with `--bios FILE` if needed.

```sh
python3 tests/functional/linux-boot/boot-matrix.py --build-dir build \
    --images . --baseline-initrd boot-x86_64/initrd.cpio
python3 tests/functional/linux-boot/boot-matrix.py --arch aarch64 \
    --profile min --cpu model
```

Each fixture runs with the default CPU and a representative model under
both host-paced time and `-icount shift=3,sleep=off`. The runner checks the serial shell, monitor,
RTC progression, a read-only disk, a 9p file, CoreMark CRCs and poweroff.
Each run uses 1000 CoreMark iterations with the 2K validation seeds.
Use `--baseline-initrd` when the minimal x86-64 userspace requires v3.
It replaces just that initrd for the explicit `x86-64-v1` run. The default
Haswell run keeps the matching initrd.

The runner saves command lines, monitor output and guest transcripts in
`tests/boot-matrix/` under the selected build directory, by default
`build/tests/boot-matrix/`. Use `--output DIR` to save them elsewhere.
On timeout the runner asks the monitor for registers, exception state,
IRQs, timers and recent PCs.
