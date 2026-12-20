/* Direct Linux boot in protected mode or in identity-mapped long mode. */
#include "hw/core/boot-elf.h"
#include "hw/core/boot-file.h"
#include "hw/core/interp-machine.h"
#include "hw/core/machine-boot.h"
#include "qemu/bswap.h"
#include "qemu/pread.h"
#include "qemu/units.h"
#include "pc.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Keep the top GiB of the 32-bit address space available for MMIO. */
#define PC_LOW_RAM_LIMIT (3ULL * SZ_1G)
#define PC_HIGH_RAM_BASE SZ_4G
#ifdef TARGET_X86_64
#define PC_RAM_ADDR_BITS X86_PHYS_ADDR_BITS
#else
#define PC_RAM_ADDR_BITS 36 /* Physical RAM reachable by Linux's 32-bit PAE mode. */
#endif

/* Reserved by the boot loader below the conventional memory ceiling. */
enum {
    BOOT_PARAMS = 0x9000,
    CMDLINE = 0xa000,
    GDT = 0xb000,
    PML4 = 0xc000,
    PDPT = 0xd000,
    PD = 0xe000
};

/* Packed boot_params fields defined by the Linux x86 boot protocol. */
static void e820_entry(uint8_t* ram, unsigned index, uint64_t base, uint64_t size, uint32_t type) {
    unsigned p = BOOT_PARAMS + 0x2d0 + 20 * index;
    stn_le_p(ram + p, 8, base);
    stn_le_p(ram + p + 8, 8, size);
    stn_le_p(ram + p + 16, 4, type);
}

static void pc_build_e820(uint8_t* ram, const MachineState* machine) {
    const PhysicalAddressSpace* space = &machine->address_space;
    enum { E820_RAM = 1,
           E820_RESERVED = 2 };
    e820_entry(ram, 0, 0, 0x9f000, E820_RAM);
    e820_entry(ram, 1, 0x9f000, 0x61000, E820_RESERVED);
    e820_entry(ram, 2, SZ_1M, space->regions[0].size - SZ_1M, E820_RAM);
    unsigned entries = 3;
    if (machine->layout.pci_count) {
        e820_entry(ram, entries++, machine->layout.pci.ecam, PCI_ECAM_SIZE, E820_RESERVED);
    }
    for (unsigned i = 1; i < space->region_count; i++) {
        const MemoryRegion* region = &space->regions[i];
        e820_entry(ram, entries++, region->base, region->size,
                   region->kind == MEMORY_RAM ? E820_RAM : E820_RESERVED);
    }
    ram[BOOT_PARAMS + 0x1e8] = entries;
}

#ifdef TARGET_X86_64
/* Linux startup_64 expects paging on and identity mappings covering the
 * kernel, including its initial stack. The kernel installs its own CR3. */
static void setup_long_mode_paging(CPUState* cpu, uint8_t* ram, uint64_t low_ram_end) {
    CPUArchState* a = cpu_env(cpu);
    a->cr[4] = 1 << 5;      /* PAE */
    a->cr[0] |= 1ULL << 31; /* PG */
    a->cr[3] = PML4;
    stn_le_p(ram + PML4, 8, PDPT | 3);
    for (uint64_t base = 0; base < low_ram_end; base += SZ_1G) {
        uint64_t index = base >> 30;
        stn_le_p(ram + PDPT + 8 * index, 8, (PD + 4096 * index) | 3);
    }
    for (uint64_t base = 0; base < low_ram_end; base += SZ_2M) {
        stn_le_p(ram + PD + 8 * (base >> 21), 8, base | 0x83);
    }
}
#endif

