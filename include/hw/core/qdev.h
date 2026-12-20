#ifndef AEMU_HW_CORE_QDEV_H
#define AEMU_HW_CORE_QDEV_H

#include "hw/core/address-space.h"
#include "hw/core/event-loop.h"
#include <stdio.h>

/* Zero is intentionally invalid so a new device cannot silently lose state. */
typedef enum IoCheckpointPolicy {
    IO_CHECKPOINT_STATELESS = 1,
    IO_CHECKPOINT_SAVED,
    IO_CHECKPOINT_BLOCKED,
} IoCheckpointPolicy;

enum { IO_CHECKPOINT_ID_SIZE = 32 };

typedef struct DeviceClass {
    const char* name;       /* Device type for stateless devices and transports. */
    MemoryRegionOps access; /* Default ops for a single-window device. */
    void (*reset_enter)(void* opaque);
    void (*reset)(void* opaque); /* Preserve wiring, mappings and host backends. */
    void (*reset_exit)(void* opaque);
    void (*fini)(void* opaque);
    void (*poll_prepare)(void* opaque, IoPoll* poll);
    void (*poll_dispatch)(void* opaque, const IoPoll* poll);
    size_t (*console_rx_capacity)(void* opaque);
    void (*console_rx)(void* opaque, const uint8_t* data, size_t count);
    /* A bridge can describe devices behind its fixed CPU windows. */
    const char* child_bus;
    void (*dump_children)(void* opaque, FILE* out, bool brief);
    IoCheckpointPolicy checkpoint_policy;
    const char* checkpoint_id;
    int (*checkpoint)(void* opaque, FILE* stream, bool save);
    void (*post_load)(void* opaque);
} DeviceClass;

typedef struct DeviceState {
    struct MachineState* machine;
    struct DeviceState *parent, *first_child, *last_child, *next, *prev;
    struct DeviceTimer* timers;
    DeferredWork work;
    bool realized, suspended;
    void* opaque;
    const DeviceClass* ops;
    const MemoryRegion* primary;
    const char* model;        /* Optional public device model name. */
    struct IRQState* irq_out; /* Single interrupt output wired by the board. */
} DeviceState;

static inline const char* io_device_name(const DeviceState* device) {
    if (device->model) {
        return device->model;
    }
    const DeviceClass* ops = device->ops;
    return ops->name ? ops->name : ops->checkpoint_id ? ops->checkpoint_id
                                                      : "device";
}

typedef enum DeviceResetPhase {
    RESET_ENTER,
    RESET_HOLD,
    RESET_EXIT,
} DeviceResetPhase;

void device_realize(DeviceState* dev, const DeviceClass* ops, void* opaque,
                    struct MachineState* machine, DeviceState* parent);
void device_reset_phase(DeviceState* dev, DeviceResetPhase phase);
void device_unrealize(DeviceState* dev);
void device_bind_timer(DeviceState* dev, struct DeviceTimer* timer);

#endif
