#ifndef AEMU_INTERP_CONTROL_H
#define AEMU_INTERP_CONTROL_H

#include "exec/stop.h"
#include "aemu/core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct CPUState CPUState;
typedef InterpStopReason (*InterpStopCheck)(CPUState* cpu, void* opaque);

typedef struct InterpRunResult {
    uint64_t instructions, pc, detail;
    InterpStopReason stop;
} InterpRunResult;

/* A check runs before fetch. UINT64_MAX runs without an instruction limit. */
InterpStopReason interp_run_until(CPUState* cpu, uint64_t budget,
                                  InterpStopCheck check, void* opaque);
InterpRunResult interp_run(CPUState* cpu, uint64_t budget,
                           InterpStopCheck check, void* opaque);
uint64_t interp_cpu_pc(const CPUState* cpu);
uint64_t interp_cpu_icount(const CPUState* cpu);

enum { INTERP_REG_PC = 32 };
const char* interp_reg_name(unsigned reg, char name[16]);
void interp_dump_cpu(CPUState* cpu, FILE* out);
void interp_dump_counters(CPUState* cpu, FILE* out);
void interp_dump_stats(CPUState* cpu, FILE* out, uint64_t instructions, uint64_t elapsed_ns);
void interp_dump_history(CPUState* cpu, FILE* out);
void interp_dump_csrs(CPUState* cpu, FILE* out);
#ifndef CONFIG_USER_ONLY
struct EmuOptions;
void interp_dump_boot(CPUState* cpu, const struct EmuOptions* opts, FILE* out);
void interp_dump_mtree(CPUState* cpu, FILE* out);
void interp_dump_qtree(CPUState* cpu, FILE* out, bool brief);
void interp_dump_bus(CPUState* cpu, FILE* out, const char* name);
void interp_dump_irqs(CPUState* cpu, FILE* out);
void interp_dump_timers(CPUState* cpu, FILE* out);
#endif
void interp_dump_registers(CPUState* cpu, FILE* out);
bool interp_reg_info(CPUState* cpu, AemuRegGroup group, unsigned index, AemuRegInfo* info);
bool interp_lookup_reg(CPUState* cpu, const char* name, AemuRegInfo* info);
bool interp_read_register(CPUState* cpu, const char* name, void* data, size_t size);
bool interp_write_register(CPUState* cpu, const char* name, const void* data, size_t size);
bool interp_dump_register(CPUState* cpu, FILE* out, const char* name);
void interp_dump_vectors(CPUState* cpu, FILE* out, const char* prefix);
void interp_dump_fpu(CPUState* cpu, FILE* out);
bool interp_read_reg(CPUState* cpu, unsigned reg, uint64_t* value);
bool interp_write_reg(CPUState* cpu, unsigned reg, uint64_t value);

bool interp_read_ram(CPUState* cpu, uint64_t address, void* buffer, size_t size);
bool interp_write_ram(CPUState* cpu, uint64_t address, const void* buffer, size_t size);
/* Debug reads inspect backed memory without delivering a guest exception or MMIO. */
bool interp_read_virtual(CPUState* cpu, uint64_t address, void* buffer, size_t size);
void interp_invalidate_memory(CPUState* cpu);
void interp_dump_tlb(CPUState* cpu, FILE* out);

#endif
