#ifndef AEMU_LINUX_USER_START_H
#define AEMU_LINUX_USER_START_H

#include "exec/guest-elf.h"
#include "linux-user/uaccess.h"

typedef struct LinuxUserStack {
    uint64_t bottom, top, page_size, interp_base;
} LinuxUserStack;

bool linux_user_fill_random(void* buffer, size_t size);

/* Return the initial stack pointer, or zero on failure. */
uint64_t linux_user_build_stack(CPUState* cpu, const GuestElfImage* elf,
                                const LinuxUserStack* stack, char** argv, char** envp);

#endif
