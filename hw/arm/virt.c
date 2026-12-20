/* A single AArch64 PE at EL1 with an architected timer, GICv2 and PL011. */
#include "qemu/osdep.h"
#include "hw/core/interp-machine.h"
#include "hw/char/pl011.h"
#include "hw/core/boot.h"
#include "hw/core/fdt-machine.h"
#include "hw/core/machine-boot.h"
#include "hw/intc/arm-gicv2.h"
#include "timer.h"
#include <libfdt.h>
#include <inttypes.h>
#include <stdlib.h>
#include <unistd.h>
#include "board-dtb.inc"

#define RAM_BASE UINT64_C(0x40000000)

const MachineClass machine_class = {
    .name = "virt",
    .default_cpu_type = "neoverse-n2",
    .default_cmdline = LINUX_CMDLINE("console=ttyAMA0 earlycon"),
    .kernel_format = "uncompressed Linux Image",
    .boot_example = "-kernel Image",
    .clock = {.frequency = AARCH64_COUNTER_HZ, .reference_divisor = 1},
};

static int arm_virt_fdt_cpu(void* fdt, const CPUState* cpu) {
    int node = fdt_path_offset(fdt, "/cpus/cpu@0");
    const A64CPUInfo* info = cpu_env(cpu)->cfg.model;
    return node < 0 ? node : fdt_setprop_string(fdt, node, "compatible", info->dt_compatible);
}

static const IoResource msi_frame = {.base = 0x08020000, .size = 0x1000};

static bool describe_pci(void* fdt, uint32_t* intx, uint32_t* msi) {
    int gic = fdt_node_offset_by_compatible(fdt, -1, "arm,gic-400");
    if (!boot_fdt_check(gic) || !boot_fdt_check(fdt_generate_phandle(fdt, msi)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, gic, "#address-cells", 2)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, gic, "#size-cells", 2)) ||
        !boot_fdt_check(fdt_setprop(fdt, gic, "ranges", NULL, 0))) {
        return false;
    }
    *intx = fdt_get_phandle(fdt, gic);
    fdt64_t reg[] = {cpu_to_fdt64(msi_frame.base), cpu_to_fdt64(msi_frame.size)};
    char name[32];
    snprintf(name, sizeof(name), "v2m@%" PRIx64, msi_frame.base);
    int node = fdt_add_subnode(fdt, gic, name);
    return boot_fdt_check(node) &&
           boot_fdt_check(fdt_setprop_string(fdt, node, "compatible", "arm,gic-v2m-frame")) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "phandle", *msi)) &&
           boot_fdt_check(fdt_setprop(fdt, node, "msi-controller", NULL, 0)) &&
           boot_fdt_check(fdt_setprop(fdt, node, "reg", reg, sizeof(reg)));
}

const FdtBoard fdt_board = {
    .phys_bits = 40,
    .pci = {
        .ecam = 0x0f000000,
        .mmio = {0x10000000, 0x30000000},
        .irq_base = 36,
    },
    .describe_irqs = describe_pci,
    .dtb = board_dtb,
    .configure_cpu = arm_virt_fdt_cpu,
    .uart_compatible = "arm,pl011",
    .register_uart = pl011_register,
};

bool board_load_kernel(CPUState* cpu, const EmuOptions* opts, BootImage* boot) {
    const char* kernel = opts->kernel;
    MachineState* machine = cpu->runtime.machine;
    BootLinuxImage image;
    if (!boot_linux_image_open(kernel, BOOT_LINUX_AARCH64, &image)) {
        return false;
    }
    uint64_t offset = image.image_size ? image.offset : 0x80000;
    if (image.flags & 1) {
        fputs("big-endian AArch64 Image is unsupported\n", stderr);
        close(image.file.fd);
        return false;
    }
    if (offset > machine->ram_size || image.span > machine->ram_size - offset) {
        fputs("kernel does not fit in guest RAM\n", stderr);
        close(image.file.fd);
        return false;
    }
    BootLayout layout = {.machine = machine};
    BootRange kernel_range = {RAM_BASE + offset, RAM_BASE + offset + image.span}, fdt;
    BootRange window = {kernel_range.end, RAM_BASE + machine->ram_size}, initrd;
    if (!boot_layout_reserve(&layout, kernel_range) ||
        !boot_layout_place(&layout, window, BOOT_FDT_SPACE, BOOT_FDT_SPACE, true, &fdt)) {
        fputs("kernel and device tree do not fit in guest RAM\n", stderr);
        close(image.file.fd);
        return false;
    }
    if (!boot_file_load(image.file, machine_ram_ptr(machine, kernel_range.start, image.file.size))) {
        fprintf(stderr, "%s: failed to read kernel\n", kernel);
        return false;
    }
    void* dt = machine_ram_ptr(machine, fdt.start, BOOT_FDT_SPACE);
    if (opts->initrd && !boot_load_initrd(&layout, opts->initrd, window, 4096, false, &initrd)) {
        return false;
    }
    *boot = (BootImage){.entry = kernel_range.start, .start = kernel_range.start, .end = kernel_range.end};
    if (!boot_fdt_build(dt, &fdt_board, machine, boot_cmdline(opts), &opts->devices,
                        opts->initrd ? &initrd : NULL, NULL)) {
        return false;
    }
    cpu_env(cpu)->x[0] = fdt.start;
    return true;
}

bool board_map_ram(MachineState* machine, uint64_t size) {
    if (size < (32ULL << 20)) {
        emu_option_error("the machine requires at least 32 MiB of RAM");
    }
    if (size > (1ULL << fdt_board.phys_bits) - RAM_BASE || size > SIZE_MAX) {
        emu_option_error("RAM exceeds the %u-bit physical address space", fdt_board.phys_bits);
    }
    return machine_map_ram(machine, RAM_BASE, size);
}

static void arm_set_irq(void* opaque, int irq, int level) {
    CPUState* cpu = opaque;
    cpu->runtime.external_irq = level;
}

bool board_init_irq(MachineState* machine, const void* dt, unsigned uart_irq, IRQState* irq,
                    PCIHostConfig* pci) {
    IoResource dist, cpuif;
    if (!boot_fdt_check(boot_fdt_mmio(dt, "arm,gic-400", 0, &dist)) ||
        !boot_fdt_check(boot_fdt_mmio(dt, "arm,gic-400", 1, &cpuif))) {
        return false;
    }
    IoBus* bus = &machine->io;
    IRQState output = {.handler = arm_set_irq, .opaque = machine->cpu, .target = "cpu.irq"};
    GICv2State* gic = gicv2_init(bus, dist, cpuif, machine_connect_irq(machine, "gicv2", output),
                                 pci ? &msi_frame : NULL);
    if (!gic) {
        perror("GICv2");
        return false;
    }
    if (pci) {
        pci->msi = gicv2m_msi;
        pci->opaque = gic;
    }
    IRQState cntp = machine_connect_irq(machine, "cntp", gicv2_ppi(gic, 30));
    IRQState cntv = machine_connect_irq(machine, "cntv", gicv2_ppi(gic, 27));
    aarch64_connect_timers(machine->cpu, cntp, cntv);
    *irq = gicv2_spi(gic, uart_irq);
    return boot_fdt_check_mmio(bus, dist) && boot_fdt_check_mmio(bus, cpuif);
}
