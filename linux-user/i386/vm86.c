/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Linux i386 vm86 register layout and interrupt reflection, as in QEMU linux-user. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "target/i386/interp/insns.h"
#include "linux-user/uaccess.h"
#include "vm86.h"

typedef struct VM86Regs {
    uint32_t gpr[7], unused[5], ip, cs, flags, sp, ss, es, ds, fs, gs;
} VM86Regs;

typedef struct VM86Frame {
    VM86Regs regs;
    uint32_t flags, screen_bitmap, cpu_type;
    uint8_t interrupts[32], int21[32];
    uint32_t debug_flags;
    uint8_t debug_ints[32];
} VM86Frame;

_Static_assert(sizeof(VM86Regs) == 84 && sizeof(VM86Frame) == 196, "i386 vm86 ABI");

typedef struct LinuxVM86 {
    uint32_t addr, pc, flags_mask;
    uint64_t flags, gpr[8];
    X86Segment seg[6];
    VM86Frame frame;
} LinuxVM86;

static const uint8_t order[] = {R_BX, R_CX, R_DX, R_SI, R_DI, R_BP, R_AX};
enum { VM86_VIF = 1U << 19,
       VM86_SAFE_FLAGS = 0xdd5,
       BIOS_SEGMENT = 0xf000 };

uint64_t linux_user_vm86(CPUState* cpu, unsigned op, uint32_t addr,
                         uint32_t resume_pc, bool legacy) {
    CPUArchState* a = cpu_env(cpu);
    int error = -EINVAL;
    if (!op) {
        error = 0; /* VM86_PLUS_INSTALL_CHECK */
    } else if (op == 1 || op == 2) {
        LinuxVM86* v = calloc(1, sizeof(*v));
        if (!v) {
            error = -ENOMEM;
        } else if (!copy_from_user(cpu, &v->frame, addr,
                                   legacy ? offsetof(VM86Frame, debug_flags) : sizeof(VM86Frame))) {
            free(v);
            error = -EFAULT;
        } else {
            v->addr = addr;
            v->pc = resume_pc;
            v->flags = a->flags;
            memcpy(v->gpr, a->gpr, sizeof(v->gpr));
            memcpy(v->seg, a->seg, sizeof(v->seg));
            cpu->runtime.user.vm86 = v;
            unsigned type = le32_to_cpu(v->frame.cpu_type);
            v->flags_mask = (type >= 3 ? 0x7000 : 0) |
                            (type >= 4 ? X86_EFLAGS_AC : 0) | (type >= 5 ? 1U << 21 : 0);
            VM86Regs* r = &v->frame.regs;
            a->flags = (a->flags & ~VM86_SAFE_FLAGS) |
                       (le32_to_cpu(r->flags) & VM86_SAFE_FLAGS) | X86_EFLAGS_VM;
            for (size_t i = 0; i < ARRAY_SIZE(order); i++) {
                a->gpr[order[i]] = le32_to_cpu(r->gpr[i]);
            }
            a->gpr[R_SP] = le32_to_cpu(r->sp);
            x86_set_segment(cpu, S_CS, le32_to_cpu(r->cs));
            x86_set_segment(cpu, S_SS, le32_to_cpu(r->ss));
            x86_set_segment(cpu, S_ES, le32_to_cpu(r->es));
            x86_set_segment(cpu, S_DS, le32_to_cpu(r->ds));
            x86_set_segment(cpu, S_FS, le32_to_cpu(r->fs));
            x86_set_segment(cpu, S_GS, le32_to_cpu(r->gs));
            return le32_to_cpu(r->ip);
        }
    }
    a->gpr[R_AX] = (uint32_t)error;
    return resume_pc;
}

void linux_user_vm86_leave(CPUState* cpu, unsigned status) {
    LinuxVM86* v = cpu->runtime.user.vm86;
    CPUArchState* a = cpu_env(cpu);
    VM86Regs* r = &v->frame.regs;
    for (size_t i = 0; i < ARRAY_SIZE(order); i++) {
        r->gpr[i] = cpu_to_le32(a->gpr[order[i]]);
    }
    uint32_t mask = VM86_VIF | v->flags_mask;
    r->flags = cpu_to_le32((a->flags & ~mask) | (le32_to_cpu(r->flags) & mask));
    r->ip = cpu_to_le32(cpu_env(cpu)->pc);
    r->sp = cpu_to_le32(a->gpr[R_SP]);
    r->cs = cpu_to_le32(a->seg[S_CS].selector);
    r->ss = cpu_to_le32(a->seg[S_SS].selector);
    r->es = cpu_to_le32(a->seg[S_ES].selector);
    r->ds = cpu_to_le32(a->seg[S_DS].selector);
    r->fs = cpu_to_le32(a->seg[S_FS].selector);
    r->gs = cpu_to_le32(a->seg[S_GS].selector);
    if (!copy_to_user(cpu, v->addr, r, sizeof(*r))) {
        status = -EFAULT;
    }
    memcpy(a->gpr, v->gpr, sizeof(v->gpr));
    memcpy(a->seg, v->seg, sizeof(v->seg));
    a->fs_base = a->seg[S_FS].base;
    a->gs_base = a->seg[S_GS].base;
    a->flags = v->flags;
    cpu_env(cpu)->pc = v->pc;
    a->gpr[R_AX] = status;
    cpu->runtime.user.vm86 = NULL;
    free(v);
}

static bool redirected(const uint8_t* bitmap, unsigned number) {
    return (bitmap[number >> 3] >> (number & 7)) & 1;
}

bool linux_user_vm86_trap(CPUState* cpu, unsigned vector) {
    LinuxVM86* v = cpu->runtime.user.vm86;
    CPUArchState* a = cpu_env(cpu);
    if (!v) {
        return false;
    }
    if (vector == 1 || vector == 3) {
        linux_user_vm86_leave(cpu, (vector << 8) | 6);
        return true;
    }
    if (vector != 0 && vector != 4 && vector != 5 && vector != 13) {
        return false;
    }
    uint16_t cs = a->seg[S_CS].selector;
    uint32_t entry;
    if (cs == BIOS_SEGMENT || redirected(v->frame.interrupts, vector)) {
        linux_user_vm86_leave(cpu, (vector << 8) | 2);
        return true;
    }
    if (!copy_from_user(cpu, &entry, 4 * vector, 4)) {
        return false;
    }
    entry = le32_to_cpu(entry);
    if ((entry >> 16) == BIOS_SEGMENT) {
        linux_user_vm86_leave(cpu, (vector << 8) | 2);
        return true;
    }
    uint32_t flags = le32_to_cpu(v->frame.regs.flags);
    uint16_t visible = (a->flags & 0xdff) | 0x3000 | (flags & v->flags_mask) |
                       ((flags & VM86_VIF) ? IF : 0);
    x86_push(cpu, visible, 2);
    x86_push(cpu, cs, 2);
    x86_push(cpu, cpu_env(cpu)->pc, 2);
    x86_set_segment(cpu, S_CS, entry >> 16);
    cpu_env(cpu)->pc = (uint16_t)entry;
    a->flags &= ~(TF | X86_EFLAGS_AC);
    v->frame.regs.flags = cpu_to_le32(flags & ~VM86_VIF);
    return true;
}
