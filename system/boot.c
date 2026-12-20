#include "qemu/osdep.h"
#include "qemu/emu-utils.h"
#include "hw/char/console.h"
#include "hw/core/fdt-machine.h"
#include "hw/core/machine-boot.h"
#include "exec/interp-runtime.h"
#include "hw/core/boot.h"
#include "exec/interp-control.h"

#ifndef CONFIG_DIFF
typedef struct SysconPoweroff {
    MachineState* machine;
    FdtPoweroff config;
} SysconPoweroff;

static bool poweroff_accepts(void* opaque, uint64_t addr, unsigned size, bool write, uint64_t value) {
    return addr == 0;
}

static IoResult poweroff_ioport_write(void* opaque, uint64_t addr, uint64_t val, unsigned size) {
    SysconPoweroff* poweroff = opaque;
    if ((val & poweroff->config.mask) == poweroff->config.value) {
        interp_request_shutdown(poweroff->machine);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR, "invalid poweroff write: %#" PRIx64 "\n", val);
    }
    return IO_OK;
}

static IoResult poweroff_ioport_read(void* opaque, uint64_t addr, unsigned size, uint64_t* value) {
    *value = 0;
    return IO_OK;
}

static const DeviceClass poweroff_io_ops = {
    .name = "syscon-poweroff",
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .read = poweroff_ioport_read,
        .write = poweroff_ioport_write,
        .widths = IO_WIDTH_4,
        .accepts = poweroff_accepts,
    },
    .fini = free,
};

static bool register_poweroff(MachineState* machine, const void* dt) {
    FdtPoweroff config;
    if (!boot_fdt_check(boot_fdt_poweroff(dt, &config))) {
        return false;
    }
    SysconPoweroff* poweroff = malloc(sizeof(*poweroff));
    if (!poweroff) {
        perror("syscon poweroff");
        return false;
    }
    *poweroff = (SysconPoweroff){.machine = machine, .config = config};
    if (!io_register_device(&machine->io, IO_MMIO, config.resource, poweroff, &poweroff_io_ops)) {
        perror("register poweroff");
        return false;
    }
    return boot_fdt_check_mmio(&machine->io, config.resource);
}

static bool board_boot(MachineState* machine, const EmuOptions* opts, BootImage* image) {
    CPUState* cpu = machine->cpu;
    qemu_log_mask(CPU_LOG_PAGE, "pid:%ld, ram_size:%" PRIx64 " kernel_filename:%s\n",
                  (long)getpid(), machine->ram_size, opts->kernel);
    if (!board_load_kernel(cpu, opts, image)) {
        return false;
    }
    qemu_log_mask(CPU_LOG_PAGE, "kernel_addr: %" PRIx64 "-%" PRIx64 "\n",
                  image->start, image->end);
    return interp_write_reg(cpu, INTERP_REG_PC, image->entry);
}

bool board_realize(MachineState* machine, const EmuOptions* opts) {
    if (!boot_fdt_plan(machine, &fdt_board, &opts->devices)) {
        return false;
    }
    const void* dt = fdt_board.dtb;
    IoResource uart;
    IRQState irq;
    PCIHostConfig host = {0};
    IoBus* bus = &machine->io;
    if (!boot_fdt_check(boot_fdt_mmio(dt, fdt_board.uart_compatible, 0, &uart)) ||
        !board_init_irq(machine, dt, uart.irq, &irq, opts->devices.pci_count ? &host : NULL)) {
        return false;
    }
    DeviceState* console = fdt_board.register_uart(bus, IO_MMIO, uart, console_stdio);
    if (!io_connect_console(bus, console)) {
        perror("register UART");
        return false;
    }
    machine_connect_device_irq(machine, console, irq);
    if (!boot_fdt_check_mmio(bus, uart)) {
        return false;
    }
    if (fdt_board.syscon_poweroff && !register_poweroff(machine, dt)) {
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(host.intx); i++) {
        host.intx[i] = irq;
    }
    /* Validate the image before opening user-supplied disks and sockets. */
    BootImage image = {.start = UINT64_MAX};
    if (!opts->restore && !board_boot(machine, opts, &image)) {
        return false;
    }
    return platform_attach(machine, &opts->devices, irq, &host);
}
#endif
