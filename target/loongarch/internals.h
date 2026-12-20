/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QEMU LoongArch CPU -- internal functions and types
 *
 * Copyright (c) 2021 Loongson Technology Corporation Limited
 */

#ifndef LOONGARCH_INTERNALS_H
#define LOONGARCH_INTERNALS_H

#include "hw/core/machine.h"

static inline MachineMode loongarch_machine_mode(CPULoongArchState *env)
{
    const MachineState *machine = env_cpu(env)->runtime.machine;
    if (machine) {
        return machine->mode;
    }
    return MACHINE_MODE_SYSTEM;
}

#define FCMP_LT   0b0001  /* fp0 < fp1 */
#define FCMP_EQ   0b0010  /* fp0 = fp1 */
#define FCMP_UN   0b0100  /* unordered */
#define FCMP_GT   0b1000  /* fp0 > fp1 */

#define TARGET_PHYS_MASK MAKE_64BIT_MASK(0, TARGET_PHYS_ADDR_SPACE_BITS)
#define TARGET_VIRT_MASK MAKE_64BIT_MASK(0, TARGET_VIRT_ADDR_SPACE_BITS)

/* Global bit used for lddir/ldpte */
#define LOONGARCH_PAGE_HUGE_SHIFT   6
/* Global bit for huge page */
#define LOONGARCH_HGLOBAL_SHIFT     12

void loongarch_translate_init(void);


void do_raise_exception(CPULoongArchState *env,
                        uint32_t exception,
                        uintptr_t pc);

const char *loongarch_exception_name(int32_t exception);

int ieee_ex_to_loongarch(int xcpt);
void restore_fp_status(CPULoongArchState *env);

enum {
    TLBRET_MATCH = 0,
    TLBRET_BADADDR = 1,
    TLBRET_NOMATCH = 2,
    TLBRET_INVALID = 3,
    TLBRET_DIRTY = 4,
    TLBRET_RI = 5,
    TLBRET_XI = 6,
    TLBRET_PE = 7,
    TLBRET_PTW_SET_D = 8,
    TLBRET_PTW_FAULT = 9,
};

#ifndef CONFIG_USER_ONLY
static inline uint8_t *loongarch_pte_ptr(CPULoongArchState *env, hwaddr address, bool write)
{
    return machine_memory_ptr(env_cpu(env)->runtime.machine, address & TARGET_PHYS_MASK,
                              sizeof(uint64_t), write);
}

bool loongarch_register_debugcon(IoBus *bus, uint64_t base);
void loongarch_dump_exceptions(CPUState *cpu, FILE *out);
uint64_t loongarch_timer_remaining(CPULoongArchState *env);
void loongarch_timer_update(CPULoongArchState *env, uint64_t now);

/* Report the inaccessible page-table address on a memory fault. */
bool loongarch_lddir(CPULoongArchState *env, uint64_t *base, unsigned level,
                     bool hardware_walk, hwaddr *address);
int loongarch_ldpte(CPULoongArchState *env, uint64_t base, bool odd, hwaddr *address);
/* Select a slot from the refill state, or return -1 for invalid page sizes. */
int loongarch_tlbfill_index(CPULoongArchState *env);
bool loongarch_write_tlb_entry(CPULoongArchState *env, int index);
#endif

bool check_ps(CPULoongArchState *env, uint8_t ps);

bool loongarch_tlb_search(CPULoongArchState *env, target_ulong vaddr,
                          int *index);

void restore_fp_status(CPULoongArchState *env);



#endif
