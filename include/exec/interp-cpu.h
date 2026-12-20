#ifndef AEMU_INTERP_CPU_H
#define AEMU_INTERP_CPU_H

#include "exec/code-page.h"
#include "exec/mmu-access.h"
#include "exec/run-state.h"
#include "qemu/compiler.h"
#include <stddef.h>
#include <stdio.h>

typedef struct CPUArchState CPUArchState;

/* The execution mode is fixed per binary. Guest privilege can still change
 * on every instruction in a system emulator. */
#ifdef CONFIG_USER_ONLY
enum { INTERP_USER_ONLY = 1 };
#else
enum { INTERP_USER_ONLY = 0 };
#endif

/* Common parent of every concrete CPU. Architecture-specific registers,
 * configuration, interrupt wiring and decode storage live in the child. */
typedef struct QEMU_ALIGNED(16) CPUState {
    int cpu_index;
    /* Non-retiring synchronous exception, consumed at the run-loop boundary. */
    int exception_index;
    uint32_t exception_error;
    uint64_t exception_address;
    const char* model_name;
    InterpRuntime runtime;
} CPUState;

#define CPU(obj) ((CPUState*)(obj))

_Noreturn void cpu_loop_exit(CPUState* cpu);
void interp_cpu_deliver_exception(CPUState* cpu);
_Noreturn void cpu_fault(CPUState* cpu, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

#endif
