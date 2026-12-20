#include "qemu/osdep.h"
#include "cpu.h"
#include "qemu/emu-utils.h"
#include "qemu/crc32.h"
#include "hw/loongarch/virt.h"
#include "hw/intc/loongarch-pch.h"
#include "hw/core/boot.h"
#include "hw/core/boot-file.h"
#include "hw/core/boot-elf.h"
#include "hw/core/fdt-machine.h"
#include "hw/core/machine-boot.h"
#include "hw/char/serial.h"

#include <endian.h>
#include <sys/mman.h>

static uint64_t virt_unassigned(uint64_t address, unsigned size, bool write) {
    fprintf(stderr, "failed MMIO %s at %#" PRIx64 "\n", write ? "write" : "read", address);
    return 0;
}

const MachineClass machine_class = {
    .name = "virt",
    .default_cpu_type = "la664",
    .default_cmdline = LINUX_CMDLINE("console=ttyS0 earlycon=uart8250,mmio,0x1fe001e0,115200 swiotlb=64"),
    .kernel_format = "LoongArch Linux vmlinux ELF",
    .boot_example = "-kernel vmlinux",
    .clock = {.frequency = LOONGARCH_COUNTER_HZ, .reference_divisor = 1},
    .mmio = {.unassigned = virt_unassigned},
};

#ifndef CONFIG_DIFF
#include <libfdt.h>
#include "board-dtb.inc"

#define EIO_COMPAT "loongson,ls2k2000-eiointc"
#define PIC_COMPAT "loongson,pch-pic-1.0"
#define MSI_COMPAT "loongson,pch-msi-1.0"

static int add_irq_controller(void* dt, const char* compatible, unsigned cells,
                              uint32_t base, uint32_t size, uint32_t parent, uint32_t* phandle) {
    IoResource resource = {.base = base, .size = size};
    int node = boot_fdt_irqchip(dt, 0, resource, compatible, cells, phandle);
    if (node < 0 || !boot_fdt_check(fdt_setprop_u32(dt, node, "interrupt-parent", parent))) {
        return -1;
    }
    return node;
}

static bool describe_pci_irq(void* dt, uint32_t* pic, uint32_t* msi) {
    int cpu = fdt_node_offset_by_compatible(dt, -1, "loongson,cpu-interrupt-controller");
    if (!boot_fdt_check(cpu)) {
        return false;
    }
    uint32_t parent = fdt_get_phandle(dt, cpu), eio = 0;
    int node = add_irq_controller(dt, EIO_COMPAT, 1, LA_EIO_BASE, LA_EIO_SIZE, parent, &eio);
    if (node < 0 || !boot_fdt_check(fdt_setprop_u32(dt, node, "interrupts", LA_HWI0))) {
        return false;
    }
    node = add_irq_controller(dt, PIC_COMPAT, 2, LA_PIC_BASE, LA_PIC_SIZE, eio, pic);
    if (node < 0 || !boot_fdt_check(fdt_setprop_u32(dt, node, "loongson,pic-base-vec", 0))) {
        return false;
    }
    node = add_irq_controller(dt, MSI_COMPAT, 1, LA_MSI_BASE, LA_MSI_SIZE, eio, msi);
    if (node < 0 ||
        !boot_fdt_check(fdt_setprop(dt, node, "msi-controller", NULL, 0)) ||
        !boot_fdt_check(fdt_setprop_u32(dt, node, "loongson,msi-base-vec", LA_PIC_LINES)) ||
        !boot_fdt_check(fdt_setprop_u32(dt, node, "loongson,msi-num-vecs",
                                        LA_EIO_VECTORS - LA_PIC_LINES))) {
        return false;
    }

    /* All eight HWI lines are occupied on a fully populated legacy board.
     * Keep UART and platform IRQ numbers but move them behind the PIC. */
    return boot_fdt_route_irqs(dt, parent, *pic);
}

static int loongarch_fdt_cpu(void* dt, const CPUState* cpu) {
    int node = fdt_path_offset(dt, "/cpus/cpu@0");
    char compatible[32];
    snprintf(compatible, sizeof(compatible), "loongson,%s", cpu->model_name);
    return node < 0 ? node : fdt_setprop_string(dt, node, "compatible", compatible);
}

