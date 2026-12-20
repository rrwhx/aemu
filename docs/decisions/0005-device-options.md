# 5. Configure each device in one argument

**Context.** Each configured disk, directory export or network adapter has its own backend. Named backends required an ID lookup and a separate resolution step, even though each ID could serve only one device.

**Decision.** Use `-device MODEL,KEY=VALUE` for each instance. The suffix selects the attachment. For example, `virtio-blk-mmio` and `virtio-blk-pci` share disk properties. For accelerators, check the [device table](../../include/hw/core/device-models.def) for the exact guest interface. The [parser](../../util/device-options.c) validates the properties and builds a complete configuration immediately. Within each bus, command-line order determines device placement.

**Consequences.** The command line needs no backend registry. The [attachment code](../../hw/core/platform.c) still separates the guest device from its host resource. VirtIO and NVMe share the same [block layer](../../block/README.md). Give each writable disk its own file.

[Device options and examples](../../README.md#system-devices)
