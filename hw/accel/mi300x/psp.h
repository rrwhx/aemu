#ifndef AEMU_MI300X_PSP_H
#define AEMU_MI300X_PSP_H

#include <stdint.h>

typedef struct MIPSP {
    uint32_t boot, source, components, sos_version, heartbeat;
    uint32_t control, wptr, rptr, base_lo, base_hi, size;
    uint64_t ring, tmr;
    uint32_t ring_bytes, tmr_bytes, used, xcp_ctl;
} MIPSP;

#endif
