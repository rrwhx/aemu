#!/usr/bin/env bash
# Build a direct-boot Linux kernel and its matching module tree outside the source tree.
set -euo pipefail

configure_only=0
if [[ ${1:-} == --config-only ]]; then
    configure_only=1
    shift
fi
if [[ $# != 3 && $# != 4 ]]; then
    echo "usage: $0 [--config-only] ARCH LINUX_SOURCE OUTPUT [BASE_CONFIG]" >&2
    exit 2
fi
target=$1
src=$(realpath "$2")
root=$(dirname "$(dirname "$(realpath "$0")")")
mkdir -p "$3"
out=$(realpath "$3")
build=$out/build
mkdir -p "$build"
toolchain=$(python3 "$root/tests/guest_toolchain.py" "$target" --config)
mapfile -t compiler <<< "$toolchain"
arch=$target
image=vmlinux
board=()
case "$target" in
    i386|x86_64)
        image=arch/x86/boot/bzImage
        board=(-e ACPI -e SERIAL_8250 -e SERIAL_8250_CONSOLE)
        if [[ $target == i386 ]]; then
            board+=(-e X86_UP_APIC -e X86_UP_IOAPIC)
        fi ;;
    aarch64)
        arch=arm64
        image=arch/arm64/boot/Image
        board=(-e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE) ;;
    riscv64)
        arch=riscv
        image=arch/riscv/boot/Image
        board=(-e 64BIT -e MMU -e ARCH_VIRT -e RISCV_ISA_FALLBACK) ;;
    loongarch64)
        arch=loongarch
        board=(-e 64BIT -e EFI -d BUILTIN_DTB) ;;
esac
if [[ $target != i386 && $target != x86_64 ]]; then
    board+=(-e OF -e PCI_HOST_GENERIC -e POWER_RESET -e MFD_SYSCON -e POWER_RESET_SYSCON_POWEROFF)
    if [[ $target != aarch64 ]]; then
        board+=(-e SERIAL_8250 -e SERIAL_8250_CONSOLE -e SERIAL_OF_PLATFORM)
    fi
fi
kmake=(make -C "$src" O="$build" ARCH="$arch" CROSS_COMPILE="${compiler[0]}" CC="${compiler[1]}")
if [[ $# == 4 ]]; then
    cp "$4" "$build/.config"
else
    "${kmake[@]}" defconfig
fi
# Shared distribution profile. Keep the root device stack independent of the initrd.
builtin=(
    MODULES MODULE_UNLOAD ELF_CORE BINFMT_ELF BINFMT_SCRIPT BLK_DEV_INITRD
    RD_GZIP RD_XZ RD_ZSTD RD_LZ4 PROC_FS SYSFS DEVTMPFS DEVTMPFS_MOUNT
    TTY UNIX98_PTYS PRINTK HIGH_RES_TIMERS POSIX_TIMERS EPOLL SIGNALFD TIMERFD EVENTFD
    BLOCK BLK_DEV PARTITION_ADVANCED EFI_PARTITION MSDOS_PARTITION PCI PCI_MSI
    VIRTIO_MENU VIRTIO_PCI VIRTIO_MMIO VIRTIO_BLK BLK_DEV_NVME VIRTIO_CONSOLE
    HW_RANDOM HW_RANDOM_VIRTIO
    RTC_CLASS VIRTIO_RTC VIRTIO_RTC_CLASS RTC_INTF_DEV
    EXT4_FS EXT4_FS_POSIX_ACL EXT4_FS_SECURITY FAT_FS VFAT_FS NLS NLS_CODEPAGE_437 NLS_ISO8859_1
    BLK_DEV_LOOP AUTOFS_FS CONFIGFS_FS TMPFS TMPFS_POSIX_ACL TMPFS_XATTR
    OVERLAY_FS SQUASHFS SQUASHFS_XZ SQUASHFS_ZSTD FUSE_FS
    NET INET IPV6 PACKET UNIX NETDEVICES VIRTIO_NET VSOCKETS VIRTIO_VSOCKETS
    NET_9P NET_9P_VIRTIO 9P_FS NETFILTER NETFILTER_ADVANCED
    NAMESPACES USER_NS NET_NS CGROUPS CGROUP_PIDS CGROUP_SCHED FAIR_GROUP_SCHED
    CFS_BANDWIDTH MEMCG PSI BPF_SYSCALL CGROUP_BPF SECCOMP SECCOMP_FILTER
    FANOTIFY FANOTIFY_ACCESS_PERMISSIONS MD BLK_DEV_DM
)
modules=(DM_MULTIPATH DM_CRYPT DM_SNAPSHOT DM_THIN_PROVISIONING DM_VERITY
         BTRFS_FS XFS_FS NF_CONNTRACK NF_TABLES NF_NAT NFT_NAT NFT_CT NFT_MASQ
         TUN VETH BRIDGE VXLAN)
flags=(-d LOCALVERSION_AUTO --set-str LOCALVERSION -aemu -e DEBUG_INFO_NONE
       -d DEBUG_INFO -d DEBUG_INFO_BTF)
for key in "${builtin[@]}"; do flags+=(-e "$key"); done
for key in "${modules[@]}"; do
    # A base configuration may need one of these before modules are available.
    if ! grep -qx "CONFIG_$key=y" "$build/.config"; then
        flags+=(-m "$key")
    fi
done
"$src/scripts/config" --file "$build/.config" "${board[@]}" "${flags[@]}"
"${kmake[@]}" olddefconfig
for key in MODULES VIRTIO_PCI VIRTIO_MMIO VIRTIO_BLK BLK_DEV_NVME EXT4_FS CONFIGFS_FS \
           VIRTIO_CONSOLE VIRTIO_VSOCKETS BPF_SYSCALL CGROUP_BPF MEMCG; do
    if ! grep -qx "CONFIG_$key=y" "$build/.config"; then
        echo "missing CONFIG_$key=y" >&2
        exit 1
    fi
done
if (( configure_only )); then exit 0; fi
"${kmake[@]}" -j"${JOBS:-$(nproc)}" "$(basename "$image")" modules
release=$(cat "$build/include/config/kernel.release")
stage=$(mktemp -d "$out/.modules.XXXXXXXX")
trap 'rm -rf -- "$stage"' EXIT
"${kmake[@]}" modules_install INSTALL_MOD_PATH="$stage" INSTALL_MOD_STRIP=1
depmod -b "$stage" "$release"
tar -C "$stage" --exclude="lib/modules/$release/build" --exclude="lib/modules/$release/source" \
    -czf "$out/modules-$release.tar.gz" "lib/modules/$release"
mkdir -p "$out/boot"
for file in vmlinux System.map; do cp "$build/$file" "$out/boot/$file"; done
if [[ $image != vmlinux ]]; then cp "$build/$image" "$out/boot/"; fi
cp "$build/.config" "$out/boot/config"
printf '%s\n' "$release" > "$out/boot/kernel.release"
