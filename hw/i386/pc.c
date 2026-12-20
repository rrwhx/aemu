/* Single-CPU PC with legacy ISA devices and an optional PCIe host bridge. */
#include "qemu/osdep.h"
#include "hw/core/interp-machine.h"
#include "hw/core/machine-boot.h"
#include "exec/interp-runtime.h"
#include "hw/intc/apic.h"
#include "pc.h"
#include "hw/timer/i8254.h"
#include "hw/rtc/mc146818.h"
#include "hw/core/platform.h"
#include "hw/char/console.h"
#include "hw/char/serial.h"
#include "migration/checkpoint.h"
#include "hw/core/machine.h"

#include <stdlib.h>
#include <string.h>

#define TSC_PER_PIT_TICK 32

static uint64_t pc_unassigned(uint64_t address, unsigned size, bool write) {
    return UINT64_MAX >> (64 - 8 * size);
}

const MachineClass machine_class = {
    .name = "pc",
    .default_cpu_type = "Haswell",
    .default_cmdline = LINUX_CMDLINE("console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200"),
    .kernel_format = "Linux vmlinux ELF or bzImage (boot protocol 2.12+)",
    .boot_example = "-kernel vmlinux",
    .clock = {.frequency = I8254_HZ * TSC_PER_PIT_TICK, .reference_divisor = 1},
    .mmio = {.allow_fetch = true, .unassigned = pc_unassigned},
};

const IoResource pc_com1 = {.base = 0x3f8, .size = 8, .irq = 4, .clock_hz = 1843200};
const IoResource pc_platform_mmio[4] = {
    {.base = 0xfeb00000, .size = PLATFORM_MMIO_SIZE, .irq = 5},
    {.base = 0xfeb01000, .size = PLATFORM_MMIO_SIZE, .irq = 6},
    {.base = 0xfeb02000, .size = PLATFORM_MMIO_SIZE, .irq = 7},
    {.base = 0xfeb03000, .size = PLATFORM_MMIO_SIZE, .irq = 3},
};

typedef struct PC {
    CPUState* cpu;
    I8259State pic[2];
    LocalAPIC lapic;
    IOAPIC ioapic;
    I8254State pit;
    uint8_t speaker;
    MC146818State rtc;
    uint16_t pm_enable, pm_control;
    uint32_t pci_config;
} PC;

static const DeviceClass speaker_io_ops;
static const DeviceClass acpi_io_ops, pci_config_io_ops;
static bool pc_timer_can_wake(void* opaque);

/* ISA devices remain connected to the master PIC for early boot. The
 * I/O APIC observes the same pins, with the IRQ0 override from MADT. */
static void pc_isa_irq(void* opaque, int irq, int level) {
    PC* pc = opaque;
    i8259_set_irq(&pc->pic[0], irq, level);
    ioapic_set_irq(&pc->ioapic, irq ? irq : 2, level);
}

static bool pc_attach_devices(PC* pc, const DeviceOptions* opts, IRQState irq) {
    PCIHostConfig cfg = {
#ifdef TARGET_I386
        .prefer_low = true, /* Kernels without PAE can only reach low BARs. */
#endif
        .msi = apic_msi,
        .opaque = &pc->lapic,
        .legacy_config = true,
    };
    for (unsigned i = 0; i < ARRAY_SIZE(cfg.intx); i++) {
        cfg.intx[i] = (IRQState){
            .handler = ioapic_set_irq,
            .opaque = &pc->ioapic,
            .target = "ioapic",
        };
    }
    return platform_attach(pc->cpu->runtime.machine, opts, irq, &cfg);
}

