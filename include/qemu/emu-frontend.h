#ifndef AEMU_FRONTEND_H
#define AEMU_FRONTEND_H

#include "qemu/emu-options.h"

struct MachineState;

typedef struct EmuFrontend {
    void (*option)(int opt, const char* arg);
#ifdef CONFIG_USER_ONLY
    int (*run)(EmuOptions* opts, FILE* log, char** argv, char** envp);
#else
    int (*run)(struct MachineState* machine, EmuOptions* opts, FILE* log);
#endif
} EmuFrontend;

extern const EmuFrontend emu_frontend;

#endif
