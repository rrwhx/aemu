#ifndef AEMU_MI300X_SMU_H
#define AEMU_MI300X_SMU_H

#include <stdint.h>

typedef struct MISMU {
    uint32_t message, argument, response, flags;
    uint32_t sw_int, sw_int_ctrl;
    uint64_t driver_addr, tools_addr;
    uint32_t features, samples, gfx_min, gfx_max, retired_pages;
    uint64_t gfx_acc, busy_acc;
    uint8_t fru[48];
    uint8_t eeprom[256 << 10]; /* RAS records survive controller resets. */
} MISMU;

#endif
