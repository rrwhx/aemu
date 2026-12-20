# Distribution boot tests

[check.py](check.py) runs an installed Debian or Ubuntu system with its
own systemd, shared libraries and package database. It needs a trusted,
standalone raw or QCOW2 disk, an ext4 root, the guest kernel and any initrd
needed to mount that root. No host mounts or root privileges are required.
Install `qemu-utils`, `e2fsprogs` and `fdisk` on the test host. The tools
prepare and check images offline. AEMU itself opens the disk.

Run `./configure` once from the AEMU source root and build the system
emulator for your guest, for example `make -C build -j8 aemu-system-x86_64`.
For a separate build directory, pass its path to `check.py --build-dir`.

By default the script creates a directory under `build/distro/`.
Use `--output` to choose another path. It copies the input into a private image, installs a
[one-shot service](aemu-distro.service) and [shell test](aemu-distro), and
leaves the original unchanged. Its startup target is `multi-user.target`.
Cloud-init is disabled. An optional `--offline-link` gives systemd-networkd
a static address on an isolated Unix socket pair without a default route.
This avoids waiting for a DHCP server on the RISC-V server image.

The service verifies PID 1, the startup target, glibc, the dynamic loader,
the dpkg architecture and the actual device backing `/`. It writes 64 KiB
from `/usr/bin/dash` with fsync, reads it through direct I/O, compares the
contents and powers off. The host checks the markers and process status,
runs `qemu-img check` on writable QCOW2 disks and `e2fsck -fn` on the resulting
ext4 filesystem, and independently compares the persisted bytes. Logs,
the command line and the private guest disk are kept for inspection. The
test covers startup and local storage. It does not log into an account or
exercise the public network.

## Extract a kernel and initrd

Run [extract.py](extract.py) from the source root with a trusted,
standalone raw or QCOW2 disk. It makes a temporary sparse raw copy and
uses `sfdisk` and `debugfs` to inspect it without mounting it. The output
directory must be empty and its filesystem must support the virtual size
of the source image.

```sh
python3 tests/functional/distro/extract.py --arch x86_64 \
    --output build/resolute-boot resolute-amd64.qcow2
```

The script prints a command for the local `build/` with `snapshot=on`.
Review the CPU model, boot arguments and root device before using it.
For RISC-V, supply `--bios` if the OpenSBI path differs on the host.
The LoongArch conversion uses [loongarch-zboot.py](loongarch-zboot.py).

The root filesystem must be ext2, ext3 or ext4 and contain `etc` and
`usr`. The helper checks a separate ext volume labelled `BOOT` first,
then uses `/boot` on the root filesystem if that volume is absent. You
can select `--root-partition N` and `--boot-partition N` explicitly.
Partition zero denotes a bare filesystem. With several installed
kernels choose `--kernel-version VERSION`. An initrd is included only
when its version matches the selected kernel. A kernel without an
initrd needs built-in drivers for its disk and root filesystem.

## Measure a serial login and poweroff

To measure startup up to the first serial login prompt, pass the emulator
command to [boot.py](../../bench/boot.py). Leave the stdio Monitor enabled.
The runner sends Ctrl+A x at the prompt, so use a disposable snapshot. It
prints per-run times, the median and the range. No credentials are needed.

```sh
python3 tests/bench/boot.py --runs 3 --until login build/aemu-system-x86_64 \
    -cpu x86-64-v3 -icount shift=2,sleep=off \
    -kernel boot/linux-x86_64/boot/vmlinux \
    -device virtio-blk-pci,file=resolute-amd64.qcow2,snapshot=on \
    --append-extra 'root=/dev/vda1 rw'
```

[login.py](login.py) measures elapsed host time from launching AEMU through
a normal root login and a clean guest shutdown. Use a trusted test image
with serial root login already configured, English login and password
prompts, and a shell prompt like `root@vm:~# `. Both runners ignore ANSI
colours and terminal titles when matching prompts. Use a password dedicated
to the test VM. The runner asks for it on the host terminal before timing
starts. It makes one login attempt and saves no serial transcript.

```sh
./configure --build-dir=build/bench --enable-stat
make -C build/bench -j8 aemu-system-x86_64
python3 tests/functional/distro/login.py x86_64 --build-dir build/bench \
    --image resolute-amd64.qcow2 --kernel boot/linux-x86_64/boot/vmlinux
```

