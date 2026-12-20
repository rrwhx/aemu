#!/usr/bin/env bash
# Build a single-CPU Linux kernel and a separate initrd for a smoke guest.
set -eu

if [[ $# != 3 && $# != 4 ]]; then
    echo "usage: $0 {i386|x86_64|aarch64|loongarch64|riscv64} LINUX_SOURCE OUTPUT_DIR [STATIC_COREMARK]" >&2
    exit 2
fi
target=$1
src=$(realpath "$2")
mkdir -p "$3"
out=$(realpath "$3")
here=$(dirname "$(realpath "$0")")
source "$here/fixtures.sh"
toolchain="$here/../../guest_toolchain.py"
settings=$(python3 "$toolchain" "$target" --config)
mapfile -t compiler <<< "$settings"
if [[ $# == 4 && ! -f $4 ]]; then
    echo "missing CoreMark executable: $4" >&2
    exit 2
fi
# Common userspace and diagnostics for the single-CPU test guests.
config=(
    -e PRINTK -e PRINTK_TIME -e KALLSYMS
    -e HIGH_RES_TIMERS -e NO_HZ_IDLE
    -e TTY -e UNIX98_PTYS -d LEGACY_PTYS
    -e PROC_FS -e SYSFS -e SHMEM -e TMPFS -e TMPFS_POSIX_ACL
    -e DEVTMPFS -e DEVTMPFS_MOUNT
    -e BINFMT_ELF -e BINFMT_SCRIPT -e BLK_DEV_INITRD -e RD_GZIP
    --set-str INITRAMFS_SOURCE "" -d INITRAMFS_FORCE
    -d RELOCATABLE -d RANDOMIZE_BASE -d SMP
)
case "$target" in
    i386|x86_64)
        arch=$target
        if [[ $target == x86_64 ]]; then
            config+=(-d IA32_EMULATION -d X86_X32_ABI)
        fi
        image=vmlinux
        # Exercise the PnP UART path with legacy IRQ probing available as a fallback.
        config+=(-e PCI -e ACPI -e PNP -e SERIAL_8250 -e SERIAL_8250_CONSOLE
                 -e SERIAL_8250_PNP -e SERIAL_8250_EXTENDED -e SERIAL_8250_DETECT_IRQ)
        ;;
    aarch64)
        arch=arm64
        image=Image
        config+=(-e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE)
        ;;
    riscv64)
        arch=riscv
        image=Image
        config+=(-e 64BIT -e NONPORTABLE -e MMU -d RISCV_M_MODE -e ARCH_VIRT -e FPU
                 -e RISCV_ISA_FALLBACK -d VT -d INPUT -d SERIO
                 -e SERIAL_8250 -e SERIAL_8250_CONSOLE -e SERIAL_OF_PLATFORM
                 -e POWER_RESET -e POWER_RESET_SYSCON_POWEROFF)
        ;;
    loongarch64)
        arch=loongarch
        image=vmlinux
        config+=(-d VT -d INPUT -d SERIO -e 64BIT -e OF -e EFI -d BUILTIN_DTB
                 -e CPU_HAS_LSX -e CPU_HAS_LASX
                 -e SERIAL_8250 -e SERIAL_8250_CONSOLE -e SERIAL_OF_PLATFORM
                 -e POWER_RESET -e MFD_SYSCON -e POWER_RESET_SYSCON_POWEROFF)
        ;;
    *) echo "unsupported guest: $target" >&2; exit 2 ;;
esac

if [[ ${KFD_TEST:-0} == 1 ]]; then
    if [[ $target != x86_64 || ${MI300X_TEST:-0} == 1 || -z ${HSAKMT_PREFIX:-} ]]; then
        echo "KFD_TEST needs x86_64, HSAKMT_PREFIX and a separate build from MI300X_TEST" >&2
        exit 2
    fi
    # ROCr uses NUMA, futexes and events even on the single-CPU machine.
    config+=(-e SMP --set-val NR_CPUS 8 -e NUMA -e X86_64_ACPI_NUMA -e PCI_MSI
             -e FUTEX -e EPOLL -e EVENTFD -e SIGNALFD -e TIMERFD -e POSIX_TIMERS
             -e MULTIUSER -e FILE_LOCKING -e ADVISE_SYSCALLS -e MEMFD_CREATE
             -e NET -e UNIX -e MODULES -e HWMON -e PCI_IOV -e PCI_PASID -e PCI_ATS
             -e PCI_PRI -e IOMMU_SUPPORT -e PCI_P2PDMA -e HMM_MIRROR -e DRM
             -e DRM_AMDGPU -e HSA_AMD -d DRM_AMD_DC)
fi

