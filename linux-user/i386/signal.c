/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Linux x86 signal frame layouts, also used by QEMU linux-user/i386/signal.c. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "linux-user/mmap.h"
#include "linux-user/signal.h"
#include "linux-user/uaccess.h"
#include "target/i386/interp/insns.h"
#include "target/i386/interp/xstate.h"

#ifdef TARGET_X86_64
typedef uint64_t SigWord;
#define sig_word_from_cpu cpu_to_le64
#define sig_word_to_cpu le64_to_cpu
#else
typedef uint32_t SigWord;
#define sig_word_from_cpu cpu_to_le32
#define sig_word_to_cpu le32_to_cpu
#endif

#ifdef TARGET_X86_64
static const uint64_t shadow_signal_token = UINT64_C(1) << 63;

static bool save_signal_ssp(CPUState* cpu, uint64_t restorer) {
    CPUArchState* a = cpu_env(cpu);
    if (!x86_shadow_enabled(a)) {
        return true;
    }
    if (a->ssp < 16 || (a->ssp & 7)) {
        return false;
    }
    uint8_t* frame = linux_user_shadow_lookup(cpu, a->ssp - 16, 16);
    if (!frame) {
        return false;
    }
    stq_le_p(frame, restorer);
    stq_le_p(frame + 8, a->ssp | shadow_signal_token);
    a->ssp -= 16;
    return true;
}

static bool get_signal_ssp(CPUState* cpu, uint64_t* ssp) {
    *ssp = cpu_env(cpu)->ssp;
    if (!x86_shadow_enabled(cpu_env(cpu))) {
        return true;
    }
    const void* frame = linux_user_shadow_lookup(cpu, *ssp, 8);
    if (!frame || (*ssp & 7)) {
        return false;
    }
    uint64_t token = ldq_le_p(frame);
    if (!(token & shadow_signal_token)) {
        return false;
    }
    *ssp = token & ~shadow_signal_token;
    return !(*ssp & 7) && *ssp < (UINT64_C(1) << 47);
}
#endif

typedef struct X86SigContext {
#ifdef TARGET_I386
    uint32_t gs, fs, es, ds;
    uint32_t di, si, bp, sp, bx, dx, cx, ax;
    uint32_t trap, error, ip, cs, flags, sp_at_signal, ss, fpstate, oldmask, cr2;
#else
    uint64_t extended[8];
    uint64_t di, si, bp, bx, dx, ax, cx, sp;
    uint64_t ip, flags;
    uint16_t cs, gs, fs, ss;
    uint64_t error, trap, oldmask, cr2, fpstate, reserved[8];
#endif
} X86SigContext;

typedef struct X86UContext {
    SigWord flags, link;
    SigWord stack_base, stack_flags, stack_size;
    X86SigContext regs;
    uint8_t mask[8]; /* Both ABIs use an eight-byte kernel signal mask. */
} X86UContext;

typedef struct X86SigInfo {
    uint32_t signo, errno_value, code;
#ifdef TARGET_X86_64
    uint32_t padding;
#endif
    SigWord address;
    SigWord fault_padding;
    uint32_t pkey;
    uint8_t reserved[sizeof(SigWord) == 4 ? 104 : 92];
} X86SigInfo;

typedef struct X86RtFrame {
    SigWord restorer;
#ifdef TARGET_I386
    uint32_t sig, pinfo, puc;
    X86SigInfo info;
    X86UContext uc;
    uint8_t retcode[8];
#else
    X86UContext uc;
    X86SigInfo info;
#endif
} X86RtFrame;

#ifdef TARGET_I386
typedef struct X86LegacyFrame {
    uint32_t restorer, sig;
    X86SigContext regs;
    uint8_t legacy_fpstate[624]; /* Historical ABI padding before the high mask word. */
    uint32_t high_mask;
    uint8_t retcode[8];
} X86LegacyFrame;

_Static_assert(sizeof(X86SigContext) == 88 && sizeof(X86UContext) == 116, "i386 signal context");
_Static_assert(sizeof(X86LegacyFrame) == 732 && sizeof(X86RtFrame) == 268, "i386 signal frame");

