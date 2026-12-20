#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "exec/interp-runtime.h"
#include "linux-user/arch-syscall.h"
#include "linux-user/mmap.h"
#include "linux-user/uaccess.h"
#include "exec/target.h"
#include "linux-user/signal.h"
#include "qemu/emu-utils.h"

#include <endian.h>
#include <errno.h>
#include <sys/resource.h>

int linux_user_modify_ldt(CPUState* cpu, unsigned function, uint64_t address, uint64_t size) {
    LinuxUserState* user = &cpu->runtime.user;
    switch (function) {
    case 0:
        if (!user->ldt) {
            return 0;
        }
        size = MIN(size, X86_LDT_ENTRIES * sizeof(*user->ldt));
        return copy_to_user(cpu, address, user->ldt, size) ? (int)size : -EFAULT;
    case 2: {
        uint8_t empty[128] = {0};
        size = MIN(size, interp_target.word_bits == 32 ? 40 : sizeof(empty));
        return copy_to_user(cpu, address, empty, size) ? (int)size : -EFAULT;
    }
    case 1:
    case 0x11:
        break;
    default:
        return -ENOSYS;
    }

    uint32_t input[4];
    if (size != sizeof(input)) {
        return -EINVAL;
    }
    if (!copy_from_user(cpu, input, address, sizeof(input))) {
        return -EFAULT;
    }
    uint32_t index = le32toh(input[0]), base = le32toh(input[1]), limit = le32toh(input[2]);
    unsigned flags = le32toh(input[3]) & 0x7f, contents = (flags >> 1) & 3;
    bool legacy = function == 1;
    if (index >= X86_LDT_ENTRIES || (contents == 3 && (legacy || !(flags & 0x20)))) {
        return -EINVAL;
    }
    uint64_t descriptor = 0;
    if (base || limit || (!legacy && flags != 0x28)) {
        unsigned access = 0x71 | (contents << 2) | ((flags & 8) ? 0 : 2) |
                          ((flags & 0x20) ? 0 : 0x80);
        unsigned attributes = (flags & 1 ? 4 : 0) | (flags & 0x10 ? 8 : 0) |
                              (!legacy && (flags & 0x40) ? 1 : 0);
        descriptor = (limit & 0xffff) | ((uint64_t)(base & 0xffffff) << 16) |
                     ((uint64_t)access << 40) | ((uint64_t)(limit & 0xf0000) << 32) |
                     ((uint64_t)attributes << 52) | ((uint64_t)(base & 0xff000000) << 32);
    }
    if (!user->ldt) {
        user->ldt = calloc(X86_LDT_ENTRIES, sizeof(*user->ldt));
        if (!user->ldt) {
            return -ENOMEM;
        }
    }
    user->ldt[index] = htole64(descriptor);
    return 0;
}

/* Linux i386 struct user_desc, installed in GDT entries 6 through 8. */
int linux_user_set_thread_area(CPUState* cpu, uint64_t addr) {
    CPUArchState* arch = cpu_env(cpu);
    uint32_t desc[4];
    if (!copy_from_user(cpu, desc, addr, sizeof(desc))) {
        return -EFAULT;
    }
    uint32_t index = le32toh(desc[0]);
    uint32_t base = le32toh(desc[1]);
    uint32_t limit = le32toh(desc[2]) & 0xfffff;
    uint32_t flags = le32toh(desc[3]) & 0x7f;
    unsigned contents = (flags >> 1) & 3;
    bool empty = !base && !limit && (flags == 0 || flags == 0x28);
    if (!empty && (!(flags & 1) || (flags & 0x20) || contents > 1)) {
        return -EINVAL;
    }
    if (index == UINT32_MAX) {
        index = 6;
        while (index < 9 && arch->user_tls[index - 6].attr) {
            index++;
        }
        if (index == 9) {
            return -ESRCH;
        }
        uint32_t guest_index = htole32(index);
        if (!copy_to_user(cpu, addr, &guest_index, sizeof(guest_index))) {
            return -EFAULT;
        }
    } else if (index < 6 || index > 8) {
        return -EINVAL;
    }
    X86Segment seg = {0};
    if (!empty) {
        seg.base = base;
        seg.limit = flags & 0x10 ? (limit << 12) | 4095 : limit;
        seg.attr = 0x40f1 | (contents << 2) | ((flags & 8) ? 0 : 2) |
                   ((flags & 0x10) ? 0x8000 : 0) | ((flags & 0x40) ? 0x1000 : 0);
    }
    arch->user_tls[index - 6] = seg;
    seg.selector = (index << 3) | 3;
    for (unsigned i = 0; i < 6; i++) {
        if (arch->seg[i].selector == seg.selector) {
            arch->seg[i] = seg;
            if (i == S_FS) {
                arch->fs_base = seg.base;
            }
            if (i == S_GS) {
                arch->gs_base = seg.base;
            }
        }
    }
    return 0;
}

