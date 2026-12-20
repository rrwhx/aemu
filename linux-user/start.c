#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "linux-user/start.h"
#include "mmap.h"
#include "exec/cpu-model.h"
#include "linux-user/signal.h"
#include "abi.h"

#include <endian.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/random.h>
#include <unistd.h>


static size_t count_strings(char** strings) {
    size_t count = 0;
    while (strings[count]) {
        count++;
    }
    return count;
}

bool linux_user_fill_random(void* buffer, size_t size) {
    uint8_t* bytes = buffer;
    while (size) {
        ssize_t n = getrandom(bytes, size, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        bytes += n;
        size -= n;
    }
    return true;
}

uint64_t linux_user_build_stack(CPUState* cpu, const GuestElfImage* elf,
                                const LinuxUserStack* stack, char** argv, char** envp) {
    uint8_t random[16];
    uint64_t sp = stack->top - sizeof(random);
    if (!linux_user_fill_random(random, sizeof(random)) ||
        !copy_to_user(cpu, sp, random, sizeof(random))) {
        fputs("could not initialize AT_RANDOM\n", stderr);
        return 0;
    }

    const uint64_t random_addr = sp;
    size_t filename_size = strlen(argv[0]) + 1;
    if (filename_size > sp - stack->bottom ||
        !copy_to_user(cpu, sp - filename_size, argv[0], filename_size)) {
        fputs("could not initialize AT_EXECFN\n", stderr);
        return 0;
    }
    sp -= filename_size;
    InterpHWCaps caps = interp_cpu_features(cpu, NULL);
    const GuestWord aux[] = {
        guest_word_le(AT_BASE),
        guest_word_le(stack->interp_base),
        guest_word_le(AT_EXECFN),
        guest_word_le(sp),
        guest_word_le(AT_SECURE),
        guest_word_le(getauxval(AT_SECURE)),
        guest_word_le(AT_PHDR),
        guest_word_le(elf->phdr),
        guest_word_le(AT_PHENT),
        guest_word_le(elf->phent),
        guest_word_le(AT_PHNUM),
        guest_word_le(elf->phnum),
        guest_word_le(AT_ENTRY),
        guest_word_le(elf->entry),
        guest_word_le(AT_PAGESZ),
        guest_word_le(stack->page_size),
        guest_word_le(AT_UID),
        guest_word_le(getuid()),
        guest_word_le(AT_EUID),
        guest_word_le(geteuid()),
        guest_word_le(AT_GID),
        guest_word_le(getgid()),
        guest_word_le(AT_EGID),
        guest_word_le(getegid()),
        guest_word_le(AT_RANDOM),
        guest_word_le(random_addr),
        guest_word_le(AT_CLKTCK),
        guest_word_le(100),
        guest_word_le(AT_HWCAP),
        guest_word_le(caps.hwcap),
        guest_word_le(AT_HWCAP2),
        guest_word_le(caps.hwcap2),
#if defined(TARGET_I386) || defined(TARGET_X86_64)
        guest_word_le(AT_MINSIGSTKSZ),
        guest_word_le(linux_user_x86_sigframe_size(cpu)),
#endif
        AT_NULL,
        0,
    };
    size_t argc = count_strings(argv), envc = count_strings(envp);
    uint64_t words = 3 + (uint64_t)argc + envc;
    if (sp - stack->bottom < sizeof(aux) + 15 ||
        words > (sp - stack->bottom - sizeof(aux) - 15) / sizeof(GuestWord)) {
        fputs("argument list too long\n", stderr);
        return 0;
    }
    size_t frame_size = words * sizeof(GuestWord) + sizeof(aux);
    GuestWord* frame = calloc(1, frame_size);
    if (!frame) {
        perror("guest initial stack");
        return 0;
    }
    frame[0] = guest_word_le(argc);
    memcpy(frame + words, aux, sizeof(aux));
    for (size_t i = 0; i < argc + envc; i++) {
        const char* arg = i < argc ? argv[i] : envp[i - argc];
        size_t len = strlen(arg) + 1;
        if (len > sp - stack->bottom - frame_size - 15) {
            fputs("argument list too long\n", stderr);
            free(frame);
            return 0;
        }
        sp -= len;
        if (!copy_to_user(cpu, sp, arg, len)) {
            fputs("could not copy guest arguments\n", stderr);
            free(frame);
            return 0;
        }
        frame[i + (i < argc ? 1 : 2)] = guest_word_le(sp);
    }
    sp = (sp - frame_size) & ~UINT64_C(15);
    bool copied = copy_to_user(cpu, sp, frame, frame_size);
    free(frame);
    if (!copied) {
        fputs("could not initialize guest stack\n", stderr);
        return 0;
    }
    LinuxUserMemory* mem = cpu->runtime.user.memory;
    mem->argv = argv;
    mem->stack_start = stack->bottom;
    mem->auxv = sp + words * sizeof(GuestWord);
    mem->auxv_size = sizeof(aux);
    return sp;
}
