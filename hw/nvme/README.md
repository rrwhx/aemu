# NVMe over PCIe

Each `-device nvme-pci` adds an independent PCI function backed by a
[raw or QCOW2 disk](../../block/README.md). The controller exposes one namespace (NSID 1) of 512-byte logical
blocks. The virtual disk must be nonempty and its length must be a multiple of
512 bytes. The default is read-write. For example, to expose two disks
to a guest booted with an external initramfs, use

```bash
build/aemu-system-aarch64 -kernel Image -initrd initrd.cpio \
    -device nvme-pci,file=work.raw,serial=work-01 \
    -device nvme-pci,file=reference.raw,readonly=on
```

Double a comma in an image path to escape it. Read-only devices open the
backing file read-only, set the namespace attribute seen by Linux and reject
write commands at the controller. Avoid concurrent writers to a backing file.

By default the controller serial and namespace EUI-64 derive from the PCI slot.
Use `serial=` to specify 1–20 ASCII letters, digits, periods, underscores or
hyphens. The controller reports the serial in Identify and includes it in
the subsystem NQN. Changing the serial leaves the namespace EUI-64 unchanged.

For a root filesystem on the first disk, build the PCI host, `CONFIG_BLK_DEV_NVME`
and the filesystem driver into the kernel. Use `root=/dev/nvme0n1 rootwait`
for a whole-disk filesystem or `root=/dev/nvme0n1p1 rootwait` for the first
partition. Include the console and any other board-specific options when
overriding `-append`.

## Controller model

AEMU exposes NVMe through PCIe only. The [PCI function](pci.c) supplies
the BARs, device identity, DMA address space and interrupt routes. The
[controller](ctrl.c) handles the registers, queues and commands. The
guest rings a doorbell with an MMIO write to BAR0. The controller uses
DMA to fetch submissions, transfer payloads and post completions.

The device implements the NVMe 1.4 NVM command set subset used by the Linux
PCI driver. The controller has PCI ID `1234:4e56`, class `010802`. Both BARs
are 64-bit memory BARs. BAR0 covers 8 KiB, with queue doorbells starting
at 0x1000 and a four-byte stride. BAR4 covers 4 KiB for the MSI-X table
and pending-bit array. PCI configuration space supplies their addresses.

* One admin queue pair and up to eight I/O submission and completion
  queues support 64-byte submissions and 16-byte completions. I/O queue
  depth is at most 1024 entries. Multiple submission queues can share a
  completion queue. A full completion queue resumes on the next valid
  head doorbell.
* Controller pages are 4096 bytes. Queue storage is physically contiguous.
  Read, write and compare accept up to 1 MiB per command. Payloads can
  use PRPs, linked PRP lists, or byte-aligned unkeyed data-block SGLs.
  The SGL walker accepts at most 257 data buffers and traverses at most
  514 descriptors, including links. DMA requires PCI bus mastering and
  guest RAM covering each complete access.
* The PCI bus provides level-triggered INTx, a single MSI, or nine
  MSI-X vectors, including vector 0 for the admin queue. A doorbell
  schedules up to four work items per event loop round. The controller
  posts completions synchronously. A full completion queue blocks its
  submission queues until the guest advances the completion head.
* Admin commands cover identify, I/O queue management, get/set features,
  asynchronous events, abort of an outstanding event request and log pages.
  The error log keeps the last entry. SMART counters reflect the current
  device lifetime. The composite temperature is fixed at 300 K. Its upper
  and lower warning thresholds are programmable.
* I/O commands include read, write, compare, write zeroes and flush.
  Forced unit access and a disabled write cache synchronize writes to
  the backing file. Normal shutdown flushes the disk. Disabling the
  controller resets its queues and cancels scheduled work.

The model omits namespace management, metadata and protection information,
fused operations, dataset management, controller memory buffers and
persistent controller state. Checkpoints require a machine without PCI
devices. Controller behavior is functional and does not model flash latency.

## Tests

The [queue test](../../tests/functional/nvme/queues.c) programs the device
through ECAM and BARs using DMA above 4 GiB. It exercises shared queues,
phase wrap, PRP and SGL chains, bad DMA, temperature and error events,
masked MSI-X pending bits, INTx, MSI, shutdown and reset. Run it alongside
the PCI bridge and VirtIO transport checks with

```bash
make -C build check-pci
```

For an end-to-end test, use a Linux 7.2.2 source tree and the selected
[guest toolchain](../../tests/guest_toolchain.py). The scripts support
`i386`, `x86_64`, `aarch64`, `riscv64` and `loongarch64`. For RISC-V use
OpenSBI with AIA support, such as OpenSBI 1.8. Configure AEMU once
from the source root before building the system emulator.

```bash
arch=aarch64
out=build/linux-pci/$arch
emu=build/aemu-system-$arch
./configure
make -C build -j8 "aemu-system-$arch"
NVME_TEST=1 VIRTIO_PCI_TEST=1 JOBS=8 \
    tests/functional/linux-boot/build.sh "$arch" "$LINUX_SRC" "$out"
run=(tests/functional/linux-boot/run.sh "$arch" "$out" "$emu")
NVME_TEST=1 "${run[@]}"
VIRTIO_PCI_TEST=1 "${run[@]}"
DISK_TEST=nvme "${run[@]}"
DISK_TEST=virtio-pci "${run[@]}"
```

Build flags are additive. A single kernel build creates independent
`initrd.cpio`, `nvme.cpio` and `virtio.cpio` fixtures. Each run selects
one fixture, with `INITRD_FILE` available as an explicit override.
The NVMe test boots twice, with MSI-X and with `pci=nomsi` for INTx.
The [guest](../../tests/functional/nvme/init.c) checks the negotiated
mode in PCI configuration space, issues NVMe ioctls, performs block I/O
and resets a controller. Two NVMe disks, a VirtIO-PCI disk and RNG and
a VirtIO-MMIO disk coexist. The host verifies both backing files.

The VirtIO-PCI test covers RTC, block, entropy, 9p and packet networking.
Add `VIRTIO_MULTI=1` for two disks and two exports or `VIRTIO_NET_TEST=user`
to test IP traffic with libslirp. Each `DISK_TEST` variant boots an ext2
root three times to check writes, persistence and read-only operation.
All tests use disposable images.
