#ifdef TARGET_I386
#include "i386/vm86.h"
#endif
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "exec/target.h"
#include "linux-user/mmap.h"
#include "linux-user/signal.h"
#include "linux-user/uaccess.h"

#if defined(TARGET_AARCH64)
enum { MIN_SIGSTACK = 5120 };
#elif defined(TARGET_LOONGARCH64)
enum { MIN_SIGSTACK = 4096 };
#else
enum { MIN_SIGSTACK = 2048 };
#endif

static uint64_t signal_bit(unsigned sig) {
    return UINT64_C(1) << (sig - 1);
}

static LinuxSignalState* signal_state(CPUState* cpu) {
    LinuxUserState* u = &cpu->runtime.user;
    if (!u->signals) {
        u->signals = calloc(1, sizeof(*u->signals));
        if (u->signals) {
            u->signals->altstack.flags = LINUX_SS_DISABLE;
        }
    }
    return u->signals;
}

static bool on_stack(LinuxSigStack stack, uint64_t sp) {
    return !(stack.flags & LINUX_SS_DISABLE) && sp > stack.base &&
           sp - stack.base <= stack.size;
}

static LinuxSigStack current_stack(LinuxSigStack stack, uint64_t sp) {
    if (!(stack.flags & LINUX_SS_AUTODISARM) && on_stack(stack, sp)) {
        stack.flags |= LINUX_SS_ONSTACK;
    }
    return stack;
}

void linux_user_restore_sigmask(LinuxSignalState* s, uint64_t mask) {
    s->mask = mask & ~(signal_bit(SIGKILL) | signal_bit(SIGSTOP));
}

static size_t min_sigstack_size(const CPUState* cpu) {
#ifdef TARGET_X86_64
    if (cpu_env(cpu)->tiledata_permitted) {
        return linux_user_x86_sigframe_size(cpu);
    }
#endif
    return MIN_SIGSTACK;
}

void linux_user_restore_sigstack(CPUState* cpu, LinuxSigStack stack, uint64_t limit) {
    LinuxSignalState* s = cpu->runtime.user.signals;
    stack.flags &= ~LINUX_SS_ONSTACK;
    if (stack.flags == LINUX_SS_DISABLE) {
        s->altstack = (LinuxSigStack){.flags = LINUX_SS_DISABLE};
    } else if (!(stack.flags & ~LINUX_SS_AUTODISARM) && stack.size >= min_sigstack_size(cpu) &&
               stack.base <= limit && stack.size <= limit - stack.base) {
        s->altstack = stack;
    }
}

