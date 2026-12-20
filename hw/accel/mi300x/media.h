#ifndef AEMU_MI300X_MEDIA_H
#define AEMU_MI300X_MEDIA_H

#include <stdint.h>

enum { MI_JPEG_RINGS = 8 };

typedef struct MIJpeg {
    uint64_t ib, fence;
    uint32_t external, reference, ib_size, ib_vmid, data;
} MIJpeg;

typedef struct MIMedia {
    uint32_t regs[0xe00]; /* VCN 4.0.3 segments, DWORD addresses 0x7800..0x85ff */
    MIJpeg jpeg[MI_JPEG_RINGS];
    uint64_t fw_addr;
    uint32_t fw_size;
    uint32_t session;
} MIMedia;

#endif