static const uint8_t trampolines[] = {
    0x58,
    0xb8,
    119,
    0,
    0,
    0,
    0xcd,
    0x80, /* Legacy return skips the signal argument. */
    0xb8,
    173,
    0,
    0,
    0,
    0xcd,
    0x80,
    0,
};
enum { FPSTATE_PREFIX = 112 };

static uint64_t i386_sigtramp(CPUState* cpu, bool legacy) {
    uint64_t addr = linux_user_sigtramp(cpu, trampolines, sizeof(trampolines));
    return addr && !legacy ? addr + 8 : addr;
}
#else
enum { FPSTATE_PREFIX = 0 };
_Static_assert(sizeof(X86SigContext) == 256 && sizeof(X86UContext) == 304, "x86-64 signal context");
_Static_assert(sizeof(X86RtFrame) == 440, "x86-64 signal frame");
#endif
_Static_assert(sizeof(X86SigInfo) == 128, "x86 siginfo");

enum { FPSTATE_MAGIC1 = 0x46505853,
       FPSTATE_MAGIC2 = 0x46505845,
       FPSTATE_SW_OFFSET = 464 };

static uint64_t signal_xfeatures(const CPUArchState* a) {
    uint64_t features = a->cr[4] & X86_CR4_OSXSAVE ? a->xcr0 : 0;
#ifdef TARGET_X86_64
    features &= ~x86_xfd_disabled(a);
#endif
    return features;
}

size_t linux_user_x86_sigframe_size(const CPUState* cpu) {
    /* Include the XSAVE marker and worst-case padding at both alignments. */
    const CPUArchState* a = cpu_env(cpu);
    uint64_t xfeatures = x86_has(a, X86_FEAT_XSAVE) ? x86_supported_xcr0(a) : 0;
    unsigned fp_size = xfeatures ? x86_xsave_size(xfeatures) + 4 : X86_XSAVE_HEADER;
    size_t frame = sizeof(X86RtFrame);
#ifdef TARGET_I386
    frame = MAX(frame, sizeof(X86LegacyFrame));
#endif
    return ROUND_UP(frame + FPSTATE_PREFIX + fp_size + 63 + 15, 16);
}

static void save_fpstate(CPUState* cpu, uint64_t addr, unsigned size) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t features = signal_xfeatures(a);
    uint64_t fx = addr + FPSTATE_PREFIX;
#ifdef TARGET_I386
    x86_legacy_fpstate_transfer(cpu, addr, false);
    cpu_st(cpu, addr + 108, 2, a->fsw);
    cpu_st(cpu, addr + 110, 2, 0);
#endif
    if (features) {
        x86_xstate_transfer(cpu, fx, features, a->long_mode, X86_XSAVEOPT);
        uint64_t sw = fx + FPSTATE_SW_OFFSET;
        cpu_st(cpu, sw, 4, FPSTATE_MAGIC1);
        cpu_st(cpu, sw + 4, 4, FPSTATE_PREFIX + size + 4);
        cpu_st(cpu, sw + 8, 8, features);
        cpu_st(cpu, sw + 16, 4, size);
        cpu_st(cpu, fx + size, 4, FPSTATE_MAGIC2);
    } else {
        x86_fxstate_transfer(cpu, fx, a->long_mode, false);
    }
}

static bool restore_fpstate(CPUState* cpu, uint64_t addr) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t supported = signal_xfeatures(a);
    uint64_t fx = addr + FPSTATE_PREFIX;
    uint8_t fp[X86_XSAVE_HEADER + FPSTATE_PREFIX];
    if (fx < addr || fx & 15 || !copy_from_user(cpu, fp, addr, sizeof(fp)) ||
        (ldl_le_p(fp + FPSTATE_PREFIX + 24) & ~0xffffU)) {
        return false;
    }

    const uint8_t* sw = fp + FPSTATE_PREFIX + FPSTATE_SW_OFFSET;
    if (supported && ldl_le_p(sw) == FPSTATE_MAGIC1) {
        uint32_t size = ldl_le_p(sw + 16);
        uint64_t features = ldq_le_p(sw + 8) & supported;
        uint64_t reserved[3];
        uint32_t end;
        if ((fx & 63) || size < x86_xsave_size(features) ||
            size > x86_xsave_size(supported) || fx > UINT64_MAX - size - 4 ||
            !linux_user_host(cpu, fx, size + 4, PROT_READ) ||
            !copy_from_user(cpu, &end, fx + size, sizeof(end))) {
            return false;
        }
        if (le32_to_cpu(end) == FPSTATE_MAGIC2) {
            if (!copy_from_user(cpu, reserved, fx + X86_XSAVE_HEADER, sizeof(reserved)) ||
                (le64_to_cpu(reserved[0]) & ~features) || reserved[1] || reserved[2]) {
                return false;
            }
            x86_xstate_transfer(cpu, fx, supported, a->long_mode, X86_XRSTOR);
            goto restored;
        }
    }
    x86_fxstate_transfer(cpu, fx, a->long_mode, true);
    if (supported & X86_XSTATE_PKRU) {
        x86_write_pkru(cpu, 0);
    }
