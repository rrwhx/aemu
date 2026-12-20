/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Linux RV64 realtime frames and the vector context defined by the kernel ABI. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/signal.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"
#include "target/riscv/interp/vector-dispatch.h"

enum { RV_V_MAGIC = 0x53465457,
       RV_ZICFISS_MAGIC = 0x9487 };

typedef struct RISCVContextHeader {
    uint32_t magic, size;
} RISCVContextHeader;

typedef struct RISCVRtFrame {
    LinuxRtFrame64 prefix;
    uint64_t pc, regs[31], fpr[32];
    uint32_t fcsr, reserved[65];
    uint32_t magic, size;
} RISCVRtFrame;

typedef struct RISCVVectorContext {
    uint64_t vstart, vl, vtype, vcsr, vlenb, datap;
    uint64_t regs[32 * RV_VLEN_MAX / 64];
} RISCVVectorContext;

_Static_assert(sizeof(RISCVRtFrame) == 1088 && offsetof(RISCVRtFrame, pc) == 0x130 &&
                   offsetof(RISCVRtFrame, magic) == 1080,
               "RV64 realtime signal frame layout");

static const uint8_t trampoline[] = {0x93, 0x08, 0xb0, 0x08, 0x73, 0, 0, 0};

bool linux_user_arch_signal_frame(CPUState* cpu, int sig, const LinuxSigAction* action,
                                  uint64_t stack_top, LinuxSigStack old_stack) {
    CPURISCVState* env = cpu_env(cpu);
    unsigned vlenb = riscv_has_ext(env, RVV) ? riscv_cpu_cfg(env)->vlenb : 0;
    size_t vector_size = vlenb ? offsetof(RISCVVectorContext, regs) + 32 * vlenb : 0;
    bool shadow = cpu_get_bcfien(env);
    size_t total_size = sizeof(RISCVRtFrame) + vector_size + (vlenb ? 8 : 0) + (shadow ? 16 : 0);
    uint64_t addr;
    if (!linux_user_signal_frame_address(stack_top, total_size, old_stack, &addr)) {
        return false;
    }
    uint64_t restorer = linux_user_sigtramp(cpu, trampoline, sizeof(trampoline));
    if (!restorer) {
        return false;
    }

    RISCVRtFrame frame = {
        .pc = cpu_to_le64(env->pc),
        .fcsr = cpu_to_le32((env->frm << 5) | riscv_cpu_get_fflags(env)),
    };
    linux_user_save_rt_prefix(cpu, &frame.prefix, sig, old_stack);
    for (unsigned i = 1; i < 32; ++i) {
        frame.regs[i - 1] = cpu_to_le64(env->gpr[i]);
    }
    for (unsigned i = 0; i < 32; ++i) {
        frame.fpr[i] = cpu_to_le64(env->fpr[i]);
    }
    if (vlenb) {
        uint64_t vector_addr = addr + sizeof(frame);
        RISCVVectorContext v = {
            .vstart = cpu_to_le64(env->vstart),
            .vl = cpu_to_le64(env->vl),
            .vtype = cpu_to_le64(env->vtype | ((uint64_t)env->vill << 63)),
            .vcsr = cpu_to_le64((env->vxrm << 1) | env->vxsat),
            .vlenb = cpu_to_le64(vlenb),
            .datap = cpu_to_le64(vector_addr + offsetof(RISCVVectorContext, regs)),
        };
        frame.magic = cpu_to_le32(RV_V_MAGIC);
        frame.size = cpu_to_le32(8 + vector_size);
        for (unsigned i = 0; i < 32 * vlenb / 8; ++i) {
            v.regs[i] = cpu_to_le64(env->vreg[i]);
        }
        if (!copy_to_user(cpu, vector_addr, &v, vector_size)) {
            return false;
        }
    }
    uint64_t next = addr + offsetof(RISCVRtFrame, magic) + (vlenb ? 8 + vector_size : 0);
    void* token = NULL;
    if (shadow) {
        uint64_t saved = env->ssp - 8;
        token = linux_user_shadow_lookup(cpu, saved, 8);
        if (!token || (saved & 7)) {
            return false;
        }
        if (!vlenb) {
            frame.magic = cpu_to_le32(RV_ZICFISS_MAGIC);
            frame.size = cpu_to_le32(16);
        } else {
            RISCVContextHeader hdr = {cpu_to_le32(RV_ZICFISS_MAGIC), cpu_to_le32(16)};
            if (!copy_to_user(cpu, next, &hdr, sizeof(hdr))) {
                return false;
            }
        }
        uint64_t pointer = cpu_to_le64(saved);
        if (!copy_to_user(cpu, next + 8, &pointer, 8)) {
            return false;
        }
        next += 16;
    }
    uint64_t end = 0;
    if (!copy_to_user(cpu, next, &end, 8) || !copy_to_user(cpu, addr, &frame, sizeof(frame))) {
        return false;
    }
    if (token) {
        stq_le_p(token, env->ssp);
        env->ssp -= 8;
        env->gpr[5] = restorer; /* Linux also initializes the alternate link register. */
    }
    env->gpr[1] = restorer;
    env->gpr[2] = addr;
    env->gpr[10] = sig;
    env->gpr[11] = addr;
    env->gpr[12] = addr + offsetof(LinuxRtFrame64, flags);
    env->pc = action->handler;
    env->load_res = UINT64_MAX;
    return true;
}

