#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/arch-syscall.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"
#include "linux-user/user.h"

#include <errno.h>

int64_t linux_user_prctl(CPUState* cpu, uint64_t option, uint64_t arg2, uint64_t arg3,
                         uint64_t arg4, uint64_t arg5) {
    CPURISCVState* env = cpu_env(cpu);
    if (option >= 74 && option <= 76) {
        LinuxUserMemory* mem = cpu->runtime.user.memory;
        if (!riscv_cpu_cfg(env)->ext_zicfiss || arg3 || arg4 || arg5) {
            return -EINVAL;
        }
        bool enabled = cpu_get_bcfien(env);
        if (option == 74) {
            uint64_t status = cpu_to_le64(enabled);
            return copy_to_user(cpu, arg2, &status, sizeof(status)) ? 0 : -EFAULT;
        }
        if (option == 76) {
            if (!enabled || arg2) {
                return -EINVAL;
            }
            mem->shadow_stack_locked = 1;
            return 0;
        }
        if (arg2 > 1 || mem->shadow_stack_locked) {
            return -EINVAL;
        }
        if (arg2 && !enabled) {
            int status = linux_user_alloc_shadow_stack(cpu, LINUX_USER_STACK_SIZE / 2,
                                                       &env->ssp);
            if (status) {
                return status;
            }
            env->senvcfg |= SENVCFG_SSE;
        } else if (!arg2 && enabled) {
            int result = linux_user_free_shadow_stack(cpu, &env->ssp);
            if (result) {
                return result;
            }
            env->senvcfg &= ~SENVCFG_SSE;
        }
        return 0;
    }
    if (option == 80 || option == 81) { /* PR_GET_CFI and PR_SET_CFI */
        if (!riscv_cpu_cfg(env)->ext_zicfilp || arg2 || arg4 || arg5) {
            return -EINVAL;
        }
        if (option == 80) {
            uint64_t status = (cpu_get_fcfien(env) ? 1 : 2) | (env->user_lpad_locked ? 4 : 0);
            status = cpu_to_le64(status);
            return copy_to_user(cpu, arg3, &status, sizeof(status)) ? 0 : -EFAULT;
        }
        if (env->user_lpad_locked || (arg3 & ~7ULL) || (arg3 & 3) == 0 || (arg3 & 3) == 3) {
            return -EINVAL;
        }
        env->menvcfg = (env->menvcfg & ~MENVCFG_LPE) | (arg3 & 1 ? MENVCFG_LPE : 0);
        env->user_lpad_locked = (arg3 & 5) == 5;
        return 0;
    }
    enum { SET_TAGGED_ADDR_CTRL = 55,
           GET_TAGGED_ADDR_CTRL = 56,
           PMLEN_SHIFT = 24 };
    const abi_ulong allowed = (0x7fUL << PMLEN_SHIFT) | 1;
    if (riscv_cpu_cfg(cpu_env(cpu))->scalar_model != RISCV_SCALAR_NONE) {
        return -EINVAL;
    }
    if (option == GET_TAGGED_ADDR_CTRL) {
        if (arg2 || arg3 || arg4 || arg5) {
            return -EINVAL;
        }
        return cpu_env(cpu)->user_pmlen ? (cpu_env(cpu)->user_pmlen << PMLEN_SHIFT) | 1 : 0;
    }
    if (option != SET_TAGGED_ADDR_CTRL || arg3 || arg4 || arg5 ||
        ((abi_ulong)arg2 & ~allowed)) {
        return -EINVAL;
    }
    unsigned requested = (abi_ulong)arg2 >> PMLEN_SHIFT;
    if (requested > 16 || ((arg2 & 1) && !requested)) {
        return -EINVAL;
    }
    cpu_env(cpu)->user_pmlen = (arg2 & 1) ? (requested <= 7 ? 7 : 16) : 0;
    return 0;
}