bool pc_init(CPUState* cpu, const DeviceOptions* opts) {
    PC* pc = calloc(1, sizeof(*pc));
    if (!pc) {
        perror("PC");
        return false;
    }
    MachineState* machine = cpu->runtime.machine;
    machine->board = pc;
    machine->board_destroy = free;
    pc->cpu = cpu;
    IRQState intr = {.handler = x86_cpu_set_intr, .opaque = cpu, .target = "cpu.intr"};
    IRQState irq = {.handler = i8259_set_irq, .opaque = &pc->pic[0], .target = "i8259"};
    bool pci = opts->pci_count != 0;
    if (pci) {
        if (!apic_init(&pc->lapic, machine, machine_connect_irq(machine, "lapic", intr),
                       &pc->pic[0], &pc->ioapic)) {
            perror("register APICs");
            return false;
        }
        cpu_env(cpu)->apic = &pc->lapic;
        cpu_env(cpu)->apic_base = LAPIC_BASE | APIC_MSR_BSP | APIC_MSR_ENABLE;
        X86_CPU(cpu)->acknowledge_intr = apic_acknowledge;
        X86_CPU(cpu)->intr_controller = &pc->lapic;
        intr = (IRQState){.handler = apic_set_pic, .opaque = &pc->lapic, .target = "lapic.lint0"};
        irq = (IRQState){.handler = pc_isa_irq, .opaque = pc, .target = "isa"};
    } else {
        X86_CPU(cpu)->acknowledge_intr = i8259_acknowledge;
        X86_CPU(cpu)->intr_controller = &pc->pic[0];
    }
    i8259_init(&pc->pic[0], machine_connect_irq(machine, "i8259", intr));
    i8259_init(&pc->pic[1], (IRQState){0});
    i8254_init(&pc->pit, machine, TSC_PER_PIT_TICK,
               machine_connect_irq(machine, "i8254", irq), pc_timer_can_wake, pc);
    pc->rtc.machine = machine;
    /* The PIC consumes IRQs from devices registered after it. */
    const DeviceRegistration devices[] = {
        {IO_PORT, {.base = 0x20, .size = 2}, &pc->pic[0], &i8259_io_ops},
        {IO_PORT, {.base = 0xa0, .size = 2}, &pc->pic[1], &i8259_io_ops},
        {IO_PORT, {.base = 0x40, .size = 4, .irq = 0}, &pc->pit, &i8254_io_ops},
        {IO_PORT, {.base = 0x61, .size = 1}, pc, &speaker_io_ops},
        {IO_PORT, {.base = 0x70, .size = 2}, &pc->rtc, &mc146818_io_ops},
        {IO_PORT, {.base = PM_EVENT, .size = PM_TIMER - PM_EVENT + 4}, pc, &acpi_io_ops},
    };
    /* The PCIe host owns CF8/CFC when present. Keep the legacy latch and
     * its checkpoint identity on an ISA-only machine. */
    IoResource cf8 = {.base = 0xcf8, .size = 4};
    if (!io_register_devices(&machine->io, devices, ARRAY_SIZE(devices)) ||
        (!pci && !io_register_device(&machine->io, IO_PORT, cf8, pc, &pci_config_io_ops))) {
        perror("register PC port devices");
        return false;
    }

    DeviceState* uart = serial_register(&machine->io, IO_PORT, pc_com1, console_stdio);
    if (!io_connect_console(&machine->io, uart)) {
        perror("register COM1");
        return false;
    }
    serial_set_gate_out2(uart, true);
    machine_connect_device_irq(machine, uart, irq);
    return pc_attach_devices(pc, opts, irq);
}

static IoResult speaker_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const PC* pc = opaque;
    uint64_t now = i8254_ticks(&pc->pit);
    bool output = i8254_output(&pc->pit, 2, now);
    *value = pc->speaker | ((now >> 1) & 0x10) | (output << 5);
    return IO_OK;
}

static IoResult speaker_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    PC* pc = opaque;
    if (value & ~pc->speaker & 1) {
        i8254_trigger(&pc->pit, 2);
    }
    pc->speaker = value & 3;
    return IO_OK;
}

static bool acpi_io_accepts(void* opaque, uint64_t offset, unsigned size,
                            bool write, uint64_t value) {
    switch (offset + PM_EVENT) {
    case PM_EVENT:
    case PM_EVENT + 2:
    case PM_CONTROL:
        return true;
    case PM_TIMER:
        return !write;
    default:
        return false;
    }
}

static IoResult acpi_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const PC* pc = opaque;
    switch (offset + PM_EVENT) {
    case PM_EVENT:
        *value = 0;
        break;
    case PM_EVENT + 2:
        *value = pc->pm_enable;
        break;
    case PM_CONTROL:
        *value = pc->pm_control;
        break;
    case PM_TIMER:
        *value = ((machine_clock_read(pc->cpu->runtime.machine) * 3) / 32) & 0xffffff;
        break;
    default:
        return IO_ACCESS_ERROR;
    }
    return IO_OK;
}

