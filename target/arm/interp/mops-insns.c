/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* AArch64 memory operations with QEMU's Option A register convention. */
#include "qemu/osdep.h"
#include "insns.h"
#include "exec/memory-access.h"

#ifdef CONFIG_USER_ONLY
#include "linux-user/mmap.h"
#else
#include "exec/system-memory.h"
#endif

typedef enum MopsStage {
    MOPS_PROLOGUE,
    MOPS_MAIN,
    MOPS_EPILOGUE,
} MopsStage;

static uint64_t page_remaining(uint64_t addr, bool backward) {
    return backward ? (addr & EXEC_PAGE_OFFSET_MASK) + 1 : exec_page_remaining(addr);
}

/* The caller bounds each step to both pages. A device access advances
 * only one byte so that register writeback survives an intervening fault. */
static void* mops_ram(CPUState* cpu, uint64_t addr, unsigned bytes, bool write, bool unpriv) {
#ifdef CONFIG_USER_ONLY
    return linux_user_access(cpu, aarch64_untag_user(addr), bytes, write ? PROT_WRITE : PROT_READ);
#else
    cpu_env(cpu)->unpriv_access = unpriv && !(cpu_env(cpu)->pstate & A64_PSTATE_UAO);
    void* ptr = interp_data_address(cpu, addr, bytes, write ? MMU_DATA_STORE : MMU_DATA_LOAD).host;
    cpu_env(cpu)->unpriv_access = false;
    return ptr;
#endif
}

static _Noreturn void mops_mismatch(CPUState* cpu, unsigned iss) {
#ifdef CONFIG_USER_ONLY
    cpu_user_fault(cpu, SIGILL, (LinuxUserFault){
                                    .address = cpu_env(cpu)->pc,
                                    .code = ILL_ILLOPN,
                                    .trap = (0x27U << 26) | (1U << 25) | iss,
                                });
#else
    aarch64_exception(cpu, 0x27, iss, 0);
#endif
}

static bool memory_operation(DisasContext* ctx, unsigned rd, unsigned rs, unsigned rn,
                             MopsStage stage, bool copy, bool overlap, unsigned options) {
    if (!dc_isar_feature(aa64_mops, ctx) || rd == 31 || rn == 31 ||
        (copy && rs == 31) || rd == rn || rs == rd || rs == rn) {
        return false;
    }

    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
#ifndef CONFIG_USER_ONLY
    if (!(a->pstate & 12) && !(a->sctlr & (UINT64_C(1) << 33))) {
        return false;
    }
#endif
    uint64_t dst = reg(a, rd);
    uint64_t src = reg(a, rs);
    uint64_t remaining = reg(a, rn);
    uint8_t value = src;
    bool backward = false;
    uint64_t stop = 0;

    if (stage == MOPS_PROLOGUE) {
        uint64_t limit = overlap ? UINT64_C(0x007fffffffffffff) : INT64_MAX;
        remaining = MIN(remaining, limit);
        if (overlap) {
            uint64_t mask = UINT64_C(0x00ffffffffffffff);
            backward = (src & mask) < (dst & mask) && ((src + remaining) & mask) > (dst & mask);
        }
        if (backward) {
            dst += remaining - 1;
            src += remaining - 1;
        }
        uint64_t count = MIN(remaining, page_remaining(dst, backward));
        if (copy) {
            count = MIN(count, page_remaining(src, backward));
        }
        stop = remaining - count;
    } else {
        if (!remaining) {
            return true;
        }

        backward = overlap && (int64_t)remaining >= 0;
        if (backward) {
            dst += remaining - 1;
            src += remaining - 1;
        } else {
            dst += remaining;
            src += remaining;
            remaining = -remaining;
        }
        if ((get_nzcv(a) & C_FLAG) || (stage == MOPS_EPILOGUE && remaining >= EXEC_PAGE_SIZE)) {
            unsigned iss = (!copy << 24) | (options << 19) | ((stage == MOPS_EPILOGUE) << 18) |
                           (!!(get_nzcv(a) & C_FLAG) << 17) | (1U << 16) | (rd << 10) | (rs << 5) | rn;
            mops_mismatch(cpu, iss);
        }
        if (stage == MOPS_MAIN) {
            /* SETM handles the full-page portion. CPYM stops after the
             * first step that leaves less than a page of data. */
            stop = copy ? EXEC_PAGE_OFFSET_MASK : remaining & EXEC_PAGE_OFFSET_MASK;
        }
    }

    while (remaining > stop) {
        uint64_t count = copy && stage == MOPS_MAIN ? remaining : remaining - stop;
        count = MIN(count, page_remaining(dst, backward));
        if (copy) {
            count = MIN(count, page_remaining(src, backward));
        }
        if (stage == MOPS_PROLOGUE) {
            putreg(a, rn, remaining, 64);
            if (!backward) {
                putreg(a, rd, dst, 64);
                if (copy) {
                    putreg(a, rs, src, 64);
                }
            }
        }
        uint64_t adjustment = backward ? count - 1 : 0;
        const void* from = copy ? mops_ram(cpu, src - adjustment, count, false, options & 2) : NULL;
        void* dest = mops_ram(cpu, dst - adjustment, count, true, options & 1);
        if (dest && (!copy || from)) {
            if (copy) {
                memmove(dest, from, count);
            } else {
                memset(dest, value, count);
            }
        }
#ifndef CONFIG_USER_ONLY
        else {
            count = 1;
            if (copy) {
                a->unpriv_access = (options & 2) && !(a->pstate & A64_PSTATE_UAO);
                value = cpu_ld(cpu, src, 1);
            }
            a->unpriv_access = (options & 1) && !(a->pstate & A64_PSTATE_UAO);
            cpu_st(cpu, dst, 1, value);
            a->unpriv_access = false;
        }
#endif
        a->exclusive_size = 0;
        remaining -= count;
        dst += backward ? -count : count;
        src += backward ? -count : count;
        if (stage != MOPS_PROLOGUE) {
            putreg(a, rn, backward ? remaining : -remaining, 64);
        }
    }

    if (stage == MOPS_PROLOGUE) {
        if (!backward) {
            putreg(a, rd, dst + remaining, 64);
            if (copy) {
                putreg(a, rs, src + remaining, 64);
            }
        }
        putreg(a, rn, backward ? remaining : -remaining, 64);
        set_nzcv(a, 0);
    }
    return true;
}

#define SET(name, stage)                                                               \
    TRANS(name, memory_operation(ctx, p->rd, p->rs, p->rn, MOPS_##stage, false, false, \
                                 (p->nontemp << 1) | p->unpriv))
#define CPY(name, stage, overlap) \
    TRANS(name, memory_operation(ctx, p->rd, p->rs, p->rn, MOPS_##stage, true, overlap, p->options))

SET(SETP, PROLOGUE)
SET(SETM, MAIN)
SET(SETE, EPILOGUE)
CPY(CPYFP, PROLOGUE, false)
CPY(CPYFM, MAIN, false)
CPY(CPYFE, EPILOGUE, false)
CPY(CPYP, PROLOGUE, true)
CPY(CPYM, MAIN, true)
CPY(CPYE, EPILOGUE, true)
