#ifndef AEMU_B200_H
#define AEMU_B200_H

#include "aemu/accelerator.h"
#include <stdint.h>

/* AEMU SM100 compute transport. BASE points to a QMD, a CUBIN launch
 * descriptor or an array of GPFIFO entries. COUNT is one for a single
 * launch, or the GPFIFO entry count.
 * GPU addresses are DMA addresses with a local aperture on b200-pci. */
enum {
    AEMU_B200_MODE = 0x100,
    AEMU_B200_LIMIT = 0x104, /* warp instructions and command processing */
    AEMU_B200_PC_LO = 0x108,
    AEMU_B200_PC_HI = 0x10c,
    AEMU_B200_WARP = 0x110,
    AEMU_B200_CTA_X = 0x114,
    AEMU_B200_CTA_Y = 0x118,
    AEMU_B200_CTA_Z = 0x11c,
    AEMU_B200_INSN = 0x120, /* four words of the last SASS instruction */
    AEMU_B200_DISPATCHES = 0x130,
    AEMU_B200_QMD = 0,
    AEMU_B200_GPFIFO = 1,
    AEMU_B200_CUBIN = 2,
    AEMU_B200_MODULE = 3,
    AEMU_B200_QMD_SIZE = 384,
    AEMU_B200_VRAM_SIZE = 16 << 20,
    AEMU_B200_MAX_SHARED = 228 << 10,
    AEMU_B200_DEFAULT_LIMIT = 1 << 24,
};

#define AEMU_B200_VRAM_BASE 0x8000000000ULL /* BAR2 on the PCI transport */

/* Software launch ABI. Little endian, no host pointers. Parameters are
 * prepacked as specified by the kernel's .nv.info metadata. */
typedef struct AemuB200Launch {
    uint64_t image, params;
    uint32_t image_bytes, param_bytes;
    uint32_t grid[3], block[3];
    uint32_t dynamic_shared;
    union {
        char name[76]; /* CUBIN, short name and no load-time fixups. */
        struct {
            /* MODULE uses the ELF text section index. Supply 256-byte aligned
             * GPU storage and initialize once, then retain it across kernels. */
            uint32_t section, storage_lo, storage_hi, storage_bytes, initialize;
        } module;
    };
} AemuB200Launch;

#endif