const FdtBoard fdt_board = {
    .phys_bits = TARGET_PHYS_ADDR_SPACE_BITS,
    .pci = {
        .ecam = 0x30000000,
        .mmio = {0x40000000, 0x40000000},
        .irq_base = 16,
    },
    .describe_irqs = describe_pci_irq,
    .dtb = board_dtb,
    .configure_cpu = loongarch_fdt_cpu,
    .uart_compatible = "ns16550a",
    .register_uart = serial_register,
    .syscon_poweroff = true,
};

#define BOOT_DATA_SIZE (BOOT_FDT_SPACE + SZ_64K)

/* The Linux loongarch boot protocol uses a2 to pass the EFI system table.
 * Only the configuration table is needed to hand off the device tree. */
typedef struct EfiSystemTable {
    uint64_t signature;
    uint32_t revision, header_size, crc32, reserved;
    uint64_t fw_vendor;
    uint32_t fw_revision, padding;
    uint64_t console[6];
    uint64_t runtime_services, boot_services;
    uint64_t table_count, tables;
} EfiSystemTable;

typedef struct LoongArchBootData {
    EfiSystemTable system;
    struct {
        uint8_t guid[16];
        uint64_t address;
    } fdt;
    uint16_t vendor[5];
    char cmdline[EMU_KERNEL_CMDLINE_SIZE];
} LoongArchBootData;

_Static_assert(sizeof(EfiSystemTable) == 120, "EFI system table layout");
_Static_assert(sizeof(LoongArchBootData) <= SZ_64K, "LoongArch boot data area");

static uint32_t efi_crc32(const void* data, size_t size) {
    const uint8_t* bytes = data;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < size; i++) {
        crc = crc32_update_byte(crc, bytes[i], crc32_ieee);
    }
    return ~crc;
}

static bool loongarch_linux_boot(CPULoongArchState* env, const EmuOptions* opts, BootImage* image,
                                 BootLayout* layout) {
    const MachineState* machine = layout->machine;
    uint64_t low_size = machine->address_space.regions[0].size;
    BootRange handoff;
    if (!boot_layout_place(layout, (BootRange){0, low_size}, BOOT_DATA_SIZE, SZ_64K, true, &handoff)) {
        fputs("LoongArch boot tables do not fit in low RAM\n", stderr);
        return false;
    }

    uint64_t fdt_addr = handoff.start;
    uint64_t table_addr = fdt_addr + BOOT_FDT_SPACE;
    void* dt = machine_ram_ptr(machine, fdt_addr, BOOT_FDT_SPACE);
    LoongArchBootData* boot = (void*)machine_ram_ptr(machine, table_addr, sizeof(*boot));
    memset(boot, 0, sizeof(*boot));

    const char* cmdline = boot_cmdline(opts);
    int len;
    BootRange initrd = {0};
    if (opts->initrd) {
        BootRange window = {image->start < low_size ? image->end : 0, UINT64_MAX};
        if (!boot_load_initrd(layout, opts->initrd, window, SZ_64K, false, &initrd)) {
            return false;
        }
        /* Kernels with a built-in DTB also receive the initrd through a1. */
        len = snprintf(boot->cmdline, sizeof(boot->cmdline), "initrd=0x%" PRIx64 ",%" PRIu64 " %s",
                       initrd.start, initrd.end - initrd.start, cmdline);
    } else {
        len = snprintf(boot->cmdline, sizeof(boot->cmdline), "%s", cmdline);
    }
    emu_check_kernel_cmdline(len);

    const BootRange reserved = {table_addr, table_addr + sizeof(*boot)};
    if (!boot_fdt_build(dt, &fdt_board, machine, boot->cmdline, &opts->devices,
                        opts->initrd ? &initrd : NULL, &reserved)) {
        return false;
    }

    /* EFI DEVICE_TREE_GUID in the byte order used in configuration tables. */
    static const uint8_t fdt_guid[] = {
        0xd5,
        0x21,
        0xb6,
        0xb1,
        0x9c,
        0xf1,
        0xa5,
        0x41,
        0x83,
        0x0b,
        0xd9,
        0x15,
        0x2c,
        0x69,
        0xaa,
        0xe0,
    };
    memcpy(boot->fdt.guid, fdt_guid, sizeof(fdt_guid));
    boot->fdt.address = htole64(fdt_addr);
    for (size_t i = 0; i < 4; i++) {
        boot->vendor[i] = htole16("AEMU"[i]);
    }

    EfiSystemTable* system = &boot->system;
    system->signature = htole64(UINT64_C(0x5453595320494249));
    system->revision = htole32(2 << 16);
    system->header_size = htole32(sizeof(*system));
    system->fw_vendor = htole64(table_addr + offsetof(LoongArchBootData, vendor));
    system->table_count = htole64(1);
    system->tables = htole64(table_addr + offsetof(LoongArchBootData, fdt));
    system->crc32 = htole32(efi_crc32(system, sizeof(*system)));

    env->gpr[4] = 0;
    env->gpr[5] = table_addr + offsetof(LoongArchBootData, cmdline);
    env->gpr[6] = table_addr;
    return true;
}

