# Block images

VirtIO MMIO, VirtIO PCI and NVMe use the same synchronous block backend.
All three take the same disk options. Use a virtual size divisible by 512
bytes. NVMe rejects a partial final sector and VirtIO exposes whole sectors.

```text
-device virtio-blk-mmio,file=root.raw,format=raw
-device virtio-blk-pci,file=ubuntu.img,format=qcow2,snapshot=on
-device nvme-pci,file=data.qcow2,format=qcow2,readonly=on
```

## Opening an image

* `format=auto` is the default. The first four bytes `51 46 49 fb` select
  QCOW2. A malformed or unsupported QCOW header fails the open. Other files
  are treated as raw. In this mode, a guest write that would turn a raw
  image's prefix into QCOW magic fails, including a split write.
* `format=raw` always treats the file as guest bytes and permits any prefix.
  Use it for known raw disks. `format=qcow2` requires a valid QCOW2 image.
* The default is writable. `readonly=on` opens the image read-only, advertises
  write protection and rejects writes and zeroes.
* `snapshot=on` lets a guest write to a disposable QCOW2 overlay. The original
  image and all its parents are opened read-only. The overlay uses a sparse
  Linux memfd with 64 KiB clusters, so its memory use grows with the working
  set. Flushes apply to the overlay. All overlay changes vanish on exit.
  Choose either this mode or `readonly=on`.
* AEMU takes shared or exclusive `flock` locks on regular files, allowing
  concurrent readers or one writer. On local Linux filesystems these locks
  are independent of [QEMU's file locks](https://www.qemu.org/docs/master/system/images.html#disk-image-file-locking).
  Close other writers before opening any file in the chain, even when
  using a temporary overlay.

## Persistent overlays

By default, opening an image that names a backing file fails before AEMU
looks up that file. Enable `backing=on` only for a trusted chain in a
dedicated directory. The guest can read data from the files named by the
image. Only the top image is writable.

```sh
cd images
qemu-img create -f qcow2 -F raw -b base.raw work.qcow2
# Run AEMU with this device argument from the same directory
# -device nvme-pci,file=work.qcow2,format=qcow2,backing=on
```

Each embedded name must be a regular file's basename in the directory of
the supplied image path. Absolute paths, directory components, colons,
symlinks, special files and cycles are rejected. The chain limit is 32
files including the top image. Each parent uses the stored raw or QCOW2
format if available, otherwise auto detection. Holes read through to the
next image, with zeroes past the end of a shorter parent. Explicit zeroes
mask parent data. Add `snapshot=on` to make all changes disposable.

## QCOW2 compatibility

The implementation follows the [QEMU format specification](https://www.qemu.org/docs/master/interop/qcow2.html).
The emulator reads and writes images directly. The examples and tests use
`qemu-img` for preparation and independent checks.

| Feature | Behavior |
| --- | --- |
| Layout | v2 and v3, 512 B to 2 MiB clusters. Extended L2 entries use at least 16 KiB clusters. |
| Allocation | Sparse reads, zero clusters, extended subclusters and preallocation. Full-cluster zero writes can release data for reuse. |
| Refcounts | 1, 2, 4, 8, 16, 32 or 64 bits. Clean lazy-refcount images are supported. Writes update references eagerly. |
| Compression | DEFLATE (zlib) and optional Zstandard (zstd) clusters are decompressed on demand. Updates replace them with ordinary uncompressed clusters. |
| Internal snapshots | The active disk is exposed. Writes preserve saved roots via copy-on-write. Manage snapshots offline with an image tool. |
| Limits | 32 MiB per L1 table, 8 MiB of refcount tables, up to 65,536 internal snapshots. Virtual capacity stays fixed. |

Configure detects `libzstd` automatically. Use `./configure --enable-zstd`
to require it. Builds without the library reject images that specify zstd
when the disk opens. VirtIO and NVMe use the same backend and take the
same `format=qcow2` option for both compression methods.

To create a compressed copy of a raw disk with a zstd-enabled QEMU, run

```sh
qemu-img convert -f raw -O qcow2 -c -o compression_type=zstd disk.raw disk-zstd.qcow2
```

Opening a disk checks active and saved mappings, metadata overlap and
reference counts. The temporary validation index takes four bytes per
host cluster. Damaged compressed data can also fail a later read.
Unsupported images include encrypted disks, external data files,
persistent bitmaps, unknown incompatible features and images
marked dirty or corrupt.

A guest flush synchronizes the backing storage for the writable layer.
VirtIO writes use write-through until the driver negotiates flush support.
NVMe honors forced unit access and the volatile write cache setting.
AEMU sets the v3 dirty bit before changing mappings and clears it after
a successful flush or clean close. An interrupted update may require
offline recovery. Version 2 lacks a dirty bit. Keep a backup and run
`qemu-img check` offline after an interrupted write.

## Exit status

A failed backend write, zero write, flush or writable file close marks
that disk as failed until teardown. A successful retry leaves the first
error recorded. AEMU still closes all disks and reports the affected
image and error on stderr. On normal shutdown or Monitor quit a failed
disk changes an otherwise successful exit to status 1. An existing
nonzero status is preserved. Invalid guest requests, such as writes to
a read-only device, are reported to the guest separately.

## Verification

`make -C build check-block` tests the configured backend and compares
results with `qemu-img check` and `qemu-img compare`. A zstd-capable
`qemu-img` can also exercise the rejection path with
`make -C build ZSTD=0 check-block`. The Linux boot runner
accepts `DISK_FORMAT=raw` or `DISK_FORMAT=qcow2` with `DISK_TEST=1`,
`DISK_TEST=virtio-pci` or `DISK_TEST=nvme`. It checks disposable writes,
persistence after reboot and read-only operation.
