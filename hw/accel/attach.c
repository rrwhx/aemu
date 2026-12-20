/* Accelerator wiring. The two interfaces may use different protocols. */
#include "qemu/osdep.h"
#include "hw/accel/accelerator.h"
#include "hw/core/platform.h"

static void reset(void* opaque) {
    accel_reset(opaque);
}

static void destroy(void* opaque) {
    accel_cleanup(opaque);
    free(opaque);
}

static IoResult read_mmio(void* opaque, uint64_t reg, unsigned size, uint64_t* value) {
    *value = accel_read(opaque, reg, size);
    return IO_OK;
}

static IoResult write_mmio(void* opaque, uint64_t reg, uint64_t value, unsigned size) {
    accel_write(opaque, reg, value, size);
    return IO_OK;
}

bool accel_mmio_attach(MachineState* machine, IoResource resource, IRQState irq,
                       DeviceKind kind, const AccelOps* model) {
    static const DeviceClass ops = {
        .name = "accelerator",
        .access = {.read = read_mmio, .write = write_mmio, .widths = IO_WIDTH_4},
        .reset = reset,
        .fini = destroy,
        .checkpoint_policy = IO_CHECKPOINT_BLOCKED,
    };
    if (resource.size != PLATFORM_MMIO_SIZE || !irq.handler || !irq.target) {
        errno = EINVAL;
        return false;
    }
    if (machine->line_count == ARRAY_SIZE(machine->lines)) {
        errno = ENOSPC;
        return false;
    }
    AccelDevice* dev = calloc(1, model->size);
    if (!dev) {
        return false;
    }
    accel_init(dev, model, machine, &machine->platform_dma);
    MachineMark mark = machine_mark(machine);
    DeviceState* io = io_register_irq_device(machine_io_bus(machine), IO_MMIO, resource,
                                             dev, &ops, &dev->irq);
    if (!io) {
        return false;
    }
    io->model = device_name(kind, DEVICE_BUS_MMIO);
    machine_connect_device_irq(machine, io, irq);
    if (!device_timer_init(machine, &dev->timer, io->model, accel_run, dev, true)) {
        machine_rollback(machine, mark);
        return false;
    }
    device_bind_timer(io, &dev->timer);
    return true;
}
