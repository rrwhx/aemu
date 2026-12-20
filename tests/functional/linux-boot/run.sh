#!/usr/bin/env bash
# Boot a build.sh output, require a PID 1 marker and an orderly guest shutdown.
set -eu

if [[ $# != 3 && $# != 4 ]]; then
    echo "usage: $0 ARCH KERNEL_OUTPUT EMULATOR [COREMARK_ITERATIONS]" >&2
    exit 2
fi
arch=$1
out=$2
emu=$3
console=ttyS0
case "$arch" in
    i386|x86_64)
        args=(-kernel "${X86_KERNEL:-$out/vmlinux}")
        ;;
    aarch64)
        args=(-kernel "$out/arch/arm64/boot/Image")
        console=ttyAMA0
        ;;
    riscv64)
        if [[ -f $out/arch/riscv/boot/Image ]]; then
            bios=${OPENSBI_BIN:-/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin}
            args=(-bios "$bios" -kernel "$out/arch/riscv/boot/Image")
        else
            args=(-kernel "$out/fw_payload.elf")
        fi
        ;;
    loongarch64)
        args=(-kernel "$out/vmlinux")
        ;;
    *) echo "unsupported guest: $arch" >&2; exit 2 ;;
esac

if [[ ${DETERMINISTIC:-0} == 1 ]]; then
    args+=(-icount shift=3,sleep=off)
    clock=icount
else
    clock=host
fi
serial_log="$out/serial-$clock.log"

boot_smoke() {
    local log=$1 status=0
    shift
    timeout "${TIMEOUT:-300}" "$emu" "${args[@]}" "$@" </dev/null >"$log" 2>&1 || status=$?
    cat "$log"
    printf 'Boot command exit status: %d\n' "$status" >&2
    [[ $status == 0 ]] || return "$status"
    # A timestamped printk can arrive between the PID 1 marker and its
    # newline. Accept that boundary while rejecting partial or longer tokens.
    local stamp='\[[[:blank:]]*[0-9]+\.[0-9]+\][[:blank:]]+'
    grep -aEq "^($stamp)?Linux version " "$log" &&
        grep -aEq "^AEMU_INIT_OK([[:space:]]*$|$stamp)" "$log" &&
        grep -aq 'reboot: Power down' "$log"
}

here=$(dirname "$(realpath "$0")")
source "$here/fixtures.sh"
fixture=$(boot_fixture)
if [[ $fixture != initrd && ( $# == 4 || ${DISK_TEST:-0} != 0 ||
      ${SERIAL_TEST:-0} == 1 || ${CHECKPOINT_TEST:-0} == 1 ) ]]; then
    echo "Run the $fixture guest separately from the basic tests" >&2
    exit 2
fi
initrd=${INITRD_FILE:-$out/$fixture.cpio}
if [[ $fixture == wormhole ]]; then
    log="$out/wormhole.log"
    operations=(PROBE SMC DMA MSI BRISC MVMUL)
    if [[ -n ${WORMHOLE_KERNEL_CACHE:-} ]]; then
        log="$out/tt-kernel.log"
        operations=(PROBE FIRMWARE ELTWISE MATMUL)
    fi
    boot_smoke "$log" -initrd "$initrd" -device wormhole-pci
    for operation in "${operations[@]}"; do
        grep -aq "^AEMU_WH_${operation}_OK[[:space:]]*$" "$log"
    done
    exit 0
fi
if [[ $fixture == kfd ]]; then
    probe=${KFD_PROBE:-kfd}
    case "$probe" in
        kfd) marker=KFD_GPU ;;
        drm) marker=DRM_VRAM ;;
        queue) marker=KFD_GEMM ;;
        rocr) marker=ROCR_GEMM ;;
        hip) marker=HIP_GEMM ;;
        rocminfo) marker=ROCMINFO ;;
        *) echo "Unknown KFD_PROBE: $probe" >&2; exit 2 ;;
    esac
    log="$out/$probe.log"
    boot_smoke "$log" -m 1536M -monitor none -initrd "$initrd" -device mi300x-pci \
        -append "console=$console,115200 earlycon=uart8250,io,0x3f8,115200 -- $probe"
    grep -aq "^AEMU_MI_${marker}_OK[[:space:]]*$" "$log"
    if [[ $probe == rocminfo ]]; then
        grep -aq 'Name: *gfx942' "$log"
    fi
    exit 0
