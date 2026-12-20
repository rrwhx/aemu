#include "qemu/osdep.h"
#include "cpu.h"
#include "qemu/emu-utils.h"
#include "hw/core/boot.h"
#include "hw/core/boot-elf.h"
#include "hw/core/fdt-machine.h"
#include "hw/core/machine-boot.h"
#include "hw/char/serial.h"
#include "hw/intc/riscv-clint.h"
#include "hw/intc/riscv-plic.h"
#include "hw/intc/riscv-aplic.h"
#include "hw/intc/riscv-imsic.h"
#include "qemu/pread.h"
#include "qemu/units.h"

#include <elf.h>
#include <endian.h>
#include <libfdt.h>

#include "board-dtb.inc"

/* Instruction parcels require executable memory. Never sample device registers. */
const MachineClass machine_class = {
    .name = "spike",
    .default_cpu_type = "rva23u64",
    .default_cmdline = LINUX_CMDLINE("console=ttyS0 earlycon=sbi swiotlb=64"),
    .kernel_format = "OpenSBI fw_payload.elf, or Linux Image with -bios",
    .boot_example = "-bios fw_dynamic.bin -kernel Image",
    .clock = {.frequency = 10000000, .reference_divisor = 10},
};

/* The legacy ISA string joins extensions with underscores; the newer binding
 * stores each extension as a separate NUL-terminated string. */
static int append_isa_extension(void* fdt, int node, const char* suffix) {
    int status = fdt_appendprop(fdt, node, "riscv,isa", suffix, strlen(suffix));
    if (!status) {
        const char* name = suffix + (*suffix == '_');
        status = fdt_appendprop_string(fdt, node, "riscv,isa-extensions", name);
    }
    return status;
}

static int spike_fdt_cpu(void* fdt, const CPUState* cpu) {
    static const char letters[] = "imafdcbvh";
    const CPUArchState* env = cpu_env(cpu);
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    uint32_t misa = env->misa_ext;
    const struct {
        const char* name;
        bool publish;
    } extensions[] = {
#define FIXED(name, enabled, bit) {"_" #name, (enabled)},
#define OPTION FIXED
#include "isa-features.inc"
#undef OPTION
#undef FIXED
    };
    int node = fdt_path_offset(fdt, "/cpus/cpu@0");
    if (node < 0) {
        return node;
    }
    int status = fdt_setprop(fdt, node, "riscv,isa", "rv64", 4);
    if (!status) {
        status = fdt_setprop_string(fdt, node, "mmu-type",
                                    cfg->satp_mode.map & (1U << VM_1_10_SV57) ? "riscv,sv57" : "riscv,sv39");
    }
    if (!status) {
        status = fdt_setprop_u32(fdt, node, "riscv,pmpregions", cfg->pmp_regions);
    }
    if (!status) {
        status = fdt_setprop_string(fdt, node, "riscv,isa-base", "rv64i");
    }
    if (!status) {
        status = fdt_setprop(fdt, node, "riscv,isa-extensions", NULL, 0);
    }
    for (const char* letter = letters; !status && *letter; letter++) {
        if (misa & (1U << (*letter - 'a'))) {
            char name[] = {*letter, 0};
            status = append_isa_extension(fdt, node, name);
        }
    }
    for (size_t i = 0; !status && i < ARRAY_SIZE(extensions); i++) {
        if (extensions[i].publish) {
            status = append_isa_extension(fdt, node, extensions[i].name);
        }
    }
    if (!status) {
        status = fdt_appendprop(fdt, node, "riscv,isa", "", 1);
    }
    if (!status && cfg->ext_zicbom) {
        status = fdt_setprop_u32(fdt, node, "riscv,cbom-block-size", cfg->cbom_blocksize);
    }
    if (!status && cfg->ext_zicbop) {
        status = fdt_setprop_u32(fdt, node, "riscv,cbop-block-size", cfg->cbop_blocksize);
    }
    if (!status && cfg->ext_zicboz) {
        status = fdt_setprop_u32(fdt, node, "riscv,cboz-block-size", cfg->cboz_blocksize);
    }
    return status;
}

/* The PCI configuration uses one AIA interrupt domain per privilege
 * level. OpenSBI owns the M-level devices, Linux owns the S-level ones.
 * Keep the addresses identical in the firmware and in the live bus. */
