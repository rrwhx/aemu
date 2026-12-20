/* Public model names and guest-visible identities for optional devices. */
#include "hw/core/device.h"
#include <stddef.h>

#define KEY(p) (1u << PROP_##p)
#define DISK_KEYS (KEY(FILE) | KEY(FORMAT) | KEY(READONLY) | KEY(SNAPSHOT) | KEY(BACKING))
#define MMIO(ops, name, ...) [DEVICE_BUS_MMIO] = {name "-mmio", __VA_ARGS__}
#define PCI(ops, name, ...) [DEVICE_BUS_PCI] = {name "-pci", __VA_ARGS__}
#define TEST_FOR(kind, transport) .test_for = &device_models[DEVICE_##kind].bus[DEVICE_BUS_##transport]
#define VIRTIO(kind, group, type, desc, keys, create) [DEVICE_VIRTIO_##kind] = {                                                          \
                                                          .category = DEVICE_##group,                                                     \
                                                          .properties = keys,                                                             \
                                                          .bus = {MMIO(create, "virtio-" type, desc), PCI(create, "virtio-" type, desc)}, \
                                                          .compatible = "virtio,mmio",                                                    \
                                                          .hid = "LNRO0005",                                                              \
},
#define PCI_DISK(kind, type, desc, keys, attach) [DEVICE_##kind] = {                   \
                                                     .category = DEVICE_STORAGE,       \
                                                     .properties = keys,               \
                                                     .bus = {PCI(attach, type, desc)}, \
},
#define ACCEL(kind, keys, dt, acpi, ...) [DEVICE_##kind] = {                 \
                                             .category = DEVICE_ACCELERATOR, \
                                             .properties = keys,             \
                                             .compatible = dt,               \
                                             .hid = acpi,                    \
                                             .bus = {__VA_ARGS__},           \
},

const DeviceModel device_models[DEVICE_KIND_COUNT] = {
#include "hw/core/device-models.def"
};