fi
if [[ $fixture == b200 ]]; then
    log="$out/b200.log"
    boot_smoke "$log" -initrd "$initrd" -device b200-pci
    for operation in PCI VECTOR REDUCE HMMA F16_BF16 FP8 FP4; do
        grep -aq "^AEMU_B200_${operation}_OK[[:space:]]*$" "$log"
    done
    if [[ -n ${B200_CUDA_CUBIN:-} ]]; then
        grep -aq '^AEMU_B200_NVCC_OK[[:space:]]*$' "$log"
    fi
    exit 0
fi
if [[ $fixture == mi300x ]]; then
    log="$out/mi300x.log"
    boot_smoke "$log" -initrd "$initrd" -device mi300x-pci
    for operation in PCI PCI_LIFE HSACO GEMM MFMA; do
        grep -aq "^AEMU_MI_${operation}_OK[[:space:]]*$" "$log"
    done
    exit 0
fi
if [[ $fixture == nvme ]]; then
    exec python3 "$here/../nvme/check.py" "$out" "${TIMEOUT:-300}" "$console" \
        "$emu" "${args[@]}" -initrd "$initrd"
fi
if [[ $fixture == ethosu ]]; then
    boot_smoke "$out/ethosu.log" -initrd "$initrd" -device ethos-u65-mmio
    grep -aq '^AEMU_ETHOSU_DMA_OK[[:space:]]*$' "$out/ethosu.log"
    grep -aq '^AEMU_ETHOSU_CONV_OK[[:space:]]*$' "$out/ethosu.log"
    exit 0
fi
if [[ $fixture == virtio ]]; then
    rtc=(-device virtio-rtc-mmio)
    name=virtio
    if [[ ${VIRTIO_PCI_TEST:-0} == 1 ]]; then
        rtc=(-device virtio-rtc-pci)
        name=virtio-pci
        VIRTIO_TEST=1
    fi
    if [[ ${RTC_TEST:-0} == 1 ]] || grep -qx 'CONFIG_VIRTIO_RTC_CLASS=y' "$out/.config"; then
        if [[ ${DETERMINISTIC:-0} != 1 ]]; then
            rtc+=(-icount shift=3,sleep=off)
        fi
        rtc_log="$out/$name-rtc.log"
        boot_smoke "$rtc_log" -initrd "$initrd" "${rtc[@]}" -append "console=$console -- aemu-rtc"
        grep -aq '^AEMU_RTC_DATE=2025-01-01[[:space:]]*$' "$rtc_log"
    fi
    if [[ ${VIRTIO_TEST:-0} != 1 ]]; then
        exit 0
    fi
    if [[ ${VIRTIO_MULTI:-0} == 1 ]]; then
        name+=-multi
    fi
    exec python3 "$here/virtio-smoke.py" "$out/$name-$clock.log" "${TIMEOUT:-300}" "$console" \
        "$emu" "${args[@]}" -initrd "$initrd"
