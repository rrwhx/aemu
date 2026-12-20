#include "hw/core/ioport.h"
#include <errno.h>
#include <string.h>

static bool valid_checkpoint_ops(const DeviceClass* ops) {
    switch (ops->checkpoint_policy) {
    case IO_CHECKPOINT_STATELESS:
    case IO_CHECKPOINT_BLOCKED:
        return !ops->checkpoint_id && !ops->checkpoint && !ops->post_load;
    case IO_CHECKPOINT_SAVED:
        return ops->checkpoint && ops->checkpoint_id && ops->checkpoint_id[0] &&
               strlen(ops->checkpoint_id) < IO_CHECKPOINT_ID_SIZE;
    default:
        return false;
    }
}

/* Staging adds only at the ends of the tables. Rollback keeps ownership
 * with the caller, including for a batch spanning both address spaces. */
IoBusMark io_bus_mark(const IoBus* bus) {
    return (IoBusMark){bus->device_count, bus->maps[IO_MMIO].count,
                       bus->maps[IO_PORT].count, bus->console};
}

static void rollback_bus(IoBus* bus, IoBusMark mark) {
    bus->device_count = mark.devices;
    bus->maps[IO_MMIO].count = mark.mmio;
    bus->maps[IO_PORT].count = mark.ports;
    bus->console = mark.console;
}

static MemoryRegion* map_region(IoBus* bus, DeviceState* device, IoRegionConfig region) {
    IoResource res = region.resource;
    if ((unsigned)region.space >= IO_SPACE_COUNT || !res.size || res.size > UINT64_MAX - res.base ||
        res.size > UINT64_MAX - region.offset ||
        !region.ops || !region.ops->widths || (region.ops->widths & ~IO_WIDTH_ALL)) {
        errno = EINVAL;
        return NULL;
    }
    IoAddressMap* map = &bus->maps[region.space];
    if (map->count == sizeof(map->regions) / sizeof(map->regions[0])) {
        errno = ENOSPC;
        return NULL;
    }
    if (memory_region_overlaps(map->regions, map->count, res.base, res.size)) {
        errno = EEXIST;
        return NULL;
    }
    map->regions[map->count] = (MemoryRegion){
        .base = res.base,
        .size = res.size,
        .offset = region.offset,
        .irq = res.irq,
        .kind = region.space == IO_PORT ? MEMORY_PORT : MEMORY_MMIO,
        .ops = region.ops,
        .device = device,
    };
    return &map->regions[map->count++];
}

static DeviceState* map_device(IoBus* bus, void* opaque, const DeviceClass* ops,
                               const IoRegionConfig* regions, unsigned count) {
    if (bus->device_count == sizeof(bus->devices) / sizeof(bus->devices[0])) {
        errno = ENOSPC;
        return NULL;
    }
    if (!count || !regions || !ops || !valid_checkpoint_ops(ops) ||
        (!!ops->child_bus != !!ops->dump_children) ||
        (!!ops->console_rx != !!ops->console_rx_capacity)) {
        errno = EINVAL;
        return NULL;
    }

    IoBusMark mark = io_bus_mark(bus);
    DeviceState* device = &bus->devices[bus->device_count];
    *device = (DeviceState){.opaque = opaque, .ops = ops};
    for (unsigned i = 0; i < count; i++) {
        MemoryRegion* region = map_region(bus, device, regions[i]);
        if (!region) {
            goto rollback;
        }
        if (count == 1 || regions[i].primary) {
            if (device->primary) {
                errno = EINVAL;
                goto rollback;
            }
            device->primary = region;
        }
    }
    if (ops->checkpoint_policy == IO_CHECKPOINT_SAVED && !device->primary) {
        errno = EINVAL;
        goto rollback;
    }
    device_realize(device, ops, opaque, bus->machine, NULL);
    bus->device_count++;
    return device;

rollback:
    rollback_bus(bus, mark);
    return NULL;
}

uint32_t io_port_read(IoBus* bus, unsigned port, unsigned size) {
    uint32_t mask = UINT32_MAX >> (32 - 8 * size);
    uint64_t value;
    return io_read(bus, IO_PORT, port, size, &value) == IO_OK ? value & mask : mask;
}

void io_port_write(IoBus* bus, unsigned port, uint32_t value, unsigned size) {
    io_write(bus, IO_PORT, port, value & (UINT32_MAX >> (32 - 8 * size)), size);
}

static IoResult port_window_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    *value = io_port_read(opaque, offset, size);
    return IO_OK;
}

static IoResult port_window_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    io_port_write(opaque, offset, value, size);
    return IO_OK;
}

bool io_register_port_window(IoBus* bus, IoResource resource) {
    static const DeviceClass ops = {
        .name = "isa-bridge",
        .checkpoint_policy = IO_CHECKPOINT_STATELESS,
        .access = {
            .read = port_window_read,
            .write = port_window_write,
            .widths = IO_WIDTH_1 | IO_WIDTH_2 | IO_WIDTH_4,
            .unaligned = true,
        },
    };
    return io_register_device(bus, IO_MMIO, resource, bus, &ops);
}

