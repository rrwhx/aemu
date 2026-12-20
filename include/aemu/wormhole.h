#ifndef AEMU_WORMHOLE_H
#define AEMU_WORMHOLE_H

/* Wormhole B0. COUNT is bytes, or clocks for STEP. READ writes to RAM. */
enum {
    AEMU_WH_OPERATION = 0x100,
    AEMU_WH_COORD = 0x104, /* physical NoC 0 coordinate x | (y << 6) */
    AEMU_WH_ADDRESS_LO = 0x108,
    AEMU_WH_ADDRESS_HI = 0x10c,
    AEMU_WH_CLOCK_LO = 0x110,
    AEMU_WH_CLOCK_HI = 0x114,
};

enum {
    AEMU_WH_TILE_READ = 1,
    AEMU_WH_TILE_WRITE,
    AEMU_WH_BAR_READ,
    AEMU_WH_BAR_WRITE,
    AEMU_WH_CONFIG_READ,
    AEMU_WH_CONFIG_WRITE,
    AEMU_WH_STEP,
};

/* The platform transport exposes these reset BAR addresses privately.
 * The native PCIe transport uses the same sizes at bus-assigned addresses. */
#define AEMU_WH_BAR0 0x100000000ull
#define AEMU_WH_BAR2 0xc0000000ull
#define AEMU_WH_BAR4 0x800000000ull
#define AEMU_WH_BAR0_SIZE (512u << 20)
#define AEMU_WH_BAR2_SIZE (1u << 20)
#define AEMU_WH_BAR4_SIZE (32u << 20)
#define AEMU_WH_MAX_BYTES (16u << 20)
#define AEMU_WH_PCI_CLASS 0x120000u
#define AEMU_WH_PCI_REVISION 1u

#endif
