/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _GNU_SOURCE
#include "linux-user/user.h"
#include "exec/target.h"
#include "linux-user/interp.h"
#include "linux-user/uaccess.h"
#include "linux-user/mmap.h"
#include "hwprobe.h"

#include <errno.h>
#include <sys/mman.h>

bool riscv_linux_probe_read(CPURISCVState* env, uint64_t va, unsigned bytes) {
    return linux_user_range_access(env_cpu(env), va, bytes, PROT_READ);
}

bool riscv_linux_cbo_access(CPURISCVState* env, uint64_t va) {
    CPUState* cpu = env_cpu(env);
    return !linux_user_shadow_lookup(cpu, va, 1) &&
           (linux_user_range_access(cpu, va, 1, PROT_READ) || linux_user_range_access(cpu, va, 1, PROT_WRITE));
}

static uint64_t isa_features(CPURISCVState* env) {
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    const CPUState* cpu = env_cpu(env);
    uint32_t misa = env->misa_ext;
    uint64_t ext = 0;
#define RISCV_HWPROBE_EXT_NONE 0
#define FIXED(name, enabled, bit)       \
    if (enabled) {                      \
        ext |= RISCV_HWPROBE_EXT_##bit; \
    }
#define OPTION FIXED
#include "isa-features.inc"
#undef OPTION
#undef FIXED
#undef RISCV_HWPROBE_EXT_NONE
    if ((misa & (RVF | RVD)) == (RVF | RVD)) {
        ext |= RISCV_HWPROBE_IMA_FD;
    }
    if (!(misa & RVF)) {
        /* The Linux FP bit describes availability with floating-point registers. */
        ext &= ~RISCV_HWPROBE_EXT_ZFA;
    }
    if (misa & RVC) {
        ext |= RISCV_HWPROBE_IMA_C;
    }
    if (misa & RVV) {
        ext |= RISCV_HWPROBE_IMA_V;
    }
    return ext;
}

static struct riscv_hwprobe probe_key(CPURISCVState* env, int64_t key, bool* bitmask) {
    struct riscv_hwprobe pair = {.key = key};
    *bitmask = false;
    switch (key) {
    case RISCV_HWPROBE_KEY_BASE_BEHAVIOR:
        pair.value = RISCV_HWPROBE_BASE_BEHAVIOR_IMA;
        *bitmask = true;
        break;
    case RISCV_HWPROBE_KEY_IMA_EXT_0:
        pair.value = isa_features(env);
        *bitmask = true;
        break;
    case RISCV_HWPROBE_KEY_ZICBOM_BLOCK_SIZE:
        if (riscv_cpu_cfg(env)->ext_zicbom) {
            pair.value = riscv_cpu_cfg(env)->cbom_blocksize;
        }
        break;
    case RISCV_HWPROBE_KEY_ZICBOP_BLOCK_SIZE:
        if (riscv_cpu_cfg(env)->ext_zicbop) {
            pair.value = riscv_cpu_cfg(env)->cbop_blocksize;
        }
        break;
    case RISCV_HWPROBE_KEY_ZICBOZ_BLOCK_SIZE:
        if (riscv_cpu_cfg(env)->ext_zicboz) {
            pair.value = riscv_cpu_cfg(env)->cboz_blocksize;
        }
        break;
    case RISCV_HWPROBE_KEY_TIME_CSR_FREQ:
        pair.value = interp_target.user_clock_hz;
        break;
    case RISCV_HWPROBE_KEY_HIGHEST_VIRT_ADDRESS:
        pair.value = (UINT64_C(1) << (TARGET_VIRT_ADDR_SPACE_BITS - 1));
        break;
    case RISCV_HWPROBE_KEY_IMA_EXT_1:
        *bitmask = true;
        pair.value = riscv_cpu_cfg(env)->ext_zicfiss ? RISCV_HWPROBE_EXT_ZICFISS : 0;
        break;
    case RISCV_HWPROBE_KEY_CPUPERF_0:
    case RISCV_HWPROBE_KEY_VENDOR_EXT_THEAD_0:
    case RISCV_HWPROBE_KEY_VENDOR_EXT_SIFIVE_0:
    case RISCV_HWPROBE_KEY_VENDOR_EXT_MIPS_0:
        *bitmask = true;
        break;
    case RISCV_HWPROBE_KEY_MVENDORID:
    case RISCV_HWPROBE_KEY_MARCHID:
    case RISCV_HWPROBE_KEY_MIMPID:
    case RISCV_HWPROBE_KEY_MISALIGNED_SCALAR_PERF:
    case RISCV_HWPROBE_KEY_MISALIGNED_VECTOR_PERF:
        break;
    default:
        pair.key = -1;
    }
    return pair;
}

int riscv_linux_hwprobe(CPURISCVState* env, uint64_t pairs, uint64_t count,
                        uint64_t cpusetsize, uint64_t cpus, unsigned flags) {
    uint64_t mask = 1; /* one emulated hart, CPU 0 */
    if (flags & ~RISCV_HWPROBE_WHICH_CPUS) {
        return -EINVAL;
    }
    if (flags && (!cpusetsize || !cpus)) {
        return -EINVAL;
    }
    pairs = linux_user_untag_address(env_cpu(env), pairs);
    if (cpusetsize || cpus) {
        cpusetsize = MIN(cpusetsize, sizeof(mask));
        mask = 0;
        if (!copy_from_user(env_cpu(env), &mask, cpus, cpusetsize)) {
            return -EFAULT;
        }
        mask = le64_to_cpu(mask);
        mask = !mask && flags ? 1 : mask & 1;
        if (!mask && !flags) {
            return -EINVAL;
        }
    }
    if (count > (UINT64_MAX - pairs) / sizeof(struct riscv_hwprobe)) {
        return -EFAULT;
    }
    for (uint64_t i = 0; i < count; i++, pairs += sizeof(struct riscv_hwprobe)) {
        bool bitmask;
        struct riscv_hwprobe requested, result;
        if (!copy_from_user(env_cpu(env), &requested, pairs, sizeof(requested))) {
            return -EFAULT;
        }
        result = probe_key(env, le64_to_cpu(requested.key), &bitmask);
        uint64_t wanted = le64_to_cpu(requested.value);
        if (flags && (result.key < 0 ||
                      (bitmask ? (result.value & wanted) != wanted : result.value != wanted))) {
            mask = 0;
        }
        if (!flags || result.key < 0) {
            result.key = cpu_to_le64(result.key);
            result.value = cpu_to_le64(result.value);
            if (!copy_to_user(env_cpu(env), pairs, &result, sizeof(result))) {
                return -EFAULT;
            }
        }
    }
    mask = cpu_to_le64(mask);
    return flags && !copy_to_user(env_cpu(env), cpus, &mask, cpusetsize) ? -EFAULT : 0;
}