static void release_device(const DeviceClass* ops, void* opaque) {
    if (ops && ops->fini) {
        ops->fini(opaque);
    }
}

DeviceState* io_register_device_regions(IoBus* bus, void* opaque, const DeviceClass* ops,
                                        const IoRegionConfig* regions, unsigned count) {
    DeviceState* dev = map_device(bus, opaque, ops, regions, count);
    if (!dev) {
        int error = errno;
        release_device(ops, opaque);
        errno = error;
    }
    return dev;
}

static IoRegionConfig default_region(IoSpace space, IoResource resource, const DeviceClass* ops) {
    return (IoRegionConfig){
        .space = space,
        .resource = resource,
        .ops = ops ? &ops->access : NULL,
    };
}

DeviceState* io_register_device(IoBus* bus, IoSpace space, IoResource resource,
                                void* opaque, const DeviceClass* ops) {
    IoRegionConfig region = default_region(space, resource, ops);
    return io_register_device_regions(bus, opaque, ops, &region, 1);
}

DeviceState* io_register_irq_device(IoBus* bus, IoSpace space, IoResource resource, void* opaque,
                                    const DeviceClass* ops, struct IRQState* output) {
    DeviceState* dev = io_register_device(bus, space, resource, opaque, ops);
    if (dev) {
        dev->irq_out = output;
    }
    return dev;
}

bool io_register_devices(IoBus* bus, const DeviceRegistration* devices, unsigned count) {
    IoBusMark mark = io_bus_mark(bus);
    for (unsigned i = 0; i < count; i++) {
        const DeviceRegistration* dev = &devices[i];
        IoRegionConfig region = default_region(dev->space, dev->resource, dev->ops);
        if (!map_device(bus, dev->opaque, dev->ops, &region, 1)) {
            rollback_bus(bus, mark);
            return false;
        }
    }
    return true;
}

static bool io_resolve(const IoBus* bus, IoSpace space, uint64_t addr,
                       MemoryRegionSection* section) {
    if ((unsigned)space >= IO_SPACE_COUNT) {
        return false;
    }
    const IoAddressMap* map = &bus->maps[space];
    return memory_region_find(map->regions, map->count, addr, section);
}

bool io_connect_console(IoBus* bus, DeviceState* device) {
    if (!device) {
        return false;
    }
    if (!device->ops->console_rx) {
        errno = ENODEV;
        return false;
    }
    bus->console = device;
    return true;
}

bool io_has_resource(const IoBus* bus, IoSpace space, IoResource resource) {
    MemoryRegionSection s;
    return io_resolve(bus, space, resource.base, &s) && s.region->base == resource.base &&
           s.size == resource.size && s.region->irq == resource.irq;
}

static IoResult io_prepare(const IoBus* bus, IoSpace space, uint64_t addr, unsigned size,
                           bool write, uint64_t value, MemoryRegionSection* s) {
    if (!io_resolve(bus, space, addr, s)) {
        return IO_UNMAPPED;
    }
    const MemoryRegion* r = s->region;
    const MemoryRegionOps* ops = r->ops;
    if (!size || (size & (size - 1)) || !(ops->widths & size) || size > s->size ||
        (!ops->unaligned && ((addr - r->base) & (size - 1))) ||
        (write ? !ops->write : !ops->read) ||
        (ops->accepts && !ops->accepts(r->device->opaque, s->offset, size, write, value))) {
        return IO_ACCESS_ERROR;
    }
    return IO_OK;
}

bool io_can_read(const IoBus* bus, IoSpace space, uint64_t addr, unsigned size) {
    MemoryRegionSection s;
    return io_prepare(bus, space, addr, size, false, 0, &s) == IO_OK;
}

bool io_can_write(const IoBus* bus, IoSpace space, uint64_t addr, uint64_t value, unsigned size) {
    MemoryRegionSection s;
    return io_prepare(bus, space, addr, size, true, value, &s) == IO_OK;
}

IoResult io_read(IoBus* bus, IoSpace space, uint64_t addr, unsigned size, uint64_t* value) {
    MemoryRegionSection s;
    IoResult rc = io_prepare(bus, space, addr, size, false, 0, &s);
    return rc == IO_OK ? s.region->ops->read(s.region->device->opaque, s.offset, size, value) : rc;
}

IoResult io_write(IoBus* bus, IoSpace space, uint64_t addr, uint64_t value, unsigned size) {
    MemoryRegionSection s;
    IoResult rc = io_prepare(bus, space, addr, size, true, value, &s);
    return rc == IO_OK ? s.region->ops->write(s.region->device->opaque, s.offset, value, size) : rc;
}

/* Release resources only for successful registrations. An unsuccessful
 * io_register_devices batch retains ownership with the caller. */
void io_bus_rollback(IoBus* bus, IoBusMark mark) {
    unsigned count = bus->device_count;
    rollback_bus(bus, mark);
    while (count > mark.devices) {
        device_unrealize(&bus->devices[--count]);
    }
}

void io_bus_destroy(IoBus* bus) {
    io_bus_rollback(bus, (IoBusMark){0});
}
