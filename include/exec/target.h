#ifndef AEMU_EXEC_TARGET_H
#define AEMU_EXEC_TARGET_H

#include "exec/cpu-model.h"
#include "exec/guest-elf.h"
#include "exec/insn-stats.h"
#include "hw/core/clock.h"

typedef enum TargetOption {
    TARGET_OPTION_BIOS = 1 << 0,
    TARGET_OPTION_PTW = 1 << 1,
} TargetOption;

/* A CPU-timer rearm evaluates the target counter at now, updates its IRQ
 * outputs and programs the CPU-owned GuestTimer with the next deadline. */
typedef struct InterpTimer {
    const char* name;
    void (*rearm)(CPUState* cpu, uint64_t now);
    uint64_t (*idle_deadline)(CPUState* cpu, uint64_t now);
} InterpTimer;

typedef struct InterpTarget {
    const char* name;
    const char* linux_machine;
    GuestElfFormat elf;
    unsigned word_bits;
    unsigned gpr_count, sp_reg;
    bool zero_reg;
    const char* const* gpr_names;
    char gpr_prefix;
    uint64_t user_stack_top;
    uint32_t user_clock_hz;
    unsigned options;
    const InterpCPUModel* models;
    const char* default_model;                    /* Linux-user and flat core default. */
    const char* privilege_names[INSN_PRIVILEGES]; /* Indexed by the architectural privilege field. */
    void (*dump_exceptions)(CPUState* cpu, FILE* out);
    /* Optional system-core setup after reset and CPU model selection. */
    void (*init_flat)(CPUState* cpu);
    InterpTimer timer;
    /* A NULL report requests just the Linux auxiliary vector masks. */
    InterpHWCaps (*report_cpu)(const CPUState* cpu, InterpCPUReport* report);
    bool (*set_feature)(CPUState* cpu, const char* name, bool enabled,
                        InterpCPUError* error);
    bool (*set_property)(CPUState* cpu, const char* name, const char* value,
                         InterpCPUError* error);
} InterpTarget;

extern const InterpTarget interp_target;

struct MachineClass;
const char* interp_cpu_default_model(const struct MachineClass* mc);

#endif