fi
if [[ $# == 3 && ( ${DISK_TEST:-0} == 1 || ${DISK_TEST:-0} == nvme ||
                   ${DISK_TEST:-0} == virtio-pci ) ]]; then
    tmp=$(mktemp -d "$out/.disk.XXXXXXXX")
    trap 'rm -rf -- "$tmp"' EXIT
    mkdir -p "$tmp/root/dev"
    (cd "$tmp/root" && cpio --quiet -id init) <"$initrd"
    test -x "$tmp/root/init"
    truncate -s 32M "$tmp/disk.raw"
    mke2fs -q -t ext2 -F -d "$tmp/root" "$tmp/disk.raw"
    case ${DISK_FORMAT:-raw} in
        raw) image="$tmp/disk.raw" ;;
        qcow2)
            image="$tmp/disk.qcow2"
            qemu-img convert -f raw -O qcow2 -c "$tmp/disk.raw" "$image"
            ;;
        *) echo "DISK_FORMAT must be raw or qcow2" >&2; exit 2 ;;
    esac
    dev=/dev/vda
    disk="file=${image//,/,,},format=${DISK_FORMAT:-raw}"
    case "$DISK_TEST" in
        nvme) dev=/dev/nvme0n1; model=nvme-pci ;;
        virtio-pci) model=virtio-blk-pci ;;
        1) model=virtio-blk-mmio ;;
    esac
    logs="$out/disk/$model/${DISK_FORMAT:-raw}/$clock"
    mkdir -p "$logs"
    opts=(-device "$model,$disk")
    trace=()
    if [[ $DISK_TEST != nvme ]]; then
        trace=(-d virtio_blk -D "$logs/virtio-blk.log")
    fi
    root_cmdline="console=$console root=$dev rootwait rootfstype=ext2 init=/init"
    before=$(sha256sum "$image")
    boot_smoke "$logs/snapshot.log" "${opts[0]}" "${opts[1]},snapshot=on" \
        -append "$root_cmdline rw -- aemu-disk-write aemu-disk-read"
    grep -q '^AEMU_DISK_PERSISTENCE_OK[[:space:]]*$' "$logs/snapshot.log"
    [[ $(sha256sum "$image") == "$before" ]]
    boot_smoke "$logs/write.log" "${opts[@]}" -append "$root_cmdline rw -- aemu-disk-write" "${trace[@]}"
    grep -q '^AEMU_DISK_WRITE_OK[[:space:]]*$' "$logs/write.log"
    if [[ $DISK_TEST != nvme ]]; then
        grep -q '^virtio-blk: completed' "$logs/virtio-blk.log"
        if [[ $DISK_TEST == 1 ]]; then
            grep -q '^virtio-blk-mmio: queue notify' "$logs/virtio-blk.log"
            grep -q '^virtio-blk-mmio: irq ack' "$logs/virtio-blk.log"
        fi
    fi
    boot_smoke "$logs/read.log" "${opts[@]}" -append "$root_cmdline ro -- aemu-disk-read"
    grep -q '^AEMU_DISK_PERSISTENCE_OK[[:space:]]*$' "$logs/read.log"
    if [[ ${DISK_FORMAT:-raw} == qcow2 ]]; then
        qemu-img check -f qcow2 "$image"
    fi
    chmod a-w "$image"
    before=$(sha256sum "$image")
    opts[1]+=",readonly=on"
    boot_smoke "$logs/readonly.log" "${opts[@]}" \
        -append "$root_cmdline ro -- aemu-disk-readonly $dev"
    grep -q '^AEMU_DISK_READONLY_OK[[:space:]]*$' "$logs/readonly.log"
    [[ $(sha256sum "$image") == "$before" ]]
    if grep -aFq 'warning: mounting unchecked fs' "$logs"/{read,readonly}.log; then
        echo "The guest left the root filesystem unclean" >&2
        exit 1
    fi
    exit 0
fi

if [[ -n ${INITRD_FILE:-} || -f $initrd ]]; then
    args+=(-initrd "$initrd")
fi

if [[ $# == 3 && ( ${SERIAL_TEST:-0} == 1 || ${CHECKPOINT_TEST:-0} == 1 ) ]]; then
    checkpoint=()
    if [[ ${CHECKPOINT_TEST:-0} == 1 ]]; then
        checkpoint=(--checkpoint)
        serial_log="$out/checkpoint-${serial_log##*/}"
    fi
    if [[ ${MONITOR_TEST:-0} == 1 ]]; then
        args+=(-monitor stdio)
    fi
    exec python3 "$here/serial-smoke.py" "$serial_log" "${TIMEOUT:-300}" \
        "${checkpoint[@]}" "$emu" "${args[@]}" -append "console=$console -- aemu-serial"
fi

if [[ $# == 4 ]]; then
    [[ $4 =~ ^[1-9][0-9]*$ ]] || { echo "expected a positive iteration count" >&2; exit 2; }
    exec python3 "$here/../../bench/system-coremark.py" "$4" "$out/coremark.log" \
        timeout "${TIMEOUT:-300}" "$emu" "${args[@]}" -append "console=$console -- $4"
fi
if [[ -v BOOT_APPEND ]]; then
    args+=(-append "$BOOT_APPEND")
fi
if [[ -v BOOT_APPEND_EXTRA ]]; then
    args+=(--append-extra "$BOOT_APPEND_EXTRA")
fi
log=${BOOT_LOG:-$out/boot.log}
boot_smoke "$log"
# Without a PnP description for COM1, the legacy 8250 IRQ probe sends
# a raw 0xff immediately before Linux reports the port.
if [[ $arch == i386 || $arch == x86_64 ]] && LC_ALL=C grep -aq $'\xff.*ttyS0' "$log"; then
    echo "Unexpected legacy IRQ probe on COM1" >&2
    exit 1
fi
