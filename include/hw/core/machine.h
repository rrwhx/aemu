#ifndef AEMU_MACHINE_H
#define AEMU_MACHINE_H

#include "hw/core/address-space.h"
#include "hw/core/clock.h"
#include "hw/core/dma.h"
#include "hw/core/ioport.h"
#include "hw/core/irq.h"

#include <stddef.h>

typedef struct CPUState CPUState;
typedef struct GuestTimer GuestTimer;

typedef enum MachineMode {
    MACHINE_MODE_SYSTEM,
    MACHINE_MODE_DIFF,
    MACHINE_MODE_COSIM,
    MACHINE_MODE_CORE,
} MachineMode;

/* An unassigned transaction can complete with a board-defined value.
 * Fetch permissions are independent of data access. */
typedef struct BoardMmioPolicy {
    bool allow_fetch;
    uint64_t (*unassigned)(uint64_t address, unsigned size, bool write);
} BoardMmioPolicy;

/* One board class per system binary. MachineState owns the live instance. */
typedef struct MachineClass {
    const char* name;
    const char* default_cpu_type;
    const char* default_cmdline;
    const char* kernel_format;
    const char* boot_example;
    GuestClock clock;
    BoardMmioPolicy mmio;
} MachineClass;

extern const MachineClass machine_class;

typedef struct PCIWindow {
    uint64_t base, size;
} PCIWindow;

enum { PLATFORM_MAX_DEVICES = 8 };

typedef struct PCILayout {
    uint32_t ecam;
    PCIWindow mmio, high_mmio;
    unsigned irq_base;
} PCILayout;

/* Resolved once per machine, shared by firmware and bus registration. */
typedef struct MachineLayout {
    IoResource slots[PLATFORM_MAX_DEVICES];
    unsigned slot_count;
    PCILayout pci;
    unsigned pci_count;
} MachineLayout;

typedef struct MachineState {
    const MachineClass* mc; /* NULL for a flat core without a board. */
    MachineMode mode;
    IcountConfig icount;
    MachineLayout layout;
    IoBus io;
    IRQLine lines[32];
    unsigned line_count;
    PhysicalAddressSpace address_space;
    DMAAddressSpace platform_dma; /* Fixed devices share the identity mapping. */
    uint64_t ram_size;            /* Guest RAM capacity, excluding holes in the mapping. */
    CPUState* cpu;                /* The machine owns its single attached CPU. */
    void (*cpu_destroy)(CPUState*);
    GuestClock clock;
    VirtualClock virtual_clock;
    uint64_t rtc_epoch_ns; /* UTC at virtual time zero. */
    GuestTimer* timers;    /* Registered timers in registration order. */
    GuestTimer* timers_tail;
    GuestTimer* active_timers; /* Armed timers ordered by deadline. */
    unsigned timer_count;
    EventLoop events;
    bool shutdown_requested;
    bool disk_write_failed;
    void* board;
    void (*board_destroy)(void*);
} MachineState;

static inline bool machine_is_core(const MachineState* machine) {
    return machine && machine->mode == MACHINE_MODE_CORE;
}

static inline bool machine_reference_clock(const MachineState* machine) {
    return machine->mode == MACHINE_MODE_CORE || machine->mode == MACHINE_MODE_COSIM;
}

static inline bool machine_uses_icount(const MachineState* machine) {
    return machine && (machine_reference_clock(machine) || machine->icount.enabled);
}

/* Standalone devices may also be attached to a zero-initialized machine
 * without a board. Bind the bus before publishing its first device. */
static inline IoBus* machine_io_bus(MachineState* machine) {
    machine->io.machine = machine;
    return &machine->io;
}

/* Select the board timebase for a zero-initialized system or reference machine. */
static inline void machine_init(MachineState* machine, MachineMode mode) {
    machine->mode = mode;
    machine_io_bus(machine);
    machine->mc = mode == MACHINE_MODE_CORE ? NULL : &machine_class;
    machine->clock = machine_class.clock;
}

/* Flat RAM uses one mapping. Sparse boards reserve a span, then add regions. */
bool machine_map_ram(MachineState* machine, uint64_t base, size_t size);
bool machine_reserve_memory(MachineState* machine, size_t size);
bool machine_map_ram_range(MachineState* machine, uint64_t base, size_t offset,
                           size_t size, MemoryRegionKind kind);
/* Load an immutable guest mapping into a reserved host span. A shorter image
 * is zero-filled to the end of the region. */
bool machine_map_rom(MachineState* machine, uint64_t base, size_t offset,
                     size_t size, const void* image, size_t image_size);
/* Discard private anonymous backing so the region reads as zero on demand. */
int machine_discard_region(MachineState* machine, const MemoryRegion* region);
static inline uint8_t* machine_memory_ptr(const MachineState* machine, uint64_t addr,
                                          uint64_t size, bool write) {
    return address_space_ptr(&machine->address_space, addr, size, write);
}
static inline uint8_t* machine_ram_ptr(const MachineState* machine, uint64_t addr, uint64_t size) {
    return machine_memory_ptr(machine, addr, size, true);
}
bool machine_validate_address_space(const MachineState* machine);

/* Machine construction appends resources. A failed stage can unwind to
 * its mark without disturbing previously realized devices. */
typedef struct MachineMark {
    IoBusMark io;
    unsigned lines, timers;
} MachineMark;

MachineMark machine_mark(const MachineState* machine);
void machine_rollback(MachineState* machine, MachineMark mark);
void machine_attach_cpu(MachineState* machine, CPUState* cpu, void (*destroy)(CPUState*));
void machine_release_cpu(MachineState* machine);
IRQState machine_connect_irq(MachineState* machine, const char* source, IRQState sink);
void machine_connect_device_irq(MachineState* machine, DeviceState* device, IRQState sink);
bool machine_rtc_init(MachineState* machine, RtcBase base);
uint64_t machine_rtc_read_ns(const MachineState* machine);
void machine_update_timers(MachineState* machine, uint64_t now);
void machine_run_events(MachineState* machine, uint64_t now);
uint64_t machine_timer_deadline(const MachineState* machine, uint64_t now, bool idle);
/* Reset the attached devices independently of guest CPU and memory state. */
void machine_reset_devices(MachineState* machine);
void machine_devices_loaded(MachineState* machine);
/* Release every device before returning the final I/O status. */
bool machine_destroy(MachineState* machine);

#endif
