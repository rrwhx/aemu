/* Accelerator lifecycle and the AEMU test command interface. */
#include "qemu/osdep.h"
#include "hw/core/ioport.h"
#include "hw/accel/accelerator.h"

static void update_irq(AccelDevice* dev) {
    qemu_set_irq(&dev->irq, accel_irq_pending(&dev->cmd));
}

void accel_schedule(AccelDevice* dev, uint32_t delay) {
    device_timer_schedule(&dev->timer, delay);
}

uint32_t accel_run(void* opaque) {
    AccelDevice* dev = opaque;
    return dev->ops->run(dev);
}

void accel_init(AccelDevice* dev, const AccelOps* ops, MachineState* machine,
                const DMAAddressSpace* dma) {
    *dev = (AccelDevice){.machine = machine, .dma = dma, .ops = ops};
}

void accel_reset(AccelDevice* dev) {
    device_timer_cancel(&dev->timer);
    dev->cmd = (AccelCommand){0};
    qemu_irq_lower(&dev->irq);
    dev->ops->reset(dev);
}

void accel_cleanup(AccelDevice* dev) {
    if (dev->ops->destroy) {
        dev->ops->destroy(dev);
    }
}

void accel_submit(AccelDevice* dev, uint64_t base, uint32_t count) {
    dev->cmd = (AccelCommand){
        .base = base,
        .count = count,
        .status = AEMU_ACCEL_BUSY,
        .irq_enabled = dev->cmd.irq_enabled,
    };
    update_irq(dev);
    dev->ops->start(dev);
}

void accel_fail(AccelDevice* dev, unsigned error, uint32_t detail, uint64_t address) {
    dev->cmd.status = AEMU_ACCEL_FAULT;
    dev->cmd.error = error;
    dev->cmd.detail = detail;
    dev->cmd.fault = address;
    update_irq(dev);
}

void accel_complete(AccelDevice* dev) {
    dev->cmd.status = AEMU_ACCEL_DONE;
    update_irq(dev);
}

/* The test bridge and the MI queue window expose the same diagnostics.
 * Only the bridge owns BASE and COUNT submission registers. */
uint32_t accel_command_read(const AccelCommand* cmd, unsigned id, unsigned reg) {
    switch (reg) {
    case AEMU_ACCEL_ID:
        return id;
    case AEMU_ACCEL_VERSION:
        return 1;
    case AEMU_ACCEL_STATUS:
        return cmd->status;
    case AEMU_ACCEL_IRQ_ENABLE:
        return cmd->irq_enabled;
    case AEMU_ACCEL_IRQ_STATUS:
        return accel_irq_status(cmd);
    case AEMU_ACCEL_ERROR:
        return cmd->error;
    case AEMU_ACCEL_DETAIL:
        return cmd->detail;
    case AEMU_ACCEL_COMPLETED:
        return cmd->completed;
    case AEMU_ACCEL_FAULT_LO:
        return cmd->fault;
    case AEMU_ACCEL_FAULT_HI:
        return cmd->fault >> 32;
    case AEMU_ACCEL_STEPS_LO:
        return cmd->steps;
    case AEMU_ACCEL_STEPS_HI:
        return cmd->steps >> 32;
    default:
        return 0;
    }
}

uint32_t accel_read(AccelDevice* dev, unsigned reg, unsigned size) {
    if (size != 4 || (reg & 3)) {
        return 0;
    }
    if (!dev->ops->bridge_id) {
        return dev->ops->read(dev, reg);
    }
    const AccelCommand* cmd = &dev->cmd;
    switch (reg) {
    case AEMU_ACCEL_BASE_LO:
        return cmd->base;
    case AEMU_ACCEL_BASE_HI:
        return cmd->base >> 32;
    case AEMU_ACCEL_COUNT:
        return cmd->count;
    default:
        return reg >= AEMU_ACCEL_MODEL ? dev->ops->read(dev, reg) : accel_command_read(cmd, dev->ops->bridge_id, reg);
    }
}

void accel_write(AccelDevice* dev, unsigned reg, uint32_t value, unsigned size) {
    if (size != 4 || (reg & 3)) {
        return;
    }
    if (!dev->ops->bridge_id) {
        dev->ops->write(dev, reg, value);
        return;
    }
    AccelCommand* cmd = &dev->cmd;
    if (reg == AEMU_ACCEL_IRQ_ENABLE) {
        cmd->irq_enabled = value & 1;
        update_irq(dev);
    } else if (reg == AEMU_ACCEL_CMD && (value & AEMU_ACCEL_RESET)) {
        accel_reset(dev);
    } else if (cmd->status != AEMU_ACCEL_BUSY) {
        switch (reg) {
        case AEMU_ACCEL_CMD:
            if (value & AEMU_ACCEL_START) {
                accel_submit(dev, cmd->base, cmd->count);
                if (cmd->status == AEMU_ACCEL_BUSY) {
                    accel_schedule(dev, 1);
                }
            } else if (value & AEMU_ACCEL_ACK) {
                cmd->status = 0;
                update_irq(dev);
            }
            break;
        case AEMU_ACCEL_BASE_LO:
        case AEMU_ACCEL_BASE_HI:
            io_write_half(&cmd->base, reg == AEMU_ACCEL_BASE_HI, value);
            break;
        case AEMU_ACCEL_COUNT:
            cmd->count = value;
            break;
        default:
            if (reg >= AEMU_ACCEL_MODEL) {
                dev->ops->write(dev, reg, value);
            }
        }
    }
}