static const IoResource aplic_m = {.base = 0x0c000000, .size = RISCV_APLIC_SIZE};
static const IoResource aplic_s = {.base = 0x0d000000, .size = RISCV_APLIC_SIZE};
static const IoResource imsic_m = {.base = 0x24000000, .size = RISCV_IMSIC_SIZE};
static const IoResource imsic_s = {.base = 0x28000000, .size = RISCV_IMSIC_SIZE};

static bool add_imsic(void* fdt, IoResource resource, uint32_t cpu_intc,
                      unsigned irq, uint32_t* phandle) {
    *phandle = 0;
    int node = boot_fdt_irqchip(fdt, fdt_path_offset(fdt, "/soc"), resource, "riscv,imsics",
                                0, phandle);
    fdt32_t output[] = {cpu_to_fdt32(cpu_intc), cpu_to_fdt32(irq)};
    return node >= 0 &&
           boot_fdt_check(fdt_setprop(fdt, node, "interrupts-extended", output, sizeof(output))) &&
           boot_fdt_check(fdt_setprop(fdt, node, "msi-controller", NULL, 0)) &&
           boot_fdt_check(fdt_setprop_u32(fdt, node, "riscv,num-ids", RISCV_IMSIC_IDS));
}

static bool add_aplic(void* fdt, IoResource resource, uint32_t phandle,
                      uint32_t msi, uint32_t child) {
    int node = boot_fdt_irqchip(fdt, fdt_path_offset(fdt, "/soc"), resource, "riscv,aplic",
                                2, &phandle);
    if (node < 0 ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "msi-parent", msi)) ||
        !boot_fdt_check(fdt_setprop_u32(fdt, node, "riscv,num-sources", RISCV_APLIC_SOURCES))) {
        return false;
    }
    if (child) {
        fdt32_t delegation[] = {
            cpu_to_fdt32(child),
            cpu_to_fdt32(1),
            cpu_to_fdt32(RISCV_APLIC_SOURCES),
        };
        return boot_fdt_check(fdt_setprop_u32(fdt, node, "riscv,children", child)) &&
               /* OpenSBI 1.3 and 1.3.1 (including Ubuntu 22.04) read the old spelling. */
               boot_fdt_check(fdt_setprop(fdt, node, "riscv,delegate", delegation,
                                          sizeof(delegation))) &&
               boot_fdt_check(fdt_setprop(fdt, node, "riscv,delegation", delegation,
                                          sizeof(delegation)));
    }
    return true;
}

static bool spike_aia_describe(void* fdt, uint32_t* intx, uint32_t* msi) {
    int plic = fdt_node_offset_by_compatible(fdt, -1, "riscv,plic0");
    int intc = fdt_node_offset_by_compatible(fdt, -1, "riscv,cpu-intc");
    if (!boot_fdt_check(plic) || !boot_fdt_check(intc)) {
        return false;
    }
    uint32_t cpu = fdt_get_phandle(fdt, intc);
    uint32_t supervisor = fdt_get_phandle(fdt, plic);
    uint32_t machine, msi_m, msi_s;
    /* Reuse the PLIC phandle for the S-mode APLIC. */
    if (!cpu || !supervisor ||
        !add_imsic(fdt, imsic_m, cpu, IRQ_M_EXT, &msi_m) ||
        !add_imsic(fdt, imsic_s, cpu, IRQ_S_EXT, &msi_s)) {
        return false;
    }
    plic = fdt_node_offset_by_phandle(fdt, supervisor);
    if (!boot_fdt_check(plic) || !boot_fdt_check(fdt_del_node(fdt, plic)) ||
        !boot_fdt_check(fdt_generate_phandle(fdt, &machine)) ||
        !add_aplic(fdt, aplic_m, machine, msi_m, supervisor) ||
        !add_aplic(fdt, aplic_s, supervisor, msi_s, 0)) {
        return false;
    }
    *intx = supervisor;
    *msi = msi_s;
    return boot_fdt_route_irqs(fdt, supervisor, supervisor);
}

const FdtBoard fdt_board = {
    .phys_bits = TARGET_PHYS_ADDR_SPACE_BITS,
    .pci = {
        .ecam = 0x30000000,
        .mmio = {0x50000000, 0x30000000},
        .irq_base = 10,
    },
    .describe_irqs = spike_aia_describe,
    .dtb = board_dtb,
    .configure_cpu = spike_fdt_cpu,
    .uart_compatible = "ns16550a",
    .register_uart = serial_register,
    .syscon_poweroff = true,
};

