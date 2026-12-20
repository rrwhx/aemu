#ifndef AEMU_LINUX_USER_ARCH_SYSCALL_H
#define AEMU_LINUX_USER_ARCH_SYSCALL_H

#include <stdint.h>
struct CPUState;

#if defined(TARGET_I386) || defined(TARGET_X86_64)
int linux_user_modify_ldt(struct CPUState* cpu, unsigned function, uint64_t address, uint64_t size);
int linux_user_set_thread_area(struct CPUState* cpu, uint64_t addr);
#endif
#ifdef TARGET_X86_64
int64_t linux_user_arch_prctl(struct CPUState* cpu, uint64_t command, uint64_t value);
#endif
#if defined(TARGET_AARCH64) || defined(TARGET_RISCV64)
int64_t linux_user_prctl(struct CPUState* cpu, uint64_t option, uint64_t arg2, uint64_t arg3,
                         uint64_t arg4, uint64_t arg5);
#endif

#endif
