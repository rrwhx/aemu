/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Linux LoongArch signal context and FPU, LSX and LASX extension records. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/signal.h"
#include "linux-user/uaccess.h"
#include "target/loongarch/internals.h"
#include "target/loongarch/vec.h"

enum { FPU_MAGIC = 0x46505501,
       LSX_MAGIC = 0x53580001,
       LASX_MAGIC = 0x41535801,
       CONTEXT_HEADER_SIZE = 16,
       USED_FP = 1,
       CONTEXT_CAPACITY = 1120 };

typedef struct LoongRtFrame {
    LinuxRtFrame64 prefix;
    uint64_t pc, regs[32];
    uint32_t flags, padding;
} LoongRtFrame;

_Static_assert(sizeof(LoongRtFrame) == 0x240 && offsetof(LoongRtFrame, pc) == 0x130,
               "LoongArch realtime signal frame layout");

static const uint8_t trampoline[] = {0x0b, 0x2c, 0x82, 0x03, 0, 0, 0x2b, 0};

static uint64_t read_fcc(CPULoongArchState* env) {
    uint64_t value = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(env->cf); ++i) {
        value |= (uint64_t)env->cf[i] << (8 * i);
    }
    return value;
}

static void write_fcc(CPULoongArchState* env, uint64_t value) {
    for (unsigned i = 0; i < ARRAY_SIZE(env->cf); ++i) {
        env->cf[i] = (value >> (8 * i)) & 1;
    }
}

static unsigned available_regs(const CPULoongArchState* env) {
    return FIELD_EX32(env->cpucfg[2], CPUCFG2, LASX) ? 4 : FIELD_EX32(env->cpucfg[2], CPUCFG2, LSX) ? 2
                                                                                                    : 1;
}

static unsigned fpstate_size(unsigned words) {
    return QEMU_ALIGN_UP(32 * words * 8 + 12, MAX(words * 8, 16));
}

bool linux_user_arch_signal_frame(CPUState* cpu, int sig, const LinuxSigAction* action,
                                  uint64_t stack_top, LinuxSigStack old_stack) {
    CPULoongArchState* env = cpu_env(cpu);
    unsigned words = available_regs(env);
    size_t payload_size = fpstate_size(words);
    uint64_t top = stack_top & ~UINT64_C(15);
    if (top < payload_size + CONTEXT_HEADER_SIZE) {
        return false;
    }
    uint64_t payload = (top - CONTEXT_HEADER_SIZE - payload_size) & ~(uint64_t)(MAX(16, words * 8) - 1);
    size_t context_size = top - payload;
    uint64_t addr;
    if (!linux_user_signal_frame_address(top, sizeof(LoongRtFrame) + context_size + CONTEXT_HEADER_SIZE, old_stack, &addr)) {
        return false;
    }
    uint64_t restorer = linux_user_sigtramp(cpu, trampoline, sizeof(trampoline));
    if (!restorer) {
        return false;
    }

    LoongRtFrame frame = {.pc = cpu_to_le64(env->pc), .flags = cpu_to_le32(USED_FP)};
    linux_user_save_rt_prefix(cpu, &frame.prefix, sig, old_stack);
    for (unsigned i = 1; i < 32; ++i) {
        frame.regs[i] = cpu_to_le64(env->gpr[i]);
    }

    uint8_t extension[CONTEXT_CAPACITY] = {0};
    stl_le_p(extension, words == 4 ? LASX_MAGIC : words == 2 ? LSX_MAGIC
                                                             : FPU_MAGIC);
    stl_le_p(extension + 4, context_size);
    uint8_t* reg = extension + CONTEXT_HEADER_SIZE;
    for (unsigned i = 0; i < 32; ++i) {
        for (unsigned j = 0; j < words; ++j, reg += 8) {
            stq_le_p(reg, env->fpr[i].vreg.UD(j));
        }
    }
    stq_le_p(reg, read_fcc(env));
    stl_le_p(reg + 8, env->fcsr0);
    if (!copy_to_user(cpu, addr, &frame, sizeof(frame)) ||
        !copy_to_user(cpu, addr + sizeof(frame), extension, context_size + CONTEXT_HEADER_SIZE)) {
        return false;
    }
    env->gpr[1] = restorer;
    env->gpr[3] = addr;
    env->gpr[4] = sig;
    env->gpr[5] = addr;
    env->gpr[6] = addr + offsetof(LinuxRtFrame64, flags);
    env->pc = action->handler;
    return true;
}

bool linux_user_arch_sigreturn(CPUState* cpu, bool legacy) {
    CPULoongArchState* env = cpu_env(cpu);
    uint64_t sp = env->gpr[3];
    LoongRtFrame frame;
    uint8_t extension[CONTEXT_CAPACITY];
    if (legacy || !cpu->runtime.user.signals || (sp & 15) ||
        sp > UINT64_MAX - sizeof(frame) - sizeof(extension) ||
        !copy_from_user(cpu, &frame, sp, sizeof(frame)) ||
        !copy_from_user(cpu, extension, sp + sizeof(frame), CONTEXT_HEADER_SIZE)) {
        return false;
    }

    unsigned magic = ldl_le_p(extension), size = ldl_le_p(extension + 4);
    if (magic) {
        unsigned words = magic == LASX_MAGIC ? 4 : magic == LSX_MAGIC ? 2
                                               : magic == FPU_MAGIC   ? 1
                                                                      : 0;
        if (!words || words > available_regs(env) || (size & 15) ||
            size < CONTEXT_HEADER_SIZE + fpstate_size(words) ||
            size > sizeof(extension) - CONTEXT_HEADER_SIZE ||
            !copy_from_user(cpu, extension, sp + sizeof(frame), size + CONTEXT_HEADER_SIZE) ||
            ldq_le_p(extension + size)) {
            return false;
        }
        const uint8_t* reg = extension + CONTEXT_HEADER_SIZE;
        for (unsigned i = 0; i < 32; ++i) {
            for (unsigned j = 0; j < words; ++j, reg += 8) {
                env->fpr[i].vreg.UD(j) = ldq_le_p(reg);
            }
        }
        write_fcc(env, ldq_le_p(reg));
        env->fcsr0 = ldl_le_p(reg + 8) & env->fcsr0_mask;
        restore_fp_status(env);
    } else if (size) {
        return false;
    }

    linux_user_restore_rt_prefix(cpu, &frame.prefix);
    for (unsigned i = 1; i < 32; ++i) {
        env->gpr[i] = le64_to_cpu(frame.regs[i]);
    }
    env->lladdr = UINT64_MAX;
    env->pc = le64_to_cpu(frame.pc);
    return true;
}
