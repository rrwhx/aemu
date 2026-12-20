# 4. Run functional accelerators on the CPU thread

**Context.** AEMU should run real guest software without requiring a host
accelerator. Driver submissions can include substantial work while the CPU
and other devices still need service.

**Decision.** Execute bounded work on the emulator thread. Reuse compute
engines across direct transports and driver-facing devices. Model registers,
DMA, interrupts and the required firmware protocols at their observable
boundaries. Keep vendor SDKs and binaries in optional tests.

**Consequences.** A driver can exercise submission and recovery while host
timing, occupancy and hardware races remain outside the model. Check driver
initialization, actual GPU work and the numerical or application result
separately. For example, an unmodified program can complete via CPU fallback.

[Accelerator models](../../hw/accel/README.md) · [GB100 limitations](../../hw/accel/b200/README.md#nvidia-driver-interface)