uint64_t linux_user_sigtramp(CPUState* cpu, const uint8_t* code, size_t size) {
    LinuxSignalState* s = cpu->runtime.user.signals;
    if (!s->trampoline) {
        size_t page = linux_user_page_size(cpu);
        int64_t addr = linux_user_mmap(cpu, 0, page, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (addr < 0) {
            return 0;
        }
        if (!copy_to_user(cpu, addr, code, size) ||
            linux_user_mprotect(cpu, addr, page, PROT_READ | PROT_EXEC)) {
            linux_user_munmap(cpu, addr, page);
            return 0;
        }
        s->trampoline = addr;
    }
    return s->trampoline;
}

bool linux_user_signal_frame_address(uint64_t top, size_t size, LinuxSigStack stack,
                                     uint64_t* address) {
    if (top < size) {
        return false;
    }
    *address = (top - size) & ~UINT64_C(15);
    return !on_stack(stack, top) || *address >= stack.base;
}

_Static_assert(sizeof(LinuxRtFrame64) == 304 && offsetof(LinuxRtFrame64, flags) == 128,
               "Linux realtime frame prefix");

void linux_user_save_rt_prefix(CPUState* cpu, LinuxRtFrame64* frame, int sig,
                               LinuxSigStack stack) {
    LinuxUserState* u = &cpu->runtime.user;
    *frame = (LinuxRtFrame64){
        .signo = cpu_to_le32(sig),
        .code = cpu_to_le32(u->fault.code),
        .address = cpu_to_le64(u->fault.address),
        .stack_base = cpu_to_le64(stack.base),
        .stack_flags = cpu_to_le32(stack.flags),
        .stack_size = cpu_to_le64(stack.size),
        .mask = cpu_to_le64(u->signals->mask),
    };
}

void linux_user_restore_rt_prefix(CPUState* cpu, const LinuxRtFrame64* frame) {
    LinuxSignalState* s = cpu->runtime.user.signals;
    linux_user_restore_sigmask(s, le64_to_cpu(frame->mask));
    linux_user_restore_sigstack(cpu, (LinuxSigStack){
                                         .base = le64_to_cpu(frame->stack_base),
                                         .size = le64_to_cpu(frame->stack_size),
                                         .flags = le32_to_cpu(frame->stack_flags),
                                     },
                                UINT64_MAX);
}

int linux_user_sigaction(CPUState* cpu, unsigned sig, uint64_t act, uint64_t old,
                         uint64_t set_size, bool abi32) {
    uint8_t data[32] = {0};
    LinuxSigAction next = {0};
    if (set_size != 8 || sig < 1 || sig > 64 || (act && (sig == SIGKILL || sig == SIGSTOP))) {
        return -EINVAL;
    }
    LinuxSignalState* s = signal_state(cpu);
    if (!s) {
        return -ENOMEM;
    }
    unsigned width = abi32 ? 4 : 8;
#if defined(TARGET_RISCV64) || defined(TARGET_LOONGARCH64)
    bool has_restorer = false;
#else
    bool has_restorer = true;
#endif
    unsigned mask_offset = (has_restorer ? 3 : 2) * width;
    unsigned size = mask_offset + 8;
    if (act) {
        if (!copy_from_user(cpu, data, act, size)) {
            return -EFAULT;
        }
        next.handler = ldn_le_p(data, width);
        next.flags = ldn_le_p(data + width, width);
        if (has_restorer) {
            next.restorer = ldn_le_p(data + 2 * width, width);
        }
        next.mask = ldq_le_p(data + mask_offset);
    }
    LinuxSigAction* slot = &s->actions[sig - 1];
    if (old) {
        stn_le_p(data, width, slot->handler);
        stn_le_p(data + width, width, slot->flags);
        if (has_restorer) {
            stn_le_p(data + 2 * width, width, slot->restorer);
        }
        stq_le_p(data + mask_offset, slot->mask);
        if (!copy_to_user(cpu, old, data, size)) {
            return -EFAULT;
        }
    }
    if (act) {
        *slot = next;
    }
    return 0;
}

int linux_user_sigprocmask(CPUState* cpu, unsigned how, uint64_t set, uint64_t old,
                           uint64_t set_size) {
    if (set_size != 8 || (set && how > 2)) {
        return -EINVAL;
    }
    LinuxSignalState* s = signal_state(cpu);
    if (!s) {
        return -ENOMEM;
    }
    uint64_t data;
    uint64_t next = s->mask;
    if (set) {
        if (!copy_from_user(cpu, &data, set, sizeof(data))) {
            return -EFAULT;
        }
        uint64_t requested = le64_to_cpu(data);
        next = how == 0 ? next | requested : how == 1 ? next & ~requested
                                                      : requested;
    }
    data = cpu_to_le64(s->mask);
    if (old && !copy_to_user(cpu, old, &data, sizeof(data))) {
        return -EFAULT;
    }
    linux_user_restore_sigmask(s, next);
    return 0;
}

int linux_user_sigaltstack(CPUState* cpu, uint64_t set, uint64_t old, bool abi32) {
    LinuxSignalState* s = signal_state(cpu);
    if (!s) {
        return -ENOMEM;
    }
    uint8_t data[24] = {0};
    unsigned width = abi32 ? 4 : 8;
    uint64_t sp = linux_user_untag_address(cpu, interp_gprs(cpu)[interp_target.sp_reg]);
    LinuxSigStack previous = current_stack(s->altstack, sp);
    LinuxSigStack next;
    if (set) {
        if (previous.flags & LINUX_SS_ONSTACK) {
            return -EPERM;
        }
        if (!copy_from_user(cpu, data, set, 3 * width)) {
            return -EFAULT;
        }
        next.base = ldn_le_p(data, width);
        next.flags = ldl_le_p(data + width);
        next.size = ldn_le_p(data + 2 * width, width);
        if (next.flags == LINUX_SS_DISABLE) {
            next.base = next.size = 0;
        } else if (next.flags & ~LINUX_SS_AUTODISARM) {
            return -EINVAL;
        } else if (next.size < min_sigstack_size(cpu)) {
            return -ENOMEM;
        } else if (next.size > (abi32 ? UINT32_MAX : UINT64_MAX) - next.base) {
            return -EINVAL;
        }
    }
    if (old) {
        stn_le_p(data, width, previous.base);
        stn_le_p(data + width, width, previous.flags);
        stn_le_p(data + 2 * width, width, previous.size);
        if (!copy_to_user(cpu, old, data, 3 * width)) {
            return -EFAULT;
        }
    }
    if (set) {
        s->altstack = next;
    }
    return 0;
}

bool linux_user_setup_signal(CPUState* cpu) {
    LinuxUserState* u = &cpu->runtime.user;
    LinuxSignalState* s = u->signals;
    unsigned sig = cpu->runtime.stop_detail;
    if (u->setting_signal_frame) {
        cpu->runtime.stop_detail = SIGSEGV;
        return false;
    }
    if (!s || sig < 1 || sig > 64 || (s->mask & signal_bit(sig))) {
        return false;
    }
    const LinuxSigAction* action = &s->actions[sig - 1];
    if (action->handler <= 1) {
        return false; /* A synchronous CPU fault needs a handler or terminates. */
    }
#ifdef TARGET_I386
    if (u->vm86) {
        linux_user_vm86_leave(cpu, 0);
    }
#endif
    uint64_t sp = linux_user_untag_address(cpu, interp_gprs(cpu)[interp_target.sp_reg]);
    LinuxSigStack stack = current_stack(s->altstack, sp);
    bool switch_stack = (action->flags & LINUX_SA_ONSTACK) &&
                        !(stack.flags & (LINUX_SS_DISABLE | LINUX_SS_ONSTACK));
    if (switch_stack) {
        sp = stack.base + stack.size;
#ifdef TARGET_X86_64
    } else if (sp >= 128) {
        sp -= 128; /* Preserve the x86-64 red zone. */
#endif
    }
    u->setting_signal_frame = true;
    bool built = linux_user_arch_signal_frame(cpu, sig, action, sp, stack);
    u->setting_signal_frame = false;
    if (!built) {
        cpu->runtime.stop_detail = SIGSEGV;
        return false;
    }
    if (stack.flags & LINUX_SS_AUTODISARM) {
        s->altstack = (LinuxSigStack){.flags = LINUX_SS_DISABLE};
    }
    linux_user_restore_sigmask(s, s->mask | action->mask |
                                      ((action->flags & LINUX_SA_NODEFER) ? 0 : signal_bit(sig)));
    if (action->flags & LINUX_SA_RESETHAND) {
        s->actions[sig - 1].handler = 0;
    }
    return true;
}
