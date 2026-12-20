# Core services also support flat cores and host-side device tests.
bus_sources := hw/core/ioport.c hw/core/qdev.c hw/core/event-loop.c hw/core/timer.c
core_hw_sources := hw/core/machine.c hw/core/address-space.c $(bus_sources)
pci_sources := hw/pci/pci.c hw/pci/config.c hw/pci/irq.c
nvme_sources := hw/nvme/ctrl.c hw/nvme/pci.c
block_sources := block/block.c block/raw.c block/qcow2.c
net_sources := hw/net/virtio-net.c net/packet.c net/slirp.c

include hw/accel/Makefile.inc

# System-wide devices. Boards add their own controllers in configs/targets/.
machine_sources := fpu/interp-float.c $(accelerator_sources) \
                   hw/core/boot-file.c hw/core/device-timer.c hw/core/dma.c \
                   hw/rtc/rtc.c migration/stream.c hw/block/virtio-blk.c $(block_sources) \
                   hw/char/console.c util/fifo8.c hw/core/device.c hw/core/platform.c \
                   $(pci_sources) $(nvme_sources) hw/virtio/virtio.c \
                   hw/virtio/virtio-mmio.c hw/virtio/virtio-pci.c \
                   hw/virtio/virtio-rng.c hw/virtio/virtio-rtc.c hw/virtio/virtio-stream.c \
                   $(net_sources) hw/virtio/virtio-9p.c fs/local-share.c

board_host_sources := hw/char/serial.c hw/core/boot.c hw/i386/acpi.c \
                      hw/intc/apic.c hw/intc/ioapic.c hw/intc/loongarch-pch.c \
                      hw/intc/riscv-aplic.c hw/intc/arm-gicv2.c hw/intc/i8259.c \
                      hw/timer/i8254.c hw/rtc/mc146818.c