pci_storage=0
targets=("$image" headers)
if [[ ${WORMHOLE_TEST:-0} == 1 ]]; then
    if [[ -z ${TT_KMD:-} || ! -f $TT_KMD/ioctl.h || ! -f $TT_KMD/Makefile ]]; then
        echo "WORMHOLE_TEST requires TT_KMD pointing to a tt-kmd source tree" >&2
        exit 2
    fi
    # SYNC_FILE selects the DMA-BUF framework used by tt-kmd.
    config+=(-e MODULES -e SYNC_FILE -e HWMON)
    targets+=(modules)
fi
if [[ ${DISK_TEST:-0} == nvme || ${DISK_TEST:-0} == virtio-pci ||
      ${NVME_TEST:-0} == 1 || ${VIRTIO_PCI_TEST:-0} == 1 ]]; then
    config+=(-e VIRTIO_PCI -e BLK_DEV_NVME)
    DISK_TEST=1
    pci_storage=1
fi
if [[ $pci_storage == 1 || ${WORMHOLE_TEST:-0} == 1 || ${MI300X_TEST:-0} == 1 ||
      ${B200_TEST:-0} == 1 ]]; then
    config+=(-e PCI -e PCI_MSI -e PCI_HOST_GENERIC)
    if [[ $target == i386 ]]; then
        config+=(-e X86_UP_APIC -e X86_UP_IOAPIC)
    fi
fi
if [[ ${NVME_TEST:-0} == 1 || ${VIRTIO_PCI_TEST:-0} == 1 ]]; then
    VIRTIO_TEST=1
fi
if [[ ${DISK_TEST:-0} == 1 || ${VIRTIO_TEST:-0} == 1 ]]; then
    config+=(-e BLOCK -e BLK_DEV -e VIRTIO_MENU -e VIRTIO_MMIO -e VIRTIO_BLK
             -d VIRTIO_MMIO_CMDLINE_DEVICES -e EXT2_FS)
fi
if [[ ${VIRTIO_TEST:-0} == 1 || ${RTC_TEST:-0} == 1 ]]; then
    config+=(-e RTC_CLASS -e VIRTIO_RTC -e VIRTIO_RTC_CLASS -e RTC_INTF_DEV)
fi
if [[ ${VIRTIO_TEST:-0} == 1 ]]; then
    config+=(-e HW_RANDOM -e HW_RANDOM_VIRTIO -e NET -e INET -e NETDEVICES
             -e VIRTIO_NET -e PACKET -e NET_9P -e NET_9P_VIRTIO -e 9P_FS)
fi

if [[ ${ETHOSU_TEST:-0} == 1 ]]; then
    config+=(-e DRM -e DRM_ACCEL -e DRM_ACCEL_ARM_ETHOSU -e CMA -e DMA_CMA)
fi

kmake=(make -C "$src" O="$out" ARCH="$arch" CROSS_COMPILE="${compiler[0]}" CC="${compiler[1]}")
"${kmake[@]}" tinyconfig
"$src/scripts/config" --file "$out/.config" "${config[@]}"
"${kmake[@]}" olddefconfig
if [[ ${KFD_TEST:-0} == 1 ]] && ! grep -qx 'CONFIG_HSA_AMD=y' "$out/.config"; then
    echo "KFD_TEST requires built-in AMDGPU with HSA support" >&2
    exit 2
fi
if [[ $pci_storage == 1 ]]; then
    for option in BLK_DEV_NVME VIRTIO_PCI PCI_MSI; do
        if ! grep -qx "CONFIG_${option}=y" "$out/.config"; then
            echo "PCI storage tests require CONFIG_${option}=y" >&2
            exit 2
        fi
    done
fi
if [[ ${ETHOSU_TEST:-0} == 1 ]] && ! grep -qx 'CONFIG_DRM_ACCEL_ARM_ETHOSU=y' "$out/.config"; then
    echo "ETHOSU_TEST requires an Arm kernel with the Ethos-U accelerator driver" >&2
    exit 2
fi
"${kmake[@]}" -j"${JOBS:-8}" "${targets[@]}"
if [[ ${WORMHOLE_TEST:-0} == 1 ]]; then
    # Keep all Kbuild outputs and the module's matching UAPI in this build tree.
    mkdir -p "$out/tt-kmd"
    cp "$TT_KMD"/*.[ch] "$TT_KMD/Makefile" "$out/tt-kmd/"
    "${kmake[@]}" -j"${JOBS:-8}" M="$out/tt-kmd" modules
fi
# Each requested workload has a separate archive. Keep initrd.cpio for
# the basic boot, serial, checkpoint, root disk or CoreMark fixture.
unset RTC_TEST VIRTIO_TEST VIRTIO_PCI_TEST NVME_TEST ETHOSU_TEST WORMHOLE_TEST MI300X_TEST KFD_TEST B200_TEST
"$here/initrd.sh" "$target" "$src" "$out" "$out/initrd.cpio" "${@:4}"
for fixture in "${fixtures[@]}"; do
    env "${fixture^^}_TEST=1" "$here/initrd.sh" "$target" "$src" "$out" "$out/$fixture.cpio"
done