restored:
#ifdef TARGET_I386
    x86_legacy_fpstate_transfer(cpu, addr, true);
#endif
    return true;
}

static void save_context(CPUState* cpu, X86SigContext* regs, uint64_t fpstate, uint64_t mask) {
    CPUArchState* a = cpu_env(cpu);
    const LinuxUserFault* fault = &cpu->runtime.user.fault;
    *regs = (X86SigContext){
        .di = sig_word_from_cpu(a->gpr[R_DI]),
        .si = sig_word_from_cpu(a->gpr[R_SI]),
        .bp = sig_word_from_cpu(a->gpr[R_BP]),
        .sp = sig_word_from_cpu(a->gpr[R_SP]),
        .bx = sig_word_from_cpu(a->gpr[R_BX]),
        .dx = sig_word_from_cpu(a->gpr[R_DX]),
        .cx = sig_word_from_cpu(a->gpr[R_CX]),
        .ax = sig_word_from_cpu(a->gpr[R_AX]),
        .trap = sig_word_from_cpu(fault->trap),
        .error = sig_word_from_cpu(fault->error),
        .ip = sig_word_from_cpu(cpu_env(cpu)->pc),
        .flags = sig_word_from_cpu(a->flags),
        .fpstate = sig_word_from_cpu(fpstate),
        .oldmask = sig_word_from_cpu(mask),
        .cr2 = sig_word_from_cpu(a->cr[2]),
#ifdef TARGET_I386
        .gs = cpu_to_le32(a->seg[S_GS].selector),
        .fs = cpu_to_le32(a->seg[S_FS].selector),
        .es = cpu_to_le32(a->seg[S_ES].selector),
        .ds = cpu_to_le32(a->seg[S_DS].selector),
        .cs = cpu_to_le32(a->seg[S_CS].selector),
        .ss = cpu_to_le32(a->seg[S_SS].selector),
        .sp_at_signal = cpu_to_le32(a->gpr[R_SP]),
#else
        .cs = cpu_to_le16(a->seg[S_CS].selector),
        .ss = cpu_to_le16(a->seg[S_SS].selector),
#endif
    };
#ifdef TARGET_X86_64
    for (unsigned i = 0; i < 8; ++i) {
        regs->extended[i] = cpu_to_le64(a->gpr[8 + i]);
    }
#endif
}

