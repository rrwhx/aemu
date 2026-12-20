#ifndef AEMU_EXEC_GPR_H
#define AEMU_EXEC_GPR_H

#include "exec/plugin.h"

#include <stdint.h>

/* Targets resolve aliases and zero registers. Observe the whole slot
 * before operand extraction or after the architectural writeback. */
static inline uint64_t interp_gpr_read(const uint64_t* regs, unsigned reg) {
    uint64_t value = regs[reg];
    interp_plugin_gpr(reg, false, value);
    return value;
}

static inline void interp_gpr_write(uint64_t* regs, unsigned reg, uint64_t value) {
    regs[reg] = value;
    interp_plugin_gpr(reg, true, value);
}

#endif
