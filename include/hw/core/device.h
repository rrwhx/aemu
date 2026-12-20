#ifndef AEMU_HW_CORE_DEVICE_H
#define AEMU_HW_CORE_DEVICE_H

#include <stdbool.h>
#include <stdint.h>

/* The selectable model identifies both the device and its attachment. */
typedef enum DeviceBus {
    DEVICE_BUS_MMIO,
    DEVICE_BUS_PCI,
    DEVICE_BUS_COUNT,
} DeviceBus;

typedef enum DeviceKind {
    DEVICE_NONE,
#define VIRTIO(kind, ...) DEVICE_VIRTIO_##kind,
#define PCI_DISK(kind, ...) DEVICE_##kind,
#define ACCEL(kind, ...) DEVICE_##kind,
#include "hw/core/device-models.def"
#undef ACCEL
#undef PCI_DISK
#undef VIRTIO
    DEVICE_KIND_COUNT,
} DeviceKind;

typedef enum DeviceCategory {
    DEVICE_STORAGE,
    DEVICE_NETWORK,
    DEVICE_FILESYSTEM,
    DEVICE_MISC,
    DEVICE_ACCELERATOR,
    DEVICE_TEST,
    DEVICE_CATEGORY_COUNT,
} DeviceCategory;

typedef enum DeviceProperty {
    PROP_FILE,
    PROP_FORMAT,
    PROP_READONLY,
    PROP_SNAPSHOT,
    PROP_BACKING,
    PROP_PATH,
    PROP_MOUNT_TAG,
    PROP_BACKEND,
    PROP_FD,
    PROP_SERIAL,
    PROP_VRAM,
    PROP_HOSTFWD,
    PROP_HOST_LOOPBACK,
    PROP_PORT,
    PROP_GUEST_CID,
    PROP_COUNT
} DeviceProperty;

typedef struct AccelConfig {
    uint64_t vram_size; /* Zero selects the model default. */
} AccelConfig;

typedef struct DeviceInterface {
    const char *name, *description;
    /* An AEMU test interface points to its driver-facing counterpart. */
    const struct DeviceInterface* test_for;
} DeviceInterface;

typedef struct DeviceModel {
    DeviceCategory category;
    unsigned properties;
    DeviceInterface bus[DEVICE_BUS_COUNT];
    const char *compatible, *hid; /* MMIO device tree and ACPI identities */
} DeviceModel;

extern const DeviceModel device_models[DEVICE_KIND_COUNT];

static inline const char* device_name(DeviceKind kind, DeviceBus bus) {
    return device_models[kind].bus[bus].name;
}

static inline bool device_is_accelerator(DeviceKind kind) {
    return device_models[kind].category == DEVICE_ACCELERATOR;
}

#endif
