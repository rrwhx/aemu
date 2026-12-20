#ifndef AEMU_IOPORT_H
#define AEMU_IOPORT_H

#include "hw/core/qdev.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum IoSpace {
    IO_MMIO,
    IO_PORT,
    IO_SPACE_COUNT,
} IoSpace;

/* Accept either half of a 64-bit device register independently. */
static inline void io_write_half(uint64_t* reg, bool high, uint32_t data) {
    unsigned shift = high ? 32 : 0;
    *reg = (*reg & ~(UINT64_C(0xffffffff) << shift)) | ((uint64_t)data << shift);
}

typedef struct DeviceRegistration {
    IoSpace space;
    IoResource resource;
    void* opaque;
    const DeviceClass* ops;
} DeviceRegistration;

typedef struct IoRegionConfig {
    IoSpace space;
    IoResource resource;
    const MemoryRegionOps* ops;
    bool primary;    /* Stable checkpoint key for a device with multiple windows. */
    uint64_t offset; /* Device address corresponding to resource.base. */
} IoRegionConfig;

/* The bus owns device lifetimes. Independent maps dispatch transactions
 * to those devices. Both tables have stable addresses until bus teardown. */
typedef struct IoAddressMap {
    MemoryRegion regions[32];
    unsigned count;
} IoAddressMap;

typedef struct IoBus {
    DeviceState devices[32];
    unsigned device_count;
    IoAddressMap maps[IO_SPACE_COUNT];
    const DeviceState* console;
    struct MachineState* machine;
} IoBus;

static inline unsigned io_region_count(const IoBus* bus) {
    return bus->maps[IO_MMIO].count + bus->maps[IO_PORT].count;
}

typedef struct IoBusMark {
    unsigned devices, mmio, ports;
    const DeviceState* console;
} IoBusMark;

IoBusMark io_bus_mark(const IoBus* bus);
void io_bus_rollback(IoBus* bus, IoBusMark mark);

/* Start with a zero-initialized bus. Destruction releases devices in
 * reverse registration order and leaves the bus ready for reuse. */
void io_bus_destroy(IoBus* bus);
/* Quiesce producers before the controllers they drive. Restore has its
 * own hook because saved controller state must survive IRQ reassertion. */
void io_bus_reset(IoBus* bus);
void io_bus_post_load(IoBus* bus);
/* The ops tables must outlive registration. Batch registration is atomic.
 * The caller retains ownership of the entire batch on failure. */
bool io_register_devices(IoBus* bus, const DeviceRegistration* devices, unsigned count);
/* ISA port accesses use all ones for absent devices and ignore writes. */
uint32_t io_port_read(IoBus* bus, unsigned port, unsigned size);
void io_port_write(IoBus* bus, unsigned port, uint32_t value, unsigned size);
bool io_register_port_window(IoBus* bus, IoResource resource);
/* A single registration consumes the device. Its fini callback runs once,
 * either on registration failure or when the bus is destroyed. */
DeviceState* io_register_device(IoBus* bus, IoSpace space, IoResource resource,
                                void* opaque, const DeviceClass* ops);
DeviceState* io_register_irq_device(IoBus* bus, IoSpace space, IoResource resource, void* opaque,
                                    const DeviceClass* ops, struct IRQState* output);
DeviceState* io_register_device_regions(IoBus* bus, void* opaque, const DeviceClass* ops,
                                        const IoRegionConfig* regions, unsigned count);
bool io_connect_console(IoBus* bus, DeviceState* device);

bool io_has_resource(const IoBus* bus, IoSpace space, IoResource resource);
bool io_can_read(const IoBus* bus, IoSpace space, uint64_t addr, unsigned size);
bool io_can_write(const IoBus* bus, IoSpace space, uint64_t addr, uint64_t value, unsigned size);
IoResult io_read(IoBus* bus, IoSpace space, uint64_t addr, unsigned size, uint64_t* value);
IoResult io_write(IoBus* bus, IoSpace space, uint64_t addr, uint64_t value, unsigned size);

#endif
