#ifndef AEMU_CORE_H
#define AEMU_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AemuCore AemuCore;

typedef enum AemuCoreMode {
    AEMU_CORE_SYSTEM,
    AEMU_CORE_USER,
} AemuCoreMode;

typedef enum AemuCoreStop {
    AEMU_CORE_BUDGET,
    AEMU_CORE_HALTED,
    AEMU_CORE_EXCEPTION,
    AEMU_CORE_EXIT,
    AEMU_CORE_FAULT,
    AEMU_CORE_SYSCALL,
} AemuCoreStop;

typedef struct AemuCoreResult {
    uint64_t instructions;
    uint64_t pc;
    uint32_t stop; /* AemuCoreStop */
} AemuCoreResult;

typedef enum AemuCoreExceptionSource {
    AEMU_CORE_EXCEPTION_NONE,
    AEMU_CORE_EXCEPTION_CPU,
    AEMU_CORE_EXCEPTION_SIGNAL,
    AEMU_CORE_EXCEPTION_ACCESS,
    AEMU_CORE_EXCEPTION_INTERNAL,
} AemuCoreExceptionSource;

typedef enum AemuCoreAddressSpace {
    AEMU_CORE_ADDRESS_NONE,
    AEMU_CORE_ADDRESS_VIRTUAL,
    AEMU_CORE_ADDRESS_PHYSICAL,
    AEMU_CORE_ADDRESS_PORT,
} AemuCoreAddressSpace;

typedef struct AemuCoreException {
    uint64_t pc;            /* Instruction that caused the stop. */
    uint64_t resume_pc;     /* Current PC at the stop. The caller may set a new PC. */
    uint64_t code;          /* ISA exception or guest signal number, depending on source. */
    uint64_t address;       /* Valid when address_space is set. */
    uint32_t source;        /* AemuCoreExceptionSource */
    uint32_t address_space; /* AemuCoreAddressSpace */
} AemuCoreException;

typedef enum AemuCoreSyscallABI {
    AEMU_CORE_SYSCALL_NATIVE,
    AEMU_CORE_SYSCALL_I386,
} AemuCoreSyscallABI;

typedef struct AemuCoreSyscall {
    uint64_t number;
    uint64_t args[6];
    uint64_t resume_pc;
    uint32_t abi; /* AemuCoreSyscallABI. NATIVE uses the library's guest architecture. */
} AemuCoreSyscall;

enum { AEMU_CORE_PC = 32 };

typedef enum AemuRegGroup {
    AEMU_REG_GPR, /* Includes PC after the last GPR. */
    AEMU_REG_FP,
    AEMU_REG_VECTOR,
    AEMU_REG_CONTROL,
} AemuRegGroup;

typedef struct AemuRegInfo {
    char name[24];
    uint32_t size; /* Bytes in the current CPU configuration. */
    bool writable;
} AemuRegInfo;

const char* aemu_core_architecture(void);
AemuCoreMode aemu_core_mode(void);
/* Initial state for the library's mode, with flat RAM at zero and an instruction clock.
 * RAM is rounded up to a guest page. Returns NULL on an allocation failure. */
AemuCore* aemu_core_create(size_t ram_size);
/* Use the same MODEL[,FEATURE...] as -cpu. NULL selects the default CPU.
 * The optional error buffer receives a diagnostic on failure. */
AemuCore* aemu_core_create_with_cpu(size_t ram_size, const char* model,
                                    char* error, size_t error_size);
/* Reinitialize CPU and clock with the original model. RAM contents survive. */
bool aemu_core_reset(AemuCore* core);
void aemu_core_destroy(AemuCore* core);
bool aemu_core_read_ram(AemuCore* core, uint64_t address, void* buffer, size_t size);
bool aemu_core_write_ram(AemuCore* core, uint64_t address, const void* buffer, size_t size);
/* Registers use guest encoding order. AArch64 register 31 is SP.
 * Writing AEMU_CORE_PC sets the PC and resumes a halted core. */
bool aemu_core_read_reg(AemuCore* core, unsigned reg, uint64_t* value);
bool aemu_core_write_reg(AemuCore* core, unsigned reg, uint64_t value);

/* Enumerate each group from index zero until false. Re-query after changing
 * CPU state. Named transfers require exactly size bytes, least significant
 * byte first. Control registers are read-only snapshots without side effects. */
bool aemu_core_reg_info(AemuCore* core, AemuRegGroup group, unsigned index, AemuRegInfo* info);
bool aemu_core_read_register(AemuCore* core, const char* name, void* data, size_t size);
bool aemu_core_write_register(AemuCore* core, const char* name, const void* data, size_t size);
/* The budget counts completed instructions. UINT64_MAX runs until a stop event.
 * User syscalls stop with the PC advanced and arguments in guest registers. */
AemuCoreResult aemu_core_run(AemuCore* core, uint64_t budget);
/* Available after AEMU_CORE_SYSCALL until the next run. i386 arguments are zero-extended. */
bool aemu_core_get_syscall(AemuCore* core, AemuCoreSyscall* call);
/* Available after AEMU_CORE_EXCEPTION or AEMU_CORE_FAULT until the next run. */
bool aemu_core_get_exception(AemuCore* core, AemuCoreException* exception);

#ifdef __cplusplus
}
#endif

#endif
