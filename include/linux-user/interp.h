#ifndef AEMU_LINUX_USER_INTERP_H
#define AEMU_LINUX_USER_INTERP_H

#include <stdbool.h>
#include <stdint.h>

struct CPUState;
enum { LINUX_USER_STACK_SIZE = 8U << 20 };

typedef enum LinuxSyscallABI {
    LINUX_SYSCALL_NATIVE,
    LINUX_SYSCALL_I386,
} LinuxSyscallABI;

typedef struct LinuxSyscallFrame {
    LinuxSyscallABI abi;
    uint64_t number;
    uint64_t args[6];
    uint64_t resume_pc;
} LinuxSyscallFrame;

typedef struct LinuxUserFault {
    uint64_t address;
    int code;
    unsigned trap, error;
    unsigned pkey;
} LinuxUserFault;

bool linux_user_start(struct CPUState* cpu, char** argv, char** envp, const char* prefix);
int linux_user_reset_pac_keys(struct CPUState* cpu, uint64_t mask);
bool linux_user_init_registers(struct CPUState* cpu);
/* Return the resume PC, including the one restored by sigreturn. */
uint64_t linux_user_syscall(struct CPUState* cpu, LinuxSyscallABI abi, uint64_t next_pc);
uint64_t linux_user_clock_ns(const struct CPUState* cpu);
_Noreturn void cpu_user_signal(struct CPUState* cpu, int sig);
_Noreturn void cpu_user_fault(struct CPUState* cpu, int sig, LinuxUserFault fault);
_Noreturn void linux_user_deliver_signal(int sig);

#endif
