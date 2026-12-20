/* Tenstorrent Wormhole B0 platform endpoint. */
#include "qemu/osdep.h"
#include "hw/core/ioport.h"
#include "hw/accel/accelerator.h"
#include "wormhole/chip.h"

typedef struct Wormhole {
    AccelDevice parent;
    WhEndpoint endpoint;
    WhRequest req;
} Wormhole;

static void reset(AccelDevice* dev) {
    Wormhole* s = (Wormhole*)dev;
    wh_endpoint_close(&s->endpoint);
    s->req = (WhRequest){0};
}

static uint32_t read_reg(AccelDevice* dev, unsigned reg) {
    Wormhole* s = (Wormhole*)dev;
    switch (reg) {
    case AEMU_WH_OPERATION:
        return s->req.operation;
    case AEMU_WH_COORD:
        return s->req.coord;
    case AEMU_WH_ADDRESS_LO:
        return s->req.address;
    case AEMU_WH_ADDRESS_HI:
        return s->req.address >> 32;
    case AEMU_WH_CLOCK_LO:
        return wh_clock(s->endpoint.chip);
    case AEMU_WH_CLOCK_HI:
        return wh_clock(s->endpoint.chip) >> 32;
    default:
        return 0;
    }
}

static void write_reg(AccelDevice* dev, unsigned reg, uint32_t value) {
    Wormhole* s = (Wormhole*)dev;
    switch (reg) {
    case AEMU_WH_OPERATION:
        s->req.operation = value;
        break;
    case AEMU_WH_COORD:
        s->req.coord = value;
        break;
    case AEMU_WH_ADDRESS_LO:
    case AEMU_WH_ADDRESS_HI:
        io_write_half(&s->req.address, reg == AEMU_WH_ADDRESS_HI, value);
        break;
    }
}

static void start(AccelDevice* dev) {
    Wormhole* s = (Wormhole*)dev;
    uint32_t size = dev->cmd.count;
    uint32_t op = s->req.operation;

    if (!size || !op || op > AEMU_WH_STEP ||
        (op != AEMU_WH_STEP && (size > AEMU_WH_MAX_BYTES ||
                                size - 1 > UINT64_MAX - s->req.address)) ||
        ((op == AEMU_WH_CONFIG_READ || op == AEMU_WH_CONFIG_WRITE) &&
         (size != 4 || s->req.address >= 4096 || (s->req.address & 3)))) {
        accel_fail(dev, AEMU_ACCEL_BAD_COMMAND, op, s->req.address);
    }
}

static uint32_t run(AccelDevice* dev) {
    Wormhole* s = (Wormhole*)dev;
    AccelCommand* cmd = &dev->cmd;
    uint32_t n = cmd->count - cmd->completed;
    uint8_t* data = NULL;

    if (s->req.operation == AEMU_WH_STEP) {
        n = MIN(n, WH_STEP_BATCH);
    } else {
        /* A read from the chip writes the result back to guest RAM. */
        unsigned op = s->req.operation;
        bool read = op == AEMU_WH_TILE_READ || op == AEMU_WH_BAR_READ || op == AEMU_WH_CONFIG_READ;
        data = accel_dma(dev, cmd->base, n, read ? DMA_WRITE : DMA_READ);
        if (!data) {
            accel_fail(dev, AEMU_ACCEL_DMA_ERROR, n, cmd->base);
            return 0;
        }
    }
    WhChip* chip = wh_endpoint_open(&s->endpoint, dev->dma, NULL, NULL);
    if (!chip) {
        accel_fail(dev, AEMU_ACCEL_NO_MEMORY, 0, 0);
        return 0;
    }
    uint64_t before = wh_clock(chip);
    WhError error = wh_transfer(chip, &s->req, data, n);
    if (s->req.operation == AEMU_WH_STEP) {
        cmd->steps += wh_clock(chip) - before;
        cmd->completed = cmd->steps;
    } else if (!error.code) {
        cmd->completed = n;
    }
    if (error.code) {
        accel_fail(dev, error.code, error.detail, error.address);
        return 0;
    }
    if (cmd->completed < cmd->count) {
        return n;
    }
    accel_complete(dev);
    return 0;
}

const AccelOps wormhole_ops = {
    .size = sizeof(Wormhole),
    .bridge_id = AEMU_WORMHOLE_ID,
    .reset = reset,
    .destroy = reset,
    .read = read_reg,
    .write = write_reg,
    .start = start,
    .run = run,
};