#ifdef TARGET_X86_64
static int64_t arch_shadow_stack(CPUState* cpu, uint64_t command, uint64_t value) {
    CPUArchState* a = cpu_env(cpu);
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    enum { SHSTK = 1,
           WRSS = 2 };
    uint64_t features = a->cet_control[1] & (SHSTK | WRSS);
    if (command == 0x5005) { /* ARCH_SHSTK_STATUS */
        uint64_t status = cpu_to_le64(features);
        return copy_to_user(cpu, value, &status, sizeof(status)) ? 0 : -EFAULT;
    }
    if (command == 0x5003) { /* ARCH_SHSTK_LOCK */
        mem->shadow_stack_locked |= value;
        return 0;
    }
    if (value & mem->shadow_stack_locked) {
        return -EPERM;
    }
    if ((value != SHSTK && value != WRSS) || command == 0x5004) {
        return -EINVAL;
    }
    if (!x86_has(a, X86_FEAT_CET_SHSTK)) {
        return -EOPNOTSUPP;
    }
    bool enable = command == 0x5001;
    if (value == WRSS) {
        if (!(features & SHSTK)) {
            return -EPERM;
        }
        a->cet_control[1] = (a->cet_control[1] & ~(uint64_t)WRSS) | (enable ? WRSS : 0);
    } else if (enable && !(features & SHSTK)) {
        struct rlimit stack;
        if (getrlimit(RLIMIT_STACK, &stack) < 0) {
            return -errno;
        }
        uint64_t size = ROUND_UP(MIN((uint64_t)stack.rlim_cur, UINT64_C(1) << 32), mem->page_size);
        int status = linux_user_alloc_shadow_stack(cpu, size, &a->ssp);
        if (status) {
            return status;
        }
        a->cet_control[1] |= SHSTK;
    } else if (!enable && (features & SHSTK)) {
        int status = linux_user_free_shadow_stack(cpu, &a->ssp);
        if (status) {
            return status;
        }
        a->cet_control[1] &= ~(uint64_t)(SHSTK | WRSS);
    }
    return 0;
}

int64_t linux_user_arch_prctl(CPUState* cpu, uint64_t command, uint64_t value) {
    CPUArchState* a = cpu_env(cpu);
    switch (command) {
    case 0x1001:
    case 0x1002: /* SET_GS, SET_FS */
        if (value >= (1ULL << 47)) {
            return -EPERM;
        }
        if (command == 0x1001) {
            cpu_env(cpu)->gs_base = value;
        } else {
            cpu_env(cpu)->fs_base = value;
        }
        return 0;
    case 0x1003:
    case 0x1004: { /* GET_FS, GET_GS */
        uint64_t base = htole64(command == 0x1003 ? cpu_env(cpu)->fs_base : cpu_env(cpu)->gs_base);
        return copy_to_user(cpu, value, &base, sizeof(base)) ? 0 : -EFAULT;
    }
    case 0x1021:
    case 0x1022: { /* ARCH_GET_XCOMP_SUPP, ARCH_GET_XCOMP_PERM */
        uint64_t features = a->xcr0 | X86_XSTATE_SSE;
        if (command == 0x1022 && !a->tiledata_permitted) {
            features &= ~X86_XSTATE_TILE_PAYLOADS;
        }
        features = cpu_to_le64(features);
        return copy_to_user(cpu, value, &features, sizeof(features)) ? 0 : -EFAULT;
    }
    case 0x1023: { /* ARCH_REQ_XCOMP_PERM */
        if (value != 18 || !(a->xcr0 & X86_XSTATE_TILEDATA)) {
            return value >= 64 ? -EINVAL : -EOPNOTSUPP;
        }
        LinuxSignalState* s = cpu->runtime.user.signals;
        if (!a->tiledata_permitted && s && !(s->altstack.flags & LINUX_SS_DISABLE) &&
            s->altstack.size < linux_user_x86_sigframe_size(cpu)) {
            return -ENOSPC;
        }
        a->tiledata_permitted = true;
        return 0;
    }
    case 0x5001 ... 0x5005:
        return arch_shadow_stack(cpu, command, value);
    default:
        return -EINVAL;
    }
}
#endif
