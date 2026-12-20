#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/arch-syscall.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"

#include <errno.h>

int64_t linux_user_prctl(CPUState* cpu, uint64_t option, uint64_t arg2, uint64_t arg3,
                         uint64_t arg4, uint64_t arg5) {
    switch (option) {
    case 74:   /* PR_GET_SHADOW_STACK_STATUS */
    case 75:   /* PR_SET_SHADOW_STACK_STATUS */
    case 76: { /* PR_LOCK_SHADOW_STACK_STATUS */
        LinuxUserMemory* mem = cpu->runtime.user.memory;
        CPUArchState* arch = cpu_env(cpu);
        if (!cpu_isar_feature(aa64_gcs, arch) || arg3 || arg4 || arg5) {
            return -EINVAL;
        }
        if (option == 74) {
            uint64_t mode = cpu_to_le64(arch->gcs_mode);
            return copy_to_user(cpu, arg2, &mode, sizeof(mode)) ? 0 : -EFAULT;
        }
        if (option == 76) {
            mem->shadow_stack_locked |= arg2;
            return 0;
        }
        if (arg2 & ~UINT64_C(7)) {
            return -EINVAL;
        }
        if ((arch->gcs_mode ^ arg2) & mem->shadow_stack_locked) {
            return -EBUSY;
        }
        if ((arg2 & ~arch->gcs_mode) & 1) {
            if (mem->shadow_stack_size || arch->gcspr) {
                return -EINVAL;
            }
            int status = linux_user_alloc_shadow_stack(cpu, LINUX_USER_STACK_SIZE / 2,
                                                       &arch->gcspr);
            if (status) {
                return status;
            }
            arch->gcspr -= 8; /* Reserve the end-of-stack marker. */
        }
        arch->gcs_mode = arg2;
        return 0;
    }
    case 54: /* PR_PAC_RESET_KEYS */
        return arg3 || arg4 || arg5 ? -EINVAL : linux_user_reset_pac_keys(cpu, arg2);
    case 60:   /* PR_PAC_SET_ENABLED_KEYS */
    case 61: { /* PR_PAC_GET_ENABLED_KEYS */
        CPUArchState* arch = cpu_env(cpu);
        if (!cpu_isar_feature(aa64_pauth, arch) || (arg2 & ~15ULL) ||
            (arg3 & ~arg2) || arg4 || arg5 || (option == 61 && arg2)) {
            return -EINVAL;
        }
        unsigned enabled = 0;
        for (unsigned i = A64_APIA; i <= A64_APDB; i++) {
            uint64_t bit = a64_pac_enable_bit(i);
            if (arg2 & (1U << i)) {
                arch->sctlr = (arch->sctlr & ~bit) | (arg3 & (1U << i) ? bit : 0);
            }
            if (arch->sctlr & bit) {
                enabled |= 1U << i;
            }
        }
        return option == 60 ? 0 : enabled;
    }
    case 50: /* PR_SVE_SET_VL */
        return a64_sve_set_vl(cpu_env(cpu), arg2);
    case 51: /* PR_SVE_GET_VL */
        return cpu_env(cpu)->sve_vl ? (int)cpu_env(cpu)->sve_vl : -EINVAL;
    case 63: /* PR_SME_SET_VL */
        return a64_sme_set_vl(cpu_env(cpu), arg2);
    case 64: /* PR_SME_GET_VL */
        return cpu_env(cpu)->sme_vl ? (int)cpu_env(cpu)->sme_vl : -EINVAL;
    default:
        return -ENOSYS;
    }
}
