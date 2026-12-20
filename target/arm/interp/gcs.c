/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FEAT_GCS at EL0. The Linux VMA supplies guarded-stack permissions. */
#include "qemu/osdep.h"
#include "qemu/host-atomic.h"
#include "linux-user/mmap.h"
#include "insns.h"

static void* gcs_word(CPUState* cpu, uint64_t address, bool store) {
    uint64_t va = aarch64_untag_user(address);
    if (va & 7) {
        a64_alignment_fault(cpu, va, store, false);
    }
    return linux_user_shadow_ptr(cpu, va, 8, store);
}

static uint64_t gcs_load(CPUState* cpu, uint64_t addr) {
    uint64_t value = host_atomic_load_le(gcs_word(cpu, addr, false), 8);
    interp_plugin_value(aarch64_untag_user(addr), value, 8, false);
    return value;
}

static void gcs_store(CPUState* cpu, uint64_t addr, uint64_t value) {
    host_atomic_store_le(gcs_word(cpu, addr, true), 8, value);
    interp_plugin_value(aarch64_untag_user(addr), value, 8, true);
}

static _Noreturn void gcs_fault(CPUState* cpu, unsigned iss) {
    cpu_user_fault(cpu, SIGSEGV, (LinuxUserFault){
                                     .address = cpu_env(cpu)->pc,
                                     .code = 10,
                                     .trap = (0x2dU << 26) | (1U << 25) | iss,
                                 });
}

void a64_gcs_branch(DisasContext* ctx, uint64_t target, bool link) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (!(a->gcs_mode & 1)) {
        return;
    }
    if (link) {
        gcs_store(cpu, a->gcspr - 8, target);
        a->gcspr -= 8;
    } else {
        if (gcs_load(cpu, a->gcspr) != target) {
            bool pauth = (ctx->insn & (1U << 11)) != 0;
            unsigned rn = pauth ? 30 : (ctx->insn >> 5) & 31;
            unsigned type = pauth ? 2 + ((ctx->insn >> 10) & 1) : 0;
            gcs_fault(cpu, (rn << 5) | type);
        }
        a->gcspr += 8;
    }
}

bool a64_gcs_sys(DisasContext* ctx, unsigned op, unsigned rt) {
    CPUState* cpu = ctx->cpu;
    CPUArchState* a = cpu_env(cpu);
    if (op == 0 && !(a->gcs_mode & 4)) {
        cpu_user_fault(cpu, SIGILL, (LinuxUserFault){
                                        .address = cpu_env(cpu)->pc,
                                        .code = ILL_ILLOPC,
                                        .trap = (0x18U << 26) | (1U << 25),
                                    });
    }
    if (!(a->gcs_mode & 1)) {
        return true;
    }
    uint64_t value;
    switch (op) {
    case 0: /* GCSPUSHM */
        a64_gcs_branch(ctx, reg(a, rt), true);
        break;
    case 1: /* GCSPOPM */
        value = gcs_load(cpu, a->gcspr);
        if (value & 3) {
            gcs_fault(cpu, (rt << 5) | 1);
        }
        a->gcspr += 8;
        putreg(a, rt, value, 64);
        break;
    case 2: { /* GCSSS1 swaps a valid cap on the new stack for an in-progress cap. */
        uint64_t address = reg(a, rt);
        uint64_t expected = (address & ~UINT64_C(4095)) | 1;
        bool success = host_atomic_cas_le(gcs_word(cpu, address, true), 8, &expected, a->gcspr | 5);
        interp_plugin_value(aarch64_untag_user(address), expected, 8, false);
        if (success) {
            interp_plugin_value(aarch64_untag_user(address), a->gcspr | 5, 8, true);
        }
        interp_plugin_atomic(aarch64_untag_user(address), 8, AEMU_ATOMIC_CAS, success);
        if (!success) {
            gcs_fault(cpu, (rt << 5) | 4);
        }
        a->gcspr = address;
        break;
    }
    case 3: /* GCSSS2 pushes a valid cap onto the old stack and returns its address. */
        value = gcs_load(cpu, a->gcspr);
        if ((value & 7) != 5) {
            gcs_fault(cpu, (rt << 5) | 5);
        }
        value = (value & ~UINT64_C(7)) - 8;
        gcs_store(cpu, value, (value & ~UINT64_C(4095)) | 1);
        a->gcspr += 8;
        putreg(a, rt, value, 64);
        break;
    }
    return true;
}

A64_HANDLER(GCSSTR) {
    CPUState* cpu = ctx->cpu;
    if (!dc_isar_feature(aa64_gcs, ctx)) {
        return false;
    }
    if (!(cpu_env(cpu)->gcs_mode & 2)) {
        gcs_fault(cpu, (2 << 20) | (p->rn << 10) | (p->rt << 5));
    }
    a64_check_sp(cpu, p->rn);
    gcs_store(cpu, reg_sp(cpu_env(cpu), p->rn), reg(cpu_env(cpu), p->rt));
    return true;
}

A64_HANDLER(CHKFEAT) {
    CPUArchState* a = cpu_env(ctx->cpu);
    putreg(a, 16, reg(a, 16) & ~(uint64_t)(a->gcs_mode & 1), 64);
    return true;
}

A64_HANDLER(GCSB) {
    if (!dc_isar_feature(aa64_gcs, ctx)) {
        return false;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return true;
}