static bool restore_vector(CPURISCVState* env, uint64_t addr, unsigned size) {
    CPUState* cpu = env_cpu(env);
    unsigned vlenb = riscv_cpu_cfg(env)->vlenb;
    RISCVVectorContext v;
    const size_t header = offsetof(RISCVVectorContext, regs);
    const size_t vector_size = 32 * vlenb;
    if (!riscv_has_ext(env, RVV) || size != 8 + header + vector_size ||
        !copy_from_user(cpu, &v, addr, header) ||
        le64_to_cpu(v.vlenb) != vlenb ||
        !copy_from_user(cpu, v.regs, le64_to_cpu(v.datap), vector_size)) {
        return false;
    }
    uint64_t vtype = le64_to_cpu(v.vtype);
    uint64_t vl = le64_to_cpu(v.vl), vstart = le64_to_cpu(v.vstart);
    bool vill = vtype == (UINT64_C(1) << 63);
    unsigned vlmax = rvv_vlmax(riscv_cpu_cfg(env), vtype);
    if ((!vill && !vlmax) || vl > vlmax || vstart >= vlenb * 8) {
        return false;
    }
    env->vill = vill;
    env->vtype = vill ? 0 : vtype;
    env->vl = vl;
    env->vstart = vstart;
    env->vxrm = (le64_to_cpu(v.vcsr) >> 1) & 3;
    env->vxsat = le64_to_cpu(v.vcsr) & 1;
    for (unsigned i = 0; i < vector_size / 8; ++i) {
        env->vreg[i] = le64_to_cpu(v.regs[i]);
    }
    return true;
}

bool linux_user_arch_sigreturn(CPUState* cpu, bool legacy) {
    CPURISCVState* env = cpu_env(cpu);
    uint64_t sp = env->gpr[2];
    RISCVRtFrame frame;
    if (legacy || !cpu->runtime.user.signals || (sp & 15) ||
        sp > UINT64_MAX - sizeof(frame) - sizeof(RISCVVectorContext) - 24 ||
        !copy_from_user(cpu, &frame, sp, sizeof(frame))) {
        return false;
    }
    uint64_t next = sp + offsetof(RISCVRtFrame, magic);
    RISCVContextHeader hdr = {frame.magic, frame.size};
    void* token = NULL;
    uint64_t saved = 0;
    bool vector = false;
    if (frame.reserved[64]) {
        return false;
    }
    while (hdr.magic) {
        unsigned size = le32_to_cpu(hdr.size);
        switch (le32_to_cpu(hdr.magic)) {
        case RV_V_MAGIC:
            if (vector || !restore_vector(env, next + 8, size)) {
                return false;
            }
            vector = true;
            break;
        case RV_ZICFISS_MAGIC:
            if (token || !cpu_get_bcfien(env) || size != 16 ||
                !copy_from_user(cpu, &saved, next + 8, sizeof(saved))) {
                return false;
            }
            saved = le64_to_cpu(saved);
            token = linux_user_shadow_lookup(cpu, saved, 8);
            if (!token || (saved & 7) || ldq_le_p(token) != saved + 8) {
                return false;
            }
            break;
        default:
            return false;
        }
        next += size;
        if (!copy_from_user(cpu, &hdr, next, sizeof(hdr))) {
            return false;
        }
    }
    if (hdr.size || (cpu_get_bcfien(env) && !token)) {
        return false;
    }
    if (token) {
        stq_le_p(token, 0);
        env->ssp = saved + 8;
    }
    linux_user_restore_rt_prefix(cpu, &frame.prefix);
    for (unsigned i = 1; i < 32; ++i) {
        env->gpr[i] = le64_to_cpu(frame.regs[i - 1]);
    }
    for (unsigned i = 0; i < 32; ++i) {
        env->fpr[i] = le64_to_cpu(frame.fpr[i]);
    }
    uint32_t fcsr = le32_to_cpu(frame.fcsr);
    env->frm = (fcsr >> 5) & 7;
    riscv_cpu_set_fflags(env, fcsr & 31);
    env->pc = le64_to_cpu(frame.pc);
    return true;
}
