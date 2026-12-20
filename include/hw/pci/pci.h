#ifndef AEMU_HW_PCI_H
#define AEMU_HW_PCI_H

#include "hw/core/device-timer.h"
#include "hw/core/device.h"
#include "hw/core/dma.h"
#include "hw/core/machine.h"

typedef struct PCIBus PCIBus;
typedef struct PCIDevice PCIDevice;
typedef struct PCIState PCIState;

typedef struct PCIHostConfig {
    uint64_t ecam;
    PCIWindow mmio;      /* General memory window. */
    PCIWindow high_mmio; /* Optional 64-bit prefetchable window. */
    bool prefer_low;     /* Keep devices reachable before a guest enables PAE. */
    IRQState intx[4];
    void (*msi)(void* opaque, uint64_t address, uint32_t data);
    void* opaque;
    bool legacy_config;
} PCIHostConfig;

typedef struct PCIDeviceOps {
    DeviceKind kind;
    const char* name;        /* Fallback for the host bridge and generic functions. */
    unsigned express_offset; /* Zero selects the first available location. */
    bool atomic_requester;   /* Can issue AtomicOps to system RAM. */
    unsigned unaligned_bars; /* Bit per byte-addressable data BAR. */
    void (*reset)(PCIDevice*);
    void (*destroy)(PCIDevice*);
    uint64_t (*read)(PCIDevice*, unsigned bar, uint64_t offset, unsigned size);
    void (*write)(PCIDevice*, unsigned bar, uint64_t offset, uint64_t value, unsigned size);
    /* Before a config read or after the writable bits of a config write. */
    void (*config_access)(PCIDevice*, unsigned offset, unsigned size, bool write);
    void (*dma_changed)(PCIDevice*); /* Effective bus mastering changed. */
    void (*irq_changed)(PCIDevice*);
    void (*poll_prepare)(PCIDevice*, IoPoll*);
    void (*poll_dispatch)(PCIDevice*, const IoPoll*);
} PCIDeviceOps;

/* Embedded first in each function. The bus owns the allocation and config
 * space. A function sets up its initial configuration before the first reset. */
struct PCIDevice {
    DeviceState parent_obj;
    PCIBus* bus;
    const PCIDeviceOps* ops;
    PCIState* state;
    DMAAddressSpace dma;
    uint8_t devfn;
    uint8_t config[4096];
};

enum {
    PCI_BAR_COUNT = 6,
    PCI_BAR_64 = 4,
    PCI_BAR_PREFETCH = 8,
    PCI_ECAM_SIZE = 1 << 20,
    PCI_MAX_FUNCTIONS = 31,
};

/* The board and its firmware must describe the same high window. */
PCIWindow pci_high_mmio_window(const MachineState* machine, unsigned phys_bits, uint64_t requested);

/* The machine takes ownership at registration. Populate the bus, assign
 * initial BAR addresses, then reset through the normal device lifecycle. */
PCIBus* pci_host_new(MachineState* machine, const PCIHostConfig* cfg);
bool pci_assign_bars(PCIBus* bus);
PCIDevice* pci_device_new(PCIBus* bus, size_t size, const PCIDeviceOps* ops,
                          uint16_t vendor, uint16_t device, uint32_t class_code, uint8_t revision);
/* Finish one function before allocating the next. A failed setup releases
 * all acquired resources without consuming a slot. */
bool pci_device_finish(PCIDevice* dev, bool success);
bool pci_register_bar(PCIDevice* dev, unsigned bar, uint64_t size, unsigned flags);
/* One size mask per BAR, bit n means 2^n MiB. Supply zero for fixed
 * BARs. The reset size must be included in each nonzero mask. */
bool pci_add_rebar(PCIDevice* dev, const uint32_t sizes[PCI_BAR_COUNT]);
uint64_t pci_bar_size(const PCIDevice* dev, unsigned bar);
/* The endpoint owns the read-only image for its lifetime. Its size must
 * be a power of two of at least 2 KiB. The ROM starts disabled. */
bool pci_register_rom(PCIDevice* dev, const uint8_t* data, uint32_t size);
/* Device-local serial on this single root bus, independent of BARs. */
static inline uint64_t pci_device_serial(const PCIDevice* dev) {
    return UINT64_C(0x41454d5500000000) | dev->devfn;
}

/* Mark writable configuration bytes before pci_assign_bars saves their initial values. */
void pci_config_writable(PCIDevice* dev, unsigned offset, unsigned size);
/* Length includes the header. Both lists allocate dword-aligned entries
 * and return a byte offset, or zero on failure. */
unsigned pci_add_capability(PCIDevice* dev, uint8_t id, unsigned length);
unsigned pci_add_ext_capability(PCIDevice* dev, uint16_t id, unsigned version, unsigned length);
bool pci_in_d0(const PCIDevice* dev);
bool pci_atomic_enabled(const PCIDevice* dev);
/* Resolve a peer window on the same root bus. */
PCIDevice* pci_peer_bar(PCIDevice* requester, uint64_t address, unsigned bar, uint64_t offset);
/* Attach work to the function's power and reset lifecycle. */
bool pci_timer_init(PCIDevice* dev, DeviceTimer* timer, DeviceWork* run,
                    void* opaque, bool host_fp);
bool pci_add_msi(PCIDevice* dev);
bool pci_add_msix(PCIDevice* dev, unsigned vectors, unsigned bar,
                  uint32_t table_offset, uint32_t pba_offset);
bool pci_msix_enabled(PCIDevice* dev);
bool pci_msix_configured(PCIDevice* dev, unsigned vector);
bool pci_msi_enabled(PCIDevice* dev);
bool pci_dma_msi(PCIDevice* dev, uint64_t address, uint32_t data);
void pci_notify(PCIDevice* dev, unsigned vector);
void pci_msix_clear_pending(PCIDevice* dev);
void pci_set_irq(PCIDevice* dev, bool level);
/* Each assertion sends a message or raises the shared INTx line. */
IRQState pci_irq(PCIDevice* dev, unsigned vector);

/* A 64-bit device register exposed as two adjacent little-endian dwords.
 * The callbacks may have different device pointer types. */
#define PCI_REG_READ64(read32, opaque, reg)                     \
    ({                                                          \
        uint64_t pci_reg_ = (reg);                              \
        (uint64_t)(read32)((opaque), pci_reg_) |                \
            ((uint64_t)(read32)((opaque), pci_reg_ + 4) << 32); \
    })

#define PCI_REG_WRITE64(write32, opaque, reg, value)                     \
    do {                                                                 \
        uint64_t pci_reg_ = (reg), pci_value_ = (value);                 \
        (write32)((opaque), pci_reg_, (uint32_t)pci_value_);             \
        (write32)((opaque), pci_reg_ + 4, (uint32_t)(pci_value_ >> 32)); \
    } while (0)

/* The PCIe 128-bit request encoding is specific to Compare-and-Swap. */
static inline bool pci_atomic_supported(DMAAtomicOp op, unsigned bytes) {
    return dma_atomic_supported(op, bytes) && (bytes != 16 || op == DMA_CAS);
}

/* Reserve one naturally aligned host RAM target for dma_atomic_update.
 * The caller commits within the same device callback. */
uint8_t* pci_dma_atomic_map(PCIDevice* dev, uint64_t addr, unsigned bytes, DMAAtomicOp op);

static inline uint8_t* pci_dma_map(PCIDevice* dev, uint64_t addr, uint64_t size,
                                   DMAAccess access) {
    return dma_map(&dev->dma, addr, size, access);
}

#endif