bool board_map_ram(MachineState* machine, uint64_t size) {
    if (size < SZ_32M) {
        emu_option_error("the machine requires at least 32 MiB of RAM");
    }
    const uint64_t max_ram = (UINT64_C(1) << PC_RAM_ADDR_BITS) - PC_HIGH_RAM_BASE + PC_LOW_RAM_LIMIT;
    if (size > max_ram) {
        emu_option_error("PC supports up to %" PRIu64 " GiB of RAM", max_ram / SZ_1G);
    }
    if (size <= PC_LOW_RAM_LIMIT) {
        return machine_map_ram(machine, 0, size);
    }
    return machine_reserve_memory(machine, size) &&
           machine_map_ram_range(machine, 0, 0, PC_LOW_RAM_LIMIT, MEMORY_RAM) &&
           machine_map_ram_range(machine, PC_HIGH_RAM_BASE, PC_LOW_RAM_LIMIT,
                                 size - PC_LOW_RAM_LIMIT, MEMORY_RAM);
}

/* Linux x86 boot protocol, Documentation/arch/x86/boot.rst. Enter the
 * protected-mode payload directly. Its own decompressor handles the format
 * and relocation. Keep the entire initialization span clear of the initrd. */
static bool load_bzimage(BootLayout* layout, BootFile file, const uint8_t* header,
                         uint8_t* params, uint64_t limit, GuestElfImage* image) {
#ifdef TARGET_X86_64
    const unsigned entry_offset = 0x200;
#else
    const unsigned entry_offset = 0;
#endif
    unsigned header_end = 0x202 + header[0x201];
    unsigned setup = 512 * ((header[0x1f1] ? header[0x1f1] : 4) + 1);
    uint64_t bytes = (uint64_t)ldl_le_p(header + 0x1f4) * 16;
    uint64_t base = ldq_le_p(header + 0x258);
    uint32_t span = ldl_le_p(header + 0x260);
    uint32_t alignment = ldl_le_p(header + 0x230);

    if (lduw_le_p(header + 0x1fe) != 0xaa55 || lduw_le_p(header + 0x206) < 0x20c ||
        header_end < 0x264 || !(header[0x211] & 1) ||
        !!(header[0x236] & 1) != !!entry_offset ||
        setup > file.size || bytes <= entry_offset || bytes > file.size - setup ||
        bytes > span || !alignment || (alignment & (alignment - 1))) {
        fputs("invalid or incompatible x86 bzImage header or payload\n", stderr);
        return false;
    }
    if (base < SZ_1M || base > limit || span > limit - base || (base & (alignment - 1)) ||
        !boot_layout_reserve(layout, (BootRange){base, base + span})) {
        fputs("bzImage initialization area does not fit in low RAM\n", stderr);
        return false;
    }
    uint8_t* payload = machine_ram_ptr(layout->machine, base, span);
    if (!payload || !pread_full(file.fd, payload, bytes, setup)) {
        fputs("cannot load bzImage payload\n", stderr);
        return false;
    }
    memcpy(params + 0x1f1, header + 0x1f1, header_end - 0x1f1);
    stl_le_p(params + 0x214, base);
    *image = (GuestElfImage){.start = base, .end = base + span, .entry = base + entry_offset};
    return true;
}

static bool pc_load_kernel(BootLayout* layout, const char* path, uint8_t* params,
                           uint64_t limit, GuestElfImage* image) {
    BootFile file = boot_file_open(path);
    if (file.fd < 0) {
        perror(path);
        return false;
    }
    uint8_t header[1024];
    if (file.size >= sizeof(header) && pread_full(file.fd, header, sizeof(header), 0) &&
        !memcmp(header + 0x202, "HdrS", 4) && memcmp(header, "\177ELF", 4)) {
        bool ok = load_bzimage(layout, file, header, params, limit, image);
        close(file.fd);
        return ok;
    }
    close(file.fd);
    if (!boot_load_elf(layout, path, UINT64_MAX, image)) {
        return false;
    }
    stw_le_p(params + 0x1fe, 0xaa55);
    stl_le_p(params + 0x202, 0x53726448); /* HdrS */
    stw_le_p(params + 0x206, 0x20c);
    params[0x211] = 1; /* LOADED_HIGH */
    stl_le_p(params + 0x238, EMU_KERNEL_CMDLINE_SIZE - 1);
    return true;
}