#define RAM_BASE UINT64_C(0x80000000)
#define LEGACY_FDT_ADDR UINT64_C(0x40000000)

/* OpenSBI FW_DYNAMIC v2 boot data. RV64 stores each field as a little-endian word. */
typedef struct OpenSbiBootInfo {
    uint64_t magic, version, next_addr, next_mode, options, boot_hart;
} OpenSbiBootInfo;

static bool spike_load_split_kernel(BootLayout* layout, CPURISCVState* env,
                                    const EmuOptions* opts, uint64_t info_addr, BootImage* image) {
    const MachineState* machine = layout->machine;
    BootLinuxImage kernel;
    if (!boot_linux_image_open(opts->kernel, BOOT_LINUX_RISCV, &kernel)) {
        return false;
    }
    if (kernel.flags & 1) {
        fprintf(stderr, "%s: expected a little-endian RISC-V Linux Image\n", opts->kernel);
        close(kernel.file.fd);
        return false;
    }

    uint64_t offset = kernel.offset;
    uint64_t limit = ROUND_DOWN(info_addr, SZ_4K);
    uint64_t available = limit - RAM_BASE;
    if (offset < SZ_2M || offset % SZ_2M || offset > available || kernel.span > available - offset) {
        fprintf(stderr, "%s: Linux Image does not fit at its aligned load offset\n", opts->kernel);
        close(kernel.file.fd);
        return false;
    }

    BootFile bios = boot_file_open(opts->bios);
    if (bios.fd < 0) {
        perror(opts->bios);
        close(kernel.file.fd);
        return false;
    }
    unsigned char magic[SELFMAG];
    if (bios.size < sizeof(magic) || bios.size > offset ||
        !pread_full(bios.fd, magic, sizeof(magic), 0) ||
        !memcmp(magic, ELFMAG, sizeof(magic))) {
        fprintf(stderr, "%s: expected an OpenSBI firmware binary that fits before Linux\n",
                opts->bios);
        close(bios.fd);
        close(kernel.file.fd);
        return false;
    }

    uint64_t kernel_addr = RAM_BASE + offset;
    BootRange code = {RAM_BASE, kernel_addr + kernel.span};
    if (!boot_layout_reserve(layout, code)) {
        fputs("OpenSBI and Linux Image overlap boot data\n", stderr);
        close(bios.fd);
        close(kernel.file.fd);
        return false;
    }
    if (!boot_file_load(bios, machine_ram_ptr(machine, RAM_BASE, bios.size))) {
        fprintf(stderr, "%s: failed to read firmware\n", opts->bios);
        close(kernel.file.fd);
        return false;
    }
    if (!boot_file_load(kernel.file, machine_ram_ptr(machine, kernel_addr, kernel.file.size))) {
        fprintf(stderr, "%s: failed to read kernel\n", opts->kernel);
        return false;
    }
    *image = (BootImage){.entry = RAM_BASE, .start = code.start, .end = code.end};

    OpenSbiBootInfo info = {
        .magic = htole64(0x4942534f),
        .version = htole64(2),
        .next_addr = htole64(kernel_addr),
        .next_mode = htole64(PRV_S),
    };
    env->gpr[12] = info_addr;
    memcpy(machine_ram_ptr(machine, info_addr, sizeof(info)), &info, sizeof(info));
    return true;
}

