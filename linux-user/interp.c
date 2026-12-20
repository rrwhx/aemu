#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/interp-memory.h"
#include "linux-user/interp.h"

#ifdef TARGET_AARCH64
#include "start.h"
#include <errno.h>
#include <string.h>

int linux_user_reset_pac_keys(CPUState* cpu, uint64_t mask) {
    CPUArchState* a = cpu_env(cpu);
    const unsigned all = (1U << A64_PAC_KEYS) - 1;
    if (!cpu_isar_feature(aa64_pauth, a) || (mask & ~((uint64_t)all))) {
        return -EINVAL;
    }
    ARMPACKey fresh[A64_PAC_KEYS];
    if (!linux_user_fill_random(fresh, sizeof(fresh))) {
        return -EIO;
    }
    for (unsigned i = 0; i < A64_PAC_KEYS; i++) {
        if (!mask || (mask & (1U << i))) {
            a->pac_keys[i] = fresh[i];
        }
    }
    return 0;
}
#endif

bool linux_user_init_registers(CPUState* cpu) {
#ifdef TARGET_AARCH64
    /* Linux configures a 48-bit user address range with tagged pointers. */
    cpu_env(cpu)->tcr = 16 | (UINT64_C(16) << 16) | (UINT64_C(1) << 37);
    cpu_env(cpu)->sctlr |= UINT64_C(1) << 35; /* Linux enables SCTLR_EL1.BT0. */
    if (cpu_isar_feature(aa64_pauth, cpu_env(cpu))) {
        if (linux_user_reset_pac_keys(cpu, 0)) {
            return false;
        }
        for (unsigned key = A64_APIA; key <= A64_APDB; key++) {
            cpu_env(cpu)->sctlr |= a64_pac_enable_bit(key);
        }
    }
#elif defined(TARGET_I386) || defined(TARGET_X86_64)
    cpu_env(cpu)->flags = 0x202;
    cpu_env(cpu)->cr[4] = 0x600; /* OSFXSR | OSXMMEXCPT */
    /* The Linux user entry point already runs in protected mode. */
    cpu_env(cpu)->cr[0] = 0x80050033;
    cpu_env(cpu)->seg[S_CS].selector = 0x23;
    cpu_env(cpu)->seg[S_CS].attr = 0x409b;
    cpu_env(cpu)->seg[S_CS].limit = UINT32_MAX;
    cpu_env(cpu)->seg[S_SS].selector = 0x2b;
    cpu_env(cpu)->seg[S_SS].attr = 0x4093;
    cpu_env(cpu)->seg[S_SS].limit = UINT32_MAX;
#ifdef TARGET_X86_64
    cpu_env(cpu)->seg[S_CS].selector = 0x33;
    cpu_env(cpu)->long_mode = true;
    if (x86_has(cpu_env(cpu), X86_FEAT_LA57)) {
        cpu_env(cpu)->cr[4] |= X86_CR4_LA57;
    }
    cpu_env(cpu)->efer = 0xd01; /* SCE, LME, LMA, NXE */
    cpu_env(cpu)->seg[S_CS].attr = 0x209b;
    if (x86_has(cpu_env(cpu), X86_FEAT_FSGSBASE)) {
        cpu_env(cpu)->cr[4] |= X86_CR4_FSGSBASE;
    }
    if (x86_has(cpu_env(cpu), X86_FEAT_PKU)) {
        cpu_env(cpu)->cr[4] |= X86_CR4_PKE;
        cpu_env(cpu)->pkru = X86_PKRU_LINUX_DEFAULT;
    }
    if (x86_has(cpu_env(cpu), X86_FEAT_CET_SHSTK)) {
        cpu_env(cpu)->cr[4] |= X86_CR4_CET;
    }
    cpu_env(cpu)->xfd = x86_xfd_supported(cpu_env(cpu));
#else
    cpu_env(cpu)->seg[S_DS] = cpu_env(cpu)->seg[S_SS];
    cpu_env(cpu)->seg[S_ES] = cpu_env(cpu)->seg[S_SS];
#endif
    if (x86_has(cpu_env(cpu), X86_FEAT_XSAVE)) {
        cpu_env(cpu)->cr[4] |= X86_CR4_OSXSAVE;
        cpu_env(cpu)->xcr0 = x86_supported_xcr0(cpu_env(cpu));
    }
#endif
    return true;
}