The default root partition is 1. Use `--partition 0` for a bare filesystem,
`--initrd` for a matching distribution initramfs, and `--bios` for a custom
RISC-V OpenSBI path. The benchmark uses the default RAM size, one VirtIO
disk with `snapshot=on`, `-monitor none` and `-icount shift=2,sleep=off`.
It uses PCI except on LoongArch, where it uses MMIO. The x86-64 model is
`x86-64-v3`. This full-login test uses an explicit `-append` with the serial
console and root filesystem. Use the same kernel arguments in both commands
when comparing times. The guest keeps its installed services and login configuration.

Each timestamp is cumulative. The runner records the login, password and
shell prompts, checks that `id -u` returns zero, runs `poweroff`, then
requires the kernel power-down message and a zero emulator exit status.
Compare the final elapsed time together with `aemu-stat` and `aemu-decode`.
Keep the disk, kernel, build flags, host CPU and guest options fixed.
The instruction clock does not eliminate host scheduling or input timing
variation. Report any difference in retired guest instructions.

## Build a distribution kernel

[build-distro-kernel.sh](../../../scripts/build-distro-kernel.sh) builds
Linux from a clean source tree. It accepts `i386`, `x86_64`, `aarch64`,
`loongarch64` and `riscv64` and uses the [guest toolchain overrides](../../guest_toolchain.py).
Use separate output directories. Install the normal Linux build
dependencies and `kmod` for `depmod`.

```sh
arch=x86_64
out=build/linux-$arch
scripts/build-distro-kernel.sh --config-only "$arch" "$LINUX_SRC" "$out"
JOBS=8 scripts/build-distro-kernel.sh "$arch" "$LINUX_SRC" "$out"
release=$(cat "$out/boot/kernel.release")
tar -tzf "$out/modules-$release.tar.gz" | head
```

The default base is the architecture's `defconfig`. Append a fourth
argument to supply your own base configuration. The shared profile
builds root storage, VirtIO devices, ext4, VFAT, configfs and cgroup
BPF into the kernel. Device mapper targets, network features and
additional filesystems can be modules. Kconfig resolves dependencies.
Inspect `boot/config` for the final choices.

The output includes `boot/vmlinux`, the architecture's boot image where
applicable, `boot/System.map`, `boot/kernel.release` and a compressed
archive with `lib/modules/RELEASE` and its dependency indexes. Extract the
archive into the **guest** root filesystem. Keep it paired with the
kernel from that build. Match the architecture even if two releases
have the same name. Prepare a matching initramfs separately when early
boot needs modules.

## Check Linux VirtIO drivers

[virtio.py](virtio.py) builds a static PID 1, boots MMIO and PCI guests
and checks Console and vsock round trips. This uses `cpio` and static
guest libc development files. Use `--bus mmio` or `--bus pci` for just
one transport. The optional `--module` argument takes an uncompressed
module whose dependencies are built in.

```sh
python3 tests/functional/distro/virtio.py x86_64 \
    --kernel build/linux-x86_64/boot/bzImage --net
```