bool linux_user_arch_signal_frame(CPUState* cpu, int sig, const LinuxSigAction* action,
                                  uint64_t stack_top, LinuxSigStack old_stack) {
    CPUArchState* a = cpu_env(cpu);
    LinuxSignalState* state = cpu->runtime.user.signals;
    const LinuxUserFault* fault = &cpu->runtime.user.fault;
    unsigned frame_size = sizeof(X86RtFrame);
    uint64_t restorer = action->flags & LINUX_SA_RESTORER ? action->restorer : 0;
#ifdef TARGET_I386
    bool legacy = !(action->flags & LINUX_SA_SIGINFO);
    frame_size = legacy ? sizeof(X86LegacyFrame) : sizeof(X86RtFrame);
    if (!restorer) {
        restorer = i386_sigtramp(cpu, legacy);
    }
#endif
    uint64_t features = signal_xfeatures(a);
    unsigned fp_size = features ? x86_xsave_size(features) : X86_XSAVE_HEADER;
    unsigned fp_total = fp_size + (features ? 4 : 0);
    unsigned word = sizeof(SigWord);
    if (!restorer || stack_top < fp_total + FPSTATE_PREFIX + frame_size + 64 + 16) {
        return false;
    }
    uint64_t fx = (stack_top - fp_total) & ~UINT64_C(63);
    uint64_t fpstate = fx - FPSTATE_PREFIX;
    uint64_t frame_addr = ((fpstate - frame_size + word) & ~UINT64_C(15)) - word;
    if (!(old_stack.flags & LINUX_SS_DISABLE) && stack_top > old_stack.base &&
        stack_top - old_stack.base <= old_stack.size && frame_addr < old_stack.base) {
        return false;
    }

    /* Initialize all reserved words and verify the complete guest frame range. */
    uint8_t zero[FPSTATE_PREFIX + X86_XSAVE_AREA_SIZE + 4];
    memset(zero, 0, FPSTATE_PREFIX + fp_total);
    if (!linux_user_host(cpu, fpstate, FPSTATE_PREFIX + fp_total, PROT_READ | PROT_WRITE) ||
        !copy_to_user(cpu, fpstate, zero, FPSTATE_PREFIX + fp_total)) {
        return false;
    }
    if (fault->trap == 14) {
        a->cr[2] = fault->address;
    }
#ifdef TARGET_I386
    if (legacy) {
        X86LegacyFrame frame = {.restorer = cpu_to_le32(restorer), .sig = cpu_to_le32(sig), .high_mask = cpu_to_le32(state->mask >> 32)};
        memcpy(frame.retcode, trampolines, sizeof(frame.retcode));
        save_context(cpu, &frame.regs, fpstate, state->mask);
        if (!copy_to_user(cpu, frame_addr, &frame, sizeof(frame))) {
            return false;
        }
        a->gpr[R_AX] = sig;
        a->gpr[R_DX] = a->gpr[R_CX] = 0;
    } else
#endif
    {
        X86RtFrame frame = {
            .restorer = sig_word_from_cpu(restorer),
            .uc = {
                .flags = sig_word_from_cpu(features != 0),
                .stack_base = sig_word_from_cpu(old_stack.base),
                .stack_flags = sig_word_from_cpu(old_stack.flags),
                .stack_size = sig_word_from_cpu(old_stack.size),
            },
            .info = {.signo = cpu_to_le32(sig), .code = cpu_to_le32(fault->code), .address = sig_word_from_cpu(fault->address), .pkey = cpu_to_le32(fault->pkey)},
        };
        uint64_t pinfo = frame_addr + offsetof(X86RtFrame, info);
        uint64_t puc = frame_addr + offsetof(X86RtFrame, uc);
#ifdef TARGET_I386
        frame.sig = cpu_to_le32(sig);
        frame.pinfo = cpu_to_le32(pinfo);
        frame.puc = cpu_to_le32(puc);
        memcpy(frame.retcode, trampolines + 8, sizeof(frame.retcode));
#endif
        save_context(cpu, &frame.uc.regs, fpstate, state->mask);
        stq_le_p(frame.uc.mask, state->mask);
        if (!copy_to_user(cpu, frame_addr, &frame, sizeof(frame))) {
            return false;
        }
#ifdef TARGET_I386
        a->gpr[R_AX] = sig;
        a->gpr[R_DX] = pinfo;
        a->gpr[R_CX] = puc;
#else
        a->gpr[R_AX] = 0;
        a->gpr[R_DI] = sig;
        a->gpr[R_SI] = pinfo;
        a->gpr[R_DX] = puc;
#endif
    }
    save_fpstate(cpu, fpstate, fp_size);
#ifdef TARGET_X86_64
    if (!save_signal_ssp(cpu, restorer)) {
        return false;
    }
    if (x86_has(a, X86_FEAT_PKU)) {
        x86_write_pkru(cpu, X86_PKRU_LINUX_DEFAULT);
    }
    if (x86_has(a, X86_FEAT_AMX_TILE)) {
        x86_amx_reset(a);
    }
#endif
    a->gpr[R_SP] = frame_addr;
    a->flags &= ~(TF | DF | (1U << 16)); /* A handler starts with TF, DF and RF clear. */
    cpu_env(cpu)->pc = action->handler;
    return true;
}