static IoResult acpi_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    PC* pc = opaque;
    switch (offset + PM_EVENT) {
    case PM_EVENT:
        break;
    case PM_EVENT + 2:
        pc->pm_enable = value;
        break;
    case PM_CONTROL:
        pc->pm_control = value | 1;
        if ((value & 0x3c00) == (0x2000 | (5 << 10))) {
            interp_request_shutdown(pc->cpu->runtime.machine);
        }
        break;
    default:
        return IO_ACCESS_ERROR;
    }
    return IO_OK;
}

static bool pci_config_io_accepts(void* opaque, uint64_t offset, unsigned size,
                                  bool write, uint64_t value) {
    return offset == 0;
}

static IoResult pci_config_io_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    const PC* pc = opaque;
    *value = pc->pci_config;
    return IO_OK;
}

static IoResult pci_config_io_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    PC* pc = opaque;
    pc->pci_config = value;
    return IO_OK;
}

uint32_t x86_in(CPUState* cpu, unsigned port, unsigned size) {
    if (interp_is_core(cpu)) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_PORT, port);
    }
    return io_port_read(&cpu->runtime.machine->io, port, size);
}

void x86_out(CPUState* cpu, unsigned port, unsigned size, uint32_t value) {
    if (interp_is_core(cpu)) {
        interp_core_access_fault(cpu, AEMU_CORE_ADDRESS_PORT, port);
    }
    io_port_write(&cpu->runtime.machine->io, port, value, size);
}

static bool pc_timer_can_wake(void* opaque) {
    const PC* pc = opaque;
    return x86_cpu_accepts_intr(pc->cpu) &&
           (i8259_can_raise(&pc->pic[0], 0) ||
            (cpu_env(pc->cpu)->apic && ioapic_pin_enabled(&pc->ioapic, 2)));
}

uint64_t interp_mmio_fault(CPUState* cpu, uint64_t va, uint64_t pa, unsigned size,
                           MMUAccessType access) {
    return pc_unassigned(pa, size, access == MMU_DATA_STORE);
}

static int speaker_checkpoint(void* opaque, FILE* stream, bool save) {
    PC* pc = opaque;
    CKPT_FIELD(pc->speaker);
    return 0;
}

static int acpi_checkpoint(void* opaque, FILE* stream, bool save) {
    PC* pc = opaque;
    CKPT_FIELD(pc->pm_enable);
    CKPT_FIELD(pc->pm_control);
    return 0;
}

static int pci_config_checkpoint(void* opaque, FILE* stream, bool save) {
    PC* pc = opaque;
    CKPT_FIELD(pc->pci_config);
    return 0;
}

static void speaker_reset(void* opaque) {
    PC* pc = opaque;
    pc->speaker = 0;
}

static void acpi_reset(void* opaque) {
    PC* pc = opaque;
    pc->pm_enable = 0;
    pc->pm_control = 1; /* SCI_EN */
}

static void pci_config_reset(void* opaque) {
    PC* pc = opaque;
    pc->pci_config = 0;
}

static const DeviceClass speaker_io_ops = {
    .access = {
        .read = speaker_io_read,
        .write = speaker_io_write,
        .widths = IO_WIDTH_1,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = speaker_reset,
    .checkpoint_id = "pc-speaker",
    .checkpoint = speaker_checkpoint,
};
static const DeviceClass acpi_io_ops = {
    .access = {
        .read = acpi_io_read,
        .write = acpi_io_write,
        .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
        .unaligned = true,
        .accepts = acpi_io_accepts,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = acpi_reset,
    .checkpoint_id = "acpi-pm",
    .checkpoint = acpi_checkpoint,
};
static const DeviceClass pci_config_io_ops = {
    .access = {
        .read = pci_config_io_read,
        .write = pci_config_io_write,
        .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
        .accepts = pci_config_io_accepts,
    },
    .checkpoint_policy = IO_CHECKPOINT_SAVED,
    .reset = pci_config_reset,
    .checkpoint_id = "pci-config",
    .checkpoint = pci_config_checkpoint,
};