`--net` needs an AEMU build with Slirp. It enables guest loopback access
for the test and verifies both TCP and UDP forwarding on local ports.
Use this test only with a trusted kernel. See the [device options](../../../README.md#guest-communication).

## Tested guests

| Guest | Distribution and stock kernel | Disk paths exercised |
| --- | --- | --- |
| x86_64 | Ubuntu Minimal 24.04.5 LTS, 6.8.0-155-generic | VirtIO-PCI and NVMe |
| i386 | Debian 12.15 Bookworm, 6.1.0-50-686-pae | VirtIO-PCI and NVMe |
| aarch64 | Ubuntu Minimal 24.04.5 LTS, 6.8.0-155-generic | VirtIO-PCI and NVMe |
| riscv64 | Ubuntu Server 24.04.5 LTS, 7.0.0-38-generic | VirtIO-PCI and NVMe |
| loongarch64 | Debian sid loong64, 7.3.8+deb14-loong64 | VirtIO-MMIO |

The packaged LoongArch kernel lacked the generic PCI host driver. The same
Debian installation also passed VirtIO-PCI and NVMe with a separately
built Linux 7.3.8 kernel. No initcall blacklists or crypto self-test
bypasses were used. These are direct kernel boots. They do not exercise
a distribution's UEFI boot manager.

Run one large boot at a time or use `--deterministic` for instruction-based
time. Under heavy host load some real-time boots exceeded systemd's 90 s
device timeout for the BOOT or UEFI partition. Ubuntu 24.04 also passed
a real-time run with `--append systemd.default_device_timeout_sec=240s`.
This is an optional guest timeout override. A run that enters emergency
mode fails. The shell prints failed units at the time of the test. Earlier
service retries can be inspected separately in `boot.log`.

## Ubuntu

The inputs were downloaded from the signed
[Minimal 24.04 release](https://cloud-images.ubuntu.com/minimal/releases/noble/release-20261211/)
and [Server 24.04 release](https://cloud-images.ubuntu.com/releases/noble/release-20261017/).
Check `SHA256SUMS.gpg` with the Ubuntu cloud image keyring and verify the
selected file against `SHA256SUMS` before using it.

| Disk | SHA-256 |
| --- | --- |
| `ubuntu-24.04-minimal-cloudimg-amd64.img` | `998917f30f02a11770923b651ee0b8526b54096b375981b4b3d1fbf232e59b60` |
| `ubuntu-24.04-minimal-cloudimg-arm64.img` | `7796da5675bf13d2a9b7308b51b655433c4d405b5740994c75bab60ecb72b200` |
| `ubuntu-24.04-server-cloudimg-riscv64.img` | `2d48190b4de1a809879c7b2137381a24b52a3a23a65b4d4a7b3f6d7ae774b7e9` |

For the Minimal images [ubuntu.py](ubuntu.py) extracts the kernel from
the boot volume, using Linux's `scripts/extract-vmlinux` for x86 and gzip for
Arm. VirtIO block is built in. For NVMe, the helper builds a small
[initramfs](nvme-init.c) using the image's matching modules. Install
`zstd` and use an existing Linux 7.2.2 [smoke build](../linux-boot/build.sh)
for its exported headers and `gen_init_cpio`. This build supplies tools
only. The tested kernel and drivers come from the distribution image.

```bash
tests=tests/functional/distro
arch=x86_64
disk=ubuntu-24.04-minimal-cloudimg-amd64.img
k=build/ubuntu-boot/$arch
python3 "$tests/ubuntu.py" --arch "$arch" --image "$disk" --output "$k" \
    --linux-source "$LINUX_SRC" --linux-build "build/linux-smoke/$arch"
python3 "$tests/check.py" "$arch" --kernel "$k/vmlinux" --image "$disk" \
    --transport virtio-blk-pci --format compressed --deterministic
python3 "$tests/check.py" "$arch" --kernel "$k/vmlinux" --image "$disk" \
    --initrd "$k/nvme.cpio" --transport nvme-pci --format qcow2
```

For AArch64 select `arch=aarch64`, the arm64 image and `"$k/Image"`.
For RISC-V use the original kernel and initrd from the server image.

```bash
tests=tests/functional/distro
disk=ubuntu-24.04-server-cloudimg-riscv64.img
k=build/ubuntu-boot/riscv64
python3 "$tests/ubuntu.py" --arch riscv64 --image "$disk" --output "$k"
python3 "$tests/check.py" riscv64 --kernel "$k/Image" --initrd "$k/initrd.img" \
    --bios /usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin \
    --image "$disk" --transport nvme-pci --offline-link --deterministic
```

## Debian

We used bare ext4 volumes populated with `debootstrap` from signed Debian
repositories. The base system needs systemd as PID 1, udev, dpkg, dash,
coreutils, diffutils, libc-bin and util-linux. Use the matching packaged
kernel and an external initramfs that loads the transport, block and ext4
modules with their dependencies, mounts the root from the command line
and switches to `/sbin/init`. For i386 extract the PAE vmlinuz with Linux's
`scripts/extract-vmlinux`. For loong64 use [loongarch-zboot.py](loongarch-zboot.py)
to unpack the EFI image into an ELF container with the original kernel code.
The test below assumes the system volume has no partition table.

```bash
tests=tests/functional/distro
python3 "$tests/check.py" i386 --memory 1024M --partition 0 --image bookworm.raw \
    --kernel vmlinux --initrd initrd.cpio --transport nvme-pci --format compressed
python3 "$tests/loongarch-zboot.py" vmlinuz debian-vmlinux
python3 "$tests/check.py" loongarch64 --memory 1024M --partition 0 --image debian.raw \
    --kernel debian-vmlinux --initrd debian-initrd.cpio --transport virtio-blk-mmio
```

Use `--format raw` to boot the writable private raw copy, `qcow2` for a
native QCOW2 copy, `compressed` for zlib-compressed clusters, `zstd` for
Zstandard-compressed clusters, or `overlay` for a persistent QCOW2 layer
over a private raw base. The `zstd` test requires zstd support in both
AEMU and `qemu-img`. Use `--partition 1`
for the first partition of a GPT image. The default guest RAM is 1536 MiB.