static bool board_boot(MachineState* machine, const EmuOptions* opts) {
    CPUState* cpu = machine->cpu;
    CPUArchState* a = cpu_env(cpu);
    const char* cmdline = boot_cmdline(opts);
    interp_tlb_flush(cpu);
    const uint64_t low_ram_end = machine->address_space.regions[0].size;
    uint8_t* ram = machine_ram_ptr(machine, 0, SZ_1M);
    BootLayout layout = {.machine = machine};
    if (!ram || !boot_layout_reserve(&layout, (BootRange){0, SZ_1M})) {
        fputs("PC boot data does not fit in low RAM\n", stderr);
        return false;
    }
    GuestElfImage image;
    uint8_t* params = ram + BOOT_PARAMS;
    if (!pc_load_kernel(&layout, opts->kernel, params, low_ram_end, &image)) {
        return false;
    }
    if (image.end > low_ram_end || image.entry < SZ_1M || image.entry >= low_ram_end) {
        fputs("expected vmlinux and its physical startup entry point in low RAM\n", stderr);
        return false;
    }
    size_t len = strlen(cmdline) + 1;
    if (len - 1 > ldl_le_p(params + 0x238)) {
        fputs("kernel command line exceeds the x86 boot header limit\n", stderr);
        return false;
    }
    memcpy(ram + CMDLINE, cmdline, len);
    params[0x210] = 0xff;
    stl_le_p(params + 0x228, CMDLINE);
    pc_build_e820(ram, machine);
    if (opts->initrd) {
        uint32_t initrd_max = ldl_le_p(params + 0x22c);
        uint64_t end = low_ram_end;
        if (initrd_max && initrd_max < end) {
            end = (uint64_t)initrd_max + 1;
        }
        BootRange window = {image.end, end}, initrd;
        if (!boot_load_initrd(&layout, opts->initrd, window, 4096, true, &initrd)) {
            return false;
        }
        stn_le_p(ram + BOOT_PARAMS + 0x218, 4, initrd.start);
        stn_le_p(ram + BOOT_PARAMS + 0x21c, 4, initrd.end - initrd.start);
    }
    a->cr[0] = 0x31;
    a->pat = 0x0007040600070406ULL;
    a->gdt_base = GDT;
    a->gdt_limit = 31;
    x86_init_flat_segments(a, 16, 24);
#ifdef TARGET_X86_64
    setup_long_mode_paging(cpu, ram, low_ram_end);
#endif
    uint64_t code = 0x000f00000000ffffULL | ((uint64_t)a->seg[S_CS].attr << 40);
    uint64_t data = 0x000f00000000ffffULL | ((uint64_t)a->seg[S_DS].attr << 40);
    stn_le_p(ram + GDT + 16, 8, code);
    stn_le_p(ram + GDT + 24, 8, data);
    a->gpr[R_SI] = BOOT_PARAMS;
    cpu_env(cpu)->pc = image.entry;
    return true;
}

bool board_realize(MachineState* machine, const EmuOptions* opts) {
    const DeviceOptions* devices = &opts->devices;
    const PCILayout pci = {
        .ecam = PC_PCI_ECAM,
        .mmio = {PC_PCI_MMIO, PC_PCI_MMIO_SIZE},
        .irq_base = PC_PCI_GSI,
    };
    if (!platform_plan(machine, devices, pc_platform_mmio, ARRAY_SIZE(pc_platform_mmio),
                       pci, PC_RAM_ADDR_BITS)) {
        return false;
    }
    if (!opts->restore && (!board_boot(machine, opts) || !pc_acpi_init(machine, devices))) {
        return false;
    }
    return pc_init(machine->cpu, devices);
}
