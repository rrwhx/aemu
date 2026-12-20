#ifndef AEMU_LINUX_USER_SYSCALL_NR_H
#define AEMU_LINUX_USER_SYSCALL_NR_H

#include "linux-syscall-table.h"

int64_t linux_user_socket(CPUState* cpu, LinuxSyscall op, const uint64_t args[6], bool abi32);

static inline LinuxSyscall syscall_number(uint64_t nr, bool abi32) {
#if defined(TARGET_I386) || defined(TARGET_X86_64)
    if (abi32) {
        return nr < ARRAY_SIZE(i386_syscalls) ? i386_syscalls[nr] : SC_UNKNOWN;
    }
#endif
#ifndef TARGET_I386
    return nr < ARRAY_SIZE(native_syscalls) ? native_syscalls[nr] : SC_UNKNOWN;
#else
    return SC_UNKNOWN;
#endif
}

#endif