static bool restore_context(CPUState* cpu, const X86SigContext* regs) {
    CPUArchState* a = cpu_env(cpu);
    uint64_t fpstate = sig_word_to_cpu(regs->fpstate);
#ifdef TARGET_I386
    unsigned cs = le32_to_cpu(regs->cs) & 0xffff;
    unsigned ss = le32_to_cpu(regs->ss) & 0xffff;
#else
    unsigned cs = le16_to_cpu(regs->cs);
    unsigned ss = le16_to_cpu(regs->ss);
#endif
    if ((cs | 3) != a->seg[S_CS].selector || (ss | 3) != a->seg[S_SS].selector ||
        (fpstate && !restore_fpstate(cpu, fpstate))) {
        return false;
    }
#ifdef TARGET_I386
    x86_set_segment(cpu, S_FS, le32_to_cpu(regs->fs));
    x86_set_segment(cpu, S_GS, le32_to_cpu(regs->gs));
    x86_set_segment(cpu, S_DS, le32_to_cpu(regs->ds));
    x86_set_segment(cpu, S_ES, le32_to_cpu(regs->es));
#else
    for (unsigned i = 0; i < 8; ++i) {
        a->gpr[8 + i] = le64_to_cpu(regs->extended[i]);
    }
#endif
    a->gpr[R_DI] = sig_word_to_cpu(regs->di);
    a->gpr[R_SI] = sig_word_to_cpu(regs->si);
    a->gpr[R_BP] = sig_word_to_cpu(regs->bp);
    a->gpr[R_SP] = sig_word_to_cpu(regs->sp);
    a->gpr[R_BX] = sig_word_to_cpu(regs->bx);
    a->gpr[R_DX] = sig_word_to_cpu(regs->dx);
    a->gpr[R_CX] = sig_word_to_cpu(regs->cx);
    a->gpr[R_AX] = sig_word_to_cpu(regs->ax);
    /* Linux permits the arithmetic, direction, trace and alignment flags. */
    const unsigned fix_flags = 0x40dd5;
    a->flags = (a->flags & ~fix_flags) | (sig_word_to_cpu(regs->flags) & fix_flags);
    cpu_env(cpu)->pc = sig_word_to_cpu(regs->ip);
    return true;
}

bool linux_user_arch_sigreturn(CPUState* cpu, bool legacy) {
    LinuxSignalState* s = cpu->runtime.user.signals;
    uint64_t sp = cpu_env(cpu)->gpr[R_SP];
    if (!s || sp < (legacy ? 8 : sizeof(SigWord))) {
        return false;
    }
    if (legacy) {
#ifdef TARGET_I386
        X86LegacyFrame frame;
        if (!copy_from_user(cpu, &frame, sp - 8, sizeof(frame)) ||
            !restore_context(cpu, &frame.regs)) {
            return false;
        }
        linux_user_restore_sigmask(s, le32_to_cpu(frame.regs.oldmask) |
                                          ((uint64_t)le32_to_cpu(frame.high_mask) << 32));
        return true;
#else
        return false;
#endif
    }
    X86RtFrame frame;
#ifdef TARGET_X86_64
    uint64_t ssp;
    if (!get_signal_ssp(cpu, &ssp)) {
        return false;
    }
#endif
    if (!copy_from_user(cpu, &frame, sp - sizeof(SigWord), sizeof(frame)) ||
        !restore_context(cpu, &frame.uc.regs)) {
        return false;
    }
#ifdef TARGET_X86_64
    cpu_env(cpu)->ssp = ssp;
#endif
    linux_user_restore_sigmask(s, ldq_le_p(frame.uc.mask));
    linux_user_restore_sigstack(cpu, (LinuxSigStack){
                                         .base = sig_word_to_cpu(frame.uc.stack_base),
                                         .size = sig_word_to_cpu(frame.uc.stack_size),
                                         .flags = sig_word_to_cpu(frame.uc.stack_flags),
                                     },
                                (SigWord)-1);
    return true;
}