bool board_load_kernel(CPUState* cpu, const EmuOptions* opts, BootImage* image) {
    CPUArchState* env = cpu_env(cpu);
    MachineState* machine = env_cpu(env)->runtime.machine;
    uint64_t ram_end = RAM_BASE + machine->ram_size;
    BootLayout layout = {.machine = machine};
    BootRange fdt = {LEGACY_FDT_ADDR, LEGACY_FDT_ADDR + BOOT_FDT_SPACE};

    if (opts->bios) {
        if (opts->ram_size < SZ_2M + BOOT_FDT_SPACE + SZ_4K) {
            emu_option_error("OpenSBI, Linux and the device tree do not fit in RAM");
        }
        BootRange info;
        if (!boot_layout_place(&layout, (BootRange){RAM_BASE, ram_end},
                               BOOT_FDT_SPACE, BOOT_FDT_SPACE, true, &fdt) ||
            !boot_layout_place(&layout, (BootRange){RAM_BASE, fdt.start},
                               sizeof(OpenSbiBootInfo), sizeof(uint64_t), true, &info)) {
            fputs("OpenSBI boot data does not fit in RAM\n", stderr);
            return false;
        }
        if (!spike_load_split_kernel(&layout, env, opts, info.start, image)) {
            return false;
        }
    } else {
        GuestElfImage elf;
        if (!boot_layout_reserve(&layout, fdt) ||
            !boot_load_elf(&layout, opts->kernel, UINT64_MAX, &elf)) {
            return false;
        }
        *image = (BootImage){.entry = elf.entry, .start = elf.start, .end = elf.end};
    }

    void* dt = machine_ram_ptr(machine, fdt.start, BOOT_FDT_SPACE);
    BootRange window = {MAX(image->end, RAM_BASE), ram_end}, initrd;
    if (opts->initrd && !boot_load_initrd(&layout, opts->initrd, window, SZ_4K, true, &initrd)) {
        return false;
    }
    RISCV_CPU(cpu)->cfg.ext_smaia = opts->devices.pci_count != 0;
    RISCV_CPU(cpu)->cfg.ext_ssaia = opts->devices.pci_count != 0;
    if (!boot_fdt_build(dt, &fdt_board, machine, boot_cmdline(opts), &opts->devices,
                        opts->initrd ? &initrd : NULL, NULL)) {
        return false;
    }

    env->gpr[10] = 0;
    env->gpr[11] = fdt.start;
    return true;
}

bool board_map_ram(MachineState* machine, uint64_t size) {
    if (size > SIZE_MAX - SZ_2G) {
        errno = EOVERFLOW;
        return false;
    }
    /* Both boot paths use the same mappings so restore needs no boot inputs. */
    if (!machine_reserve_memory(machine, size + SZ_2G) ||
        !machine_map_ram_range(machine, LEGACY_FDT_ADDR, LEGACY_FDT_ADDR,
                               BOOT_FDT_SPACE, MEMORY_RAM_RESERVED) ||
        !machine_map_ram_range(machine, RAM_BASE, RAM_BASE, size, MEMORY_RAM)) {
        return false;
    }
    return true;
}

static bool spike_init_aia(MachineState* machine, IRQState* irq, PCIHostConfig* pci) {
    RiscvImsic* imsic = riscv_imsic_init(machine, imsic_m, imsic_s);
    if (!imsic || !riscv_aplic_init(machine, aplic_m, aplic_s, imsic_m, imsic_s,
                                    riscv_imsic_msi, imsic, irq)) {
        perror("register RISC-V AIA");
        return false;
    }
    pci->msi = riscv_imsic_msi;
    pci->opaque = imsic;
    return true;
}

static bool spike_init_plic(MachineState* machine, const void* dt, IRQState* irq) {
    CPUState* cpu = machine->cpu;
    IoResource plic;
    if (!boot_fdt_check(boot_fdt_mmio(dt, "riscv,plic0", 0, &plic))) {
        return false;
    }
    IRQState input = {.handler = riscv_cpu_set_irq, .opaque = cpu, .target = "cpu.irq"};
    input.n = IRQ_M_EXT;
    IRQState irq_m = machine_connect_irq(machine, "plic.m", input);
    input.n = IRQ_S_EXT;
    IRQState irq_s = machine_connect_irq(machine, "plic.s", input);
    PlicState* controller = riscv_plic_init(irq_m, irq_s);
    if (!controller) {
        perror("PLIC");
        return false;
    }
    IoBus* bus = &machine->io;
    if (!io_register_device(bus, IO_MMIO, plic, controller, &riscv_plic_io_ops)) {
        perror("register PLIC");
        return false;
    }
    *irq = (IRQState){.handler = riscv_plic_set_irq, .opaque = controller, .target = "plic"};
    return boot_fdt_check_mmio(bus, plic);
}

bool board_init_irq(MachineState* machine, const void* dt, unsigned uart_irq, IRQState* irq,
                    PCIHostConfig* pci) {
    IoResource clint;
    if (!boot_fdt_check(boot_fdt_mmio(dt, "riscv,clint0", 0, &clint))) {
        return false;
    }
    if (!(pci ? spike_init_aia(machine, irq, pci) : spike_init_plic(machine, dt, irq))) {
        return false;
    }
    irq->n = uart_irq;
    if (!riscv_clint_init(machine, clint)) {
        perror("register CLINT");
        return false;
    }
    return boot_fdt_check_mmio(&machine->io, clint);
}