#endif

bool board_map_ram(MachineState* machine, uint64_t size) {
    uint64_t low = MIN(size, (uint64_t)SZ_256M);
    if (size > SIZE_MAX - SZ_2G) {
        errno = EOVERFLOW;
        return false;
    }
    if (!machine_reserve_memory(machine, size + SZ_2G) ||
        !machine_map_ram_range(machine, 0, 0, low, MEMORY_RAM) ||
        (size > low && !machine_map_ram_range(machine, LOONGARCH_HIGH_RAM_BASE, LOONGARCH_HIGH_RAM_BASE,
                                              size - low, MEMORY_RAM)) ||
        !machine_map_ram_range(machine, 0x1c000000, 0x1c000000, SZ_32M, MEMORY_RAM_RESERVED)) {
        return false;
    }
    return true;
}

static IoResult debugcon_read(void* opaque, uint64_t addr, unsigned size, uint64_t* value) {
    *value = 'a';
    return IO_OK;
}

static IoResult debugcon_write(void* opaque, uint64_t addr, uint64_t value, unsigned size) {
    fputc((char)value, stderr);
    fflush(stdout);
    return IO_OK;
}

static const DeviceClass debugcon_io_ops = {
    .name = "debugcon",
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .read = debugcon_read,
        .write = debugcon_write,
        .widths = IO_WIDTH_ALL,
        .unaligned = true,
    },
};

bool loongarch_register_debugcon(IoBus* bus, uint64_t base) {
    IoResource debugcon = {.base = base, .size = 8};
    return io_register_device(bus, IO_MMIO, debugcon, NULL, &debugcon_io_ops);
}

#ifndef CONFIG_DIFF
bool board_load_kernel(CPUState* cpu, const EmuOptions* opts, BootImage* image) {
    CPUArchState* env = cpu_env(cpu);
    GuestElfImage elf;
    BootLayout layout = {.machine = cpu->runtime.machine};
    /* Linux vmlinux can encode a direct-mapped window address in p_paddr. */
    if (!boot_load_elf(&layout, opts->kernel, TARGET_PHYS_MASK, &elf)) {
        return false;
    }
    *image = (BootImage){.entry = elf.entry, .start = elf.start, .end = elf.end};
    return loongarch_linux_boot(env, opts, image, &layout);
}

bool board_init_irq(MachineState* machine, const void* dt, unsigned uart_irq, IRQState* irq,
                    PCIHostConfig* pci) {
    CPUState* cpu = machine->cpu;
    IoResource ports;
    if (!boot_fdt_check(boot_fdt_isa_io(dt, &ports))) {
        return false;
    }
    if (!io_register_port_window(&machine->io, ports)) {
        perror("register ISA ports");
        return false;
    }
    if (!loongarch_register_debugcon(&machine->io, 0x1fe002e0)) {
        perror("register debugcon");
        return false;
    }
    *irq = (IRQState){.handler = loongarch_cpu_set_irq, .opaque = cpu, .n = uart_irq, .target = "cpu.irq"};
    if (pci) {
        /* The I/O bus owns the controller and its three register windows. */
        machine->board = loongarch_pch_init(machine, *irq);
        if (!machine->board) {
            perror("register LoongArch PCH");
            return false;
        }
        pci->msi = loongarch_pch_msi;
        pci->opaque = machine->board;
        *irq = loongarch_pch_input(machine->board, uart_irq);
    }
    return true;
}
#endif
