#ifndef AEMU_ACCELERATOR_H
#define AEMU_ACCELERATOR_H

/* Guest ABI of the AEMU platform bridges. All MMIO registers are 32-bit
 * little-endian. Addresses are guest physical. Ethos-U65 uses its native
 * register map instead. */
enum {
    AEMU_ACCEL_ID = 0x00,
    AEMU_ACCEL_VERSION = 0x04,
    AEMU_ACCEL_STATUS = 0x08,
    AEMU_ACCEL_CMD = 0x0c,
    AEMU_ACCEL_IRQ_ENABLE = 0x10,
    AEMU_ACCEL_IRQ_STATUS = 0x14,
    AEMU_ACCEL_ERROR = 0x18,
    AEMU_ACCEL_DETAIL = 0x1c,
    AEMU_ACCEL_BASE_LO = 0x20,
    AEMU_ACCEL_BASE_HI = 0x24,
    AEMU_ACCEL_COUNT = 0x28,
    AEMU_ACCEL_COMPLETED = 0x2c,
    AEMU_ACCEL_FAULT_LO = 0x30,
    AEMU_ACCEL_FAULT_HI = 0x34,
    AEMU_ACCEL_STEPS_LO = 0x38,
    AEMU_ACCEL_STEPS_HI = 0x3c,
    AEMU_ACCEL_MODEL = 0x100,
};

enum {
    AEMU_ACCEL_START = 1,
    AEMU_ACCEL_ACK = 2,
    AEMU_ACCEL_RESET = 4,
};

enum {
    AEMU_ACCEL_BUSY = 1,
    AEMU_ACCEL_DONE = 2,
    AEMU_ACCEL_FAULT = 4,
};

enum {
    AEMU_ACCEL_OK,
    AEMU_ACCEL_BAD_COMMAND,
    AEMU_ACCEL_DMA_ERROR,
    AEMU_ACCEL_BAD_INSN,
    AEMU_ACCEL_LIMIT,
    AEMU_ACCEL_UNSUPPORTED,
    AEMU_ACCEL_NO_MEMORY,
    AEMU_ACCEL_DEVICE_ERROR,
};

#define AEMU_B200_ID 0xb2001234u /* AEMU compute interface */
#define AEMU_MI300X_ID 0x74a11002u
#define AEMU_WORMHOLE_ID 0x401e1e52u

#endif
