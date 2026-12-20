#ifndef AEMU_HW_ACCELERATOR_H
#define AEMU_HW_ACCELERATOR_H

#include "aemu/accelerator.h"
#include "hw/core/device.h"
#include "hw/core/device-timer.h"
#include "hw/core/dma.h"
#include "hw/core/irq.h"

typedef struct AccelDevice AccelDevice;

typedef struct AccelOps {
    size_t size;
    uint32_t bridge_id; /* Zero selects a completely native register map. */
    void (*reset)(AccelDevice* dev);
    void (*destroy)(AccelDevice* dev);
    uint32_t (*read)(AccelDevice* dev, unsigned reg);
    void (*write)(AccelDevice* dev, unsigned reg, uint32_t value);
    void (*start)(AccelDevice* dev);
    uint32_t (*run)(AccelDevice* dev);
} AccelOps;

typedef struct AccelCommand {
    uint64_t base, fault, steps;
    uint32_t count, completed, status, error, detail;
    bool irq_enabled;
} AccelCommand;

struct AccelDevice {
    MachineState* machine;
    const DMAAddressSpace* dma;
    const AccelOps* ops;
    IRQState irq;
    DeviceTimer timer;
    AccelCommand cmd;
};

extern const AccelOps b200_ops;
extern const AccelOps mi300x_ops;
extern const AccelOps wormhole_ops;
extern const AccelOps ethos_u65_ops;

#define GB100_DEFAULT_VRAM (UINT64_C(512) << 20)
#define GB100_MAX_VRAM (UINT64_C(256) << 30)

static inline bool gb100_valid_vram_size(uint64_t bytes) {
    return bytes >= GB100_DEFAULT_VRAM && bytes <= GB100_MAX_VRAM &&
           bytes <= SIZE_MAX && !(bytes & ((1u << 20) - 1));
}

struct PCIBus;
bool b200_pci_attach(struct PCIBus* bus, AccelConfig config);
bool gb100_pci_attach(struct PCIBus* bus, AccelConfig config);
bool mi300x_pci_attach(struct PCIBus* bus, AccelConfig config);
bool wormhole_pci_attach(struct PCIBus* bus, AccelConfig config);

bool accel_mmio_attach(MachineState* machine, IoResource resource, IRQState irq,
                       DeviceKind kind, const AccelOps* model);

void accel_init(AccelDevice* dev, const AccelOps* ops, MachineState* machine,
                const DMAAddressSpace* dma);
void accel_reset(AccelDevice* dev);
void accel_cleanup(AccelDevice* dev);
/* The caller drives work with accel_run, directly or through a timer. */
void accel_submit(AccelDevice* dev, uint64_t base, uint32_t count);

static inline uint32_t accel_irq_status(const AccelCommand* cmd) {
    return cmd->status & (AEMU_ACCEL_DONE | AEMU_ACCEL_FAULT);
}

static inline bool accel_irq_pending(const AccelCommand* cmd) {
    return cmd->irq_enabled && accel_irq_status(cmd);
}

uint32_t accel_command_read(const AccelCommand* cmd, unsigned id, unsigned reg);

/* Platform slots and PCI BARs expose the same little-endian registers. */
uint32_t accel_read(AccelDevice* dev, unsigned reg, unsigned size);
void accel_write(AccelDevice* dev, unsigned reg, uint32_t value, unsigned size);
uint32_t accel_run(void* opaque);
void accel_schedule(AccelDevice* dev, uint32_t delay);
void accel_fail(AccelDevice* dev, unsigned error, uint32_t detail, uint64_t address);
void accel_complete(AccelDevice* dev);

static inline uint8_t* accel_dma(AccelDevice* dev, uint64_t addr, uint64_t size,
                                 DMAAccess access) {
    return dma_map(dev->dma, addr, size, access);
}

#endif
