#ifndef AEMU_TARGET_REGISTERS_H
#define AEMU_TARGET_REGISTERS_H

#include "exec/interp-control.h"

/* A view lives for one synchronous debugger request. Vector storage is an
 * array of host uint64_t lanes. x87 keeps its top 16 bits separately. */
typedef struct InterpRegister {
    AemuRegInfo info;
    void* lanes;
    uint16_t* high;
    uint64_t scalar;
    unsigned number;
    void (*written)(CPUState* cpu, unsigned number);
} InterpRegister;

typedef struct InterpScalar {
    const char* name;
    uint64_t value;
    unsigned size; /* Zero selects the 64-bit default. */
} InterpScalar;

void interp_dump_fp_bank(CPUState* cpu, FILE* out, AemuRegGroup group, const char* prefix);
bool interp_reg_lanes(InterpRegister* reg, const char* prefix, unsigned index,
                      void* lanes, unsigned bytes);
bool interp_reg_scalar(InterpRegister* reg, unsigned index, const InterpScalar* regs,
                       unsigned count);
bool interp_target_reg(CPUState* cpu, AemuRegGroup group, unsigned index, InterpRegister* reg);
void interp_target_dump_id(CPUState* cpu, FILE* out);
#ifndef CONFIG_USER_ONLY
void interp_target_dump_irq(CPUState* cpu, FILE* out);
#endif

#endif
