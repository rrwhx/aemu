#ifndef AEMU_LINUX_USER_SIGNAL_H
#define AEMU_LINUX_USER_SIGNAL_H

#include <stddef.h>
#include "linux-user/interp.h"

enum {
    LINUX_SA_SIGINFO = 4,
    LINUX_SA_RESTORER = 0x04000000,
    LINUX_SA_ONSTACK = 0x08000000,
    LINUX_SA_NODEFER = 0x40000000,
    LINUX_SA_RESETHAND = 0x80000000U,
    LINUX_SS_ONSTACK = 1,
    LINUX_SS_DISABLE = 2,
    LINUX_SS_AUTODISARM = 0x80000000U,
};

typedef struct LinuxSigAction {
    uint64_t handler, restorer, mask;
    uint32_t flags;
} LinuxSigAction;

typedef struct LinuxSigStack {
    uint64_t base, size;
    uint32_t flags;
} LinuxSigStack;

typedef struct LinuxSignalState {
    LinuxSigAction actions[64];
    LinuxSigStack altstack;
    uint64_t mask;
    uint64_t trampoline;
} LinuxSignalState;

/* Shared prefix of the AArch64, LoongArch64 and RISC-V64 realtime frames. */
typedef struct LinuxRtFrame64 {
    uint32_t signo, errno_value, code, info_padding;
    uint64_t address;
    uint8_t info_reserved[104];
    uint64_t flags, link, stack_base;
    uint32_t stack_flags, stack_padding;
    uint64_t stack_size, mask;
    uint8_t reserved[120];
    uint64_t context_padding;
} LinuxRtFrame64;

bool linux_user_setup_signal(struct CPUState* cpu);
int linux_user_sigaction(struct CPUState* cpu, unsigned sig, uint64_t act, uint64_t old,
                         uint64_t set_size, bool abi32);
int linux_user_sigprocmask(struct CPUState* cpu, unsigned how, uint64_t set, uint64_t old,
                           uint64_t set_size);
int linux_user_sigaltstack(struct CPUState* cpu, uint64_t set, uint64_t old, bool abi32);
#if defined(TARGET_I386) || defined(TARGET_X86_64)
size_t linux_user_x86_sigframe_size(const struct CPUState* cpu);
#endif
void linux_user_restore_sigmask(LinuxSignalState* s, uint64_t mask);
void linux_user_restore_sigstack(struct CPUState* cpu, LinuxSigStack stack, uint64_t limit);
uint64_t linux_user_sigtramp(struct CPUState* cpu, const uint8_t* code, size_t size);
bool linux_user_signal_frame_address(uint64_t top, size_t size, LinuxSigStack stack,
                                     uint64_t* address);
void linux_user_save_rt_prefix(struct CPUState* cpu, LinuxRtFrame64* frame, int sig,
                               LinuxSigStack stack);
void linux_user_restore_rt_prefix(struct CPUState* cpu, const LinuxRtFrame64* frame);

bool linux_user_arch_signal_frame(struct CPUState* cpu, int sig, const LinuxSigAction* action,
                                  uint64_t stack_top, LinuxSigStack old_stack);
bool linux_user_arch_sigreturn(struct CPUState* cpu, bool legacy);

#endif
