#ifndef AEMU_CPU_MODEL_H
#define AEMU_CPU_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct CPUState CPUState;

typedef struct InterpCPUModel {
    const char* name;
    const char* description;
    const char* system_limit;
    const char* security_limit;
    void (*init)(CPUState* cpu);
} InterpCPUModel;

typedef struct InterpCPUReport InterpCPUReport;

typedef struct InterpHWCaps {
    uint64_t hwcap, hwcap2;
} InterpHWCaps;

typedef struct InterpCPUError {
    char* message;
    size_t size;
} InterpCPUError;

bool interp_cpu_error(InterpCPUError* error, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));
bool interp_cpu_apply(CPUState* cpu, const char* option, InterpCPUError* error);

bool interp_cpu_has_models(void);
const InterpCPUModel* interp_cpu_find_model(const char* name, size_t len);
bool interp_cpu_print_help(FILE* out, bool deterministic, const char* default_model);
/* Enumerate the effective CPU once for the ELF loader or the monitor. */
InterpHWCaps interp_cpu_features(const CPUState* cpu, FILE* out);
void interp_cpu_report_feature(InterpCPUReport* report, const char* name,
                               bool enabled, bool configurable);
/* A named CPU may group its fixed capabilities under an ISA level. */
void interp_cpu_report_level(InterpCPUReport* report, const char* name);
void interp_cpu_report_isa_feature(InterpCPUReport* report, const char* name,
                                   bool enabled, bool in_level);
void interp_cpu_report_property(InterpCPUReport* report, const char* name);
/* Target constraints on the effective configuration, shared with restore. */
bool interp_cpu_config_valid(const CPUState* cpu);
bool interp_cpu_configure(CPUState* cpu, const char* option);

#endif
